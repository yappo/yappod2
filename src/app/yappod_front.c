#include "app/console_assets.h"
#include "server/yappo_console_peers_v2.h"
#include "server/yappo_core_http_v2.h"
#include "server/yappo_executor_v2.h"
#include "server/yappo_http_v2.h"
#include "common/yappo_net.h"
#include "server/yappo_observability_v2.h"
#include "config/yappo_runtime_policy_v2.h"
#include "config/yappo_application_config.h"

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define DEFAULT_FRONT_PORT 18400
#define DEFAULT_CORE_PORT 18401
#define MAX_HTTP_LINE_BYTES 8192U
#define MAX_HTTP_HEADER_BYTES 65536U

typedef enum {
  ENDPOINT_UNKNOWN = 0,
  ENDPOINT_LIVE,
  ENDPOINT_READY,
  ENDPOINT_METRICS,
  ENDPOINT_SEARCH,
  ENDPOINT_RETRIEVE,
  ENDPOINT_PREPARE,
  ENDPOINT_INGEST,
  /* Keep the optional routes last so the default lookup stops here. */
  ENDPOINT_CONSOLE,
  ENDPOINT_CONSOLE_CSS,
  ENDPOINT_CONSOLE_JS,
  ENDPOINT_CONSOLE_STATE,
  ENDPOINT_CONSOLE_PEERS,
  ENDPOINT_COUNT
} endpoint_t;

typedef enum { METHODS_GET, METHODS_POST, METHODS_QUERY_POST } method_set_t;

typedef struct {
  const char *path;
  method_set_t methods;
  YAP_V2_CORE_ROUTE_ID core_route;
} front_route_t;

static const front_route_t routes[ENDPOINT_COUNT] = {
  [ENDPOINT_LIVE] = {"/health/live", METHODS_GET, YAP_V2_CORE_UNKNOWN},
  [ENDPOINT_READY] = {"/health/ready", METHODS_GET, YAP_V2_CORE_READY},
  [ENDPOINT_METRICS] = {"/metrics", METHODS_GET, YAP_V2_CORE_UNKNOWN},
  [ENDPOINT_SEARCH] = {"/v2/search", METHODS_QUERY_POST, YAP_V2_CORE_SEARCH},
  [ENDPOINT_RETRIEVE] = {"/v2/retrieve", METHODS_QUERY_POST, YAP_V2_CORE_RETRIEVE},
  [ENDPOINT_PREPARE] = {"/v2/passages:prepare", METHODS_POST, YAP_V2_CORE_UNKNOWN},
  [ENDPOINT_INGEST] = {"/v2/documents:batch", METHODS_POST, YAP_V2_CORE_INGEST},
  [ENDPOINT_CONSOLE] = {"/console/", METHODS_GET, YAP_V2_CORE_UNKNOWN},
  [ENDPOINT_CONSOLE_CSS] = {"/console/console.css", METHODS_GET, YAP_V2_CORE_UNKNOWN},
  [ENDPOINT_CONSOLE_JS] = {"/console/console.js", METHODS_GET, YAP_V2_CORE_UNKNOWN},
  [ENDPOINT_CONSOLE_STATE] = {"/console/state.json", METHODS_GET, YAP_V2_CORE_UNKNOWN},
  [ENDPOINT_CONSOLE_PEERS] = {"/console/peers.json", METHODS_GET, YAP_V2_CORE_UNKNOWN}
};

static const char *const allow_methods[] = {
  [METHODS_GET] = "GET", [METHODS_POST] = "POST", [METHODS_QUERY_POST] = "QUERY, POST"
};

typedef struct {
  endpoint_t target_endpoint;
  endpoint_t endpoint; /* Unknown if the method is not accepted. */
  size_t content_length;
  int have_content_length;
  int json_content_type;
  char authorization[YAP_V2_AUTHORIZATION_MAX_BYTES + 1U];
} http_request_t;

typedef struct {
  int status;
  unsigned char *body;
  size_t body_bytes;
} core_result_t;

typedef struct {
  size_t id;
  int listen_socket;
  const char *index_dir;
  const char *core_host;
  int core_port;
  YAP_V2_CORE_HTTP_CLIENT core_client;
} worker_t;

static volatile sig_atomic_t shutdown_requested = 0;
static int listen_socket = -1;
static char pid_file[YAP_APPLICATION_PATH_BYTES] = "front.pid";
static char log_file[YAP_APPLICATION_PATH_BYTES] = "front.log";
static char error_file[YAP_APPLICATION_PATH_BYTES] = "front.error";
static YAP_V2_RUNTIME_POLICY runtime_policy;
static YAP_V2_COMPACTION_POLICY compaction_policy;
static YAP_V2_RUNTIME_LIMITER runtime_limiter;
static YAP_V2_RUNTIME_LIMITER ingest_limiter;
static YAP_V2_METRICS metrics;
static const YAP_APPLICATION_CONFIG *console_config;
static YAP_V2_EXECUTOR peer_executor;
enum { RESPONSE_DEFERRED = 1 };

static void usage(FILE *output, const char *program) {
  fprintf(output,
          "Usage: %s [--foreground] (--config CONFIG | --index INDEX_DIR --core-host HOST "
          "[--port PORT] [--core-port PORT])\n"
          "  --foreground       Run without forking or redirecting output\n"
          "  --index INDEX_DIR  Valid v2 index snapshot (required)\n"
          "  --core-host HOST   yappod_core host (required)\n"
          "  --config CONFIG    Shared application TOML\n"
          "  --port PORT        HTTP port (default: %d)\n"
          "  --core-port PORT   Internal HTTP port (default: %d)\n",
          program, DEFAULT_FRONT_PORT, DEFAULT_CORE_PORT);
}

static int parse_port(const char *text, int *port) {
  char *end = NULL;
  long value;
  errno = 0;
  value = strtol(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0' || value < 1 || value > 65535) return -1;
  *port = (int)value;
  return 0;
}

static void request_shutdown(int signal_number) {
  (void)signal_number;
  shutdown_requested = 1;
  if (listen_socket >= 0) {
    (void)shutdown(listen_socket, SHUT_RDWR);
    (void)close(listen_socket);
  }
  listen_socket = -1;
}

static int prepare_signal_wait(sigset_t *shutdown_signals) {
  struct sigaction action;
  if (sigemptyset(shutdown_signals) != 0 ||
      sigaddset(shutdown_signals, SIGTERM) != 0 ||
      sigaddset(shutdown_signals, SIGINT) != 0 ||
      pthread_sigmask(SIG_BLOCK, shutdown_signals, NULL) != 0)
    return -1;
  memset(&action, 0, sizeof(action));
  action.sa_handler = SIG_IGN;
  sigemptyset(&action.sa_mask);
  return sigaction(SIGPIPE, &action, NULL);
}

static void remove_pid_file(void) { (void)unlink(pid_file); }

static int redirect_stream(FILE *stream, const char *path, const char *mode) {
  FILE *opened = fopen(path, mode);
  if (opened == NULL) return -1;
  if (dup2(fileno(opened), fileno(stream)) < 0) { (void)fclose(opened); return -1; }
  return fclose(opened);
}

static int mkdir_p(const char *path) {
  char copy[YAP_APPLICATION_PATH_BYTES];
  char *cursor;
  size_t length = strlen(path);
  if (length == 0U || length >= sizeof(copy)) return -1;
  memcpy(copy, path, length + 1U);
  for (cursor = copy + 1; *cursor != '\0'; cursor++) {
    if (*cursor != '/') continue;
    *cursor = '\0';
    if (mkdir(copy, 0700) != 0 && errno != EEXIST) return -1;
    *cursor = '/';
  }
  return mkdir(copy, 0700) == 0 || errno == EEXIST ? 0 : -1;
}

static int set_run_paths(const char *directory) {
  if (mkdir_p(directory) != 0 ||
      snprintf(pid_file, sizeof(pid_file), "%s/front.pid", directory) >= (int)sizeof(pid_file) ||
      snprintf(log_file, sizeof(log_file), "%s/front.log", directory) >= (int)sizeof(log_file) ||
      snprintf(error_file, sizeof(error_file), "%s/front.error", directory) >= (int)sizeof(error_file))
    return -1;
  return 0;
}

static int daemonize_process(void) {
  pid_t child = fork();
  FILE *file;
  if (child < 0) return -1;
  if (child > 0) return 1;
  if (setsid() < 0 || redirect_stream(stdin, "/dev/null", "r") != 0 ||
      redirect_stream(stdout, log_file, "a") != 0 ||
      redirect_stream(stderr, error_file, "a") != 0) return -1;
  file = fopen(pid_file, "w");
  if (file == NULL || fprintf(file, "%ld\n", (long)getpid()) < 0 || fclose(file) != 0)
    return -1;
  if (atexit(remove_pid_file) != 0) return -1;
  return 0;
}

static int create_listener(const char *host, int port) {
  struct addrinfo hints, *addresses = NULL, *address;
  char port_text[16];
  int descriptor = -1, reuse = 1;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM; hints.ai_flags = AI_PASSIVE;
  (void)snprintf(port_text, sizeof(port_text), "%d", port);
  if (getaddrinfo(host, port_text, &hints, &addresses) != 0) return -1;
  for (address = addresses; address != NULL; address = address->ai_next) {
    descriptor = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (descriptor < 0) continue;
    if (setsockopt(descriptor, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0 &&
        bind(descriptor, address->ai_addr, address->ai_addrlen) == 0 &&
        listen(descriptor, SOMAXCONN) == 0) break;
    (void)close(descriptor); descriptor = -1;
  }
  freeaddrinfo(addresses);
  return descriptor;
}

static int read_line(FILE *stream, char **line_out) {
  char chunk[1024];
  char *line = NULL;
  size_t used = 0U;
  *line_out = NULL;
  for (;;) {
    size_t bytes;
    char *next;
    if (fgets(chunk, sizeof(chunk), stream) == NULL) {
      free(line);
      return ferror(stream) ? -1 : used == 0U ? 0 : -1;
    }
    bytes = strlen(chunk);
    if (bytes > MAX_HTTP_LINE_BYTES - used) { free(line); return -2; }
    next = realloc(line, used + bytes + 1U);
    if (next == NULL) { free(line); return -1; }
    line = next;
    memcpy(line + used, chunk, bytes + 1U);
    used += bytes;
    if (used != 0U && line[used - 1U] == '\n') break;
    if (bytes < sizeof(chunk) - 1U) { free(line); return -1; }
  }
  *line_out = line;
  return 1;
}

static endpoint_t endpoint_for(const char *target) {
  endpoint_t endpoint;
  const endpoint_t end = console_config != NULL ? ENDPOINT_COUNT : ENDPOINT_CONSOLE;
  for (endpoint = ENDPOINT_LIVE; endpoint < end; endpoint++)
    if (strcmp(target, routes[endpoint].path) == 0) return endpoint;
  return ENDPOINT_UNKNOWN;
}

static int accepts_method(endpoint_t endpoint, const char *method) {
  if (endpoint == ENDPOINT_UNKNOWN) return 0;
  if (routes[endpoint].methods == METHODS_QUERY_POST)
    return strcmp(method, "QUERY") == 0 || strcmp(method, "POST") == 0;
  return strcmp(method, allow_methods[routes[endpoint].methods]) == 0;
}

static int parse_request_line(const char *line, http_request_t *request) {
  char method[16], target[256], version[32], trailing;
  memset(request, 0, sizeof(*request));
  if (sscanf(line, "%15s %255s %31s %c", method, target,
             version, &trailing) != 3 ||
      (strcmp(version, "HTTP/1.1") != 0 && strcmp(version, "HTTP/1.0") != 0)) return -1;
  request->target_endpoint = endpoint_for(target);
  request->endpoint = accepts_method(request->target_endpoint, method) ?
                      request->target_endpoint : ENDPOINT_UNKNOWN;
  return 0;
}

static int value_start(const char *line, size_t prefix, const char **value) {
  const char *cursor = line + prefix;
  while (*cursor == ' ' || *cursor == '\t') cursor++;
  *value = cursor;
  return 0;
}

static int parse_content_length(const char *value, size_t maximum, size_t *length) {
  char *end = NULL;
  unsigned long long parsed;
  errno = 0;
  parsed = strtoull(value, &end, 10);
  while (*end == ' ' || *end == '\t') end++;
  if (errno != 0 || end == value || (*end != '\r' && *end != '\n') || parsed == 0U ||
      parsed > maximum || parsed > SIZE_MAX) return -1;
  *length = (size_t)parsed;
  return 0;
}

static int parse_headers(FILE *stream, http_request_t *request) {
  size_t total = 0U;
  size_t body_limit = request->endpoint == ENDPOINT_INGEST ?
                      runtime_policy.ingest_max_body_bytes : YAP_V2_HTTP_MAX_BODY_BYTES;
  int have_type = 0, have_authorization = 0;
  for (;;) {
    char *line = NULL;
    const char *value;
    size_t bytes, value_bytes;
    int read_status = read_line(stream, &line);
    if (read_status <= 0) return -1;
    bytes = strlen(line);
    if (bytes > MAX_HTTP_HEADER_BYTES - total) { free(line); return -1; }
    total += bytes;
    if ((line[0] == '\r' && line[1] == '\n') ||
        (line[0] == '\n' && line[1] == '\0')) { free(line); return 0; }
    if (strncasecmp(line, "Content-Type:", 13U) == 0) {
      value_start(line, 13U, &value);
      if (have_type || strncasecmp(value, "application/json", 16U) != 0 ||
          (value[16] != '\r' && value[16] != '\n' && value[16] != ';')) {
        free(line);
        return -3;
      }
      have_type = 1;
      request->json_content_type = 1;
    } else if (strncasecmp(line, "Content-Length:", 15U) == 0) {
      value_start(line, 15U, &value);
      if (request->have_content_length ||
          parse_content_length(value, body_limit, &request->content_length) != 0) {
        int too_large = errno == ERANGE || strtoull(value, NULL, 10) > body_limit;
        free(line);
        return too_large ? -2 : -1;
      }
      request->have_content_length = 1;
    } else if (strncasecmp(line, "Transfer-Encoding:", 18U) == 0) {
      free(line);
      return -1;
    } else if (strncasecmp(line, "Authorization:", 14U) == 0) {
      value_start(line, 14U, &value);
      value_bytes = strcspn(value, "\r\n");
      if (have_authorization || value_bytes == 0U ||
          value_bytes > YAP_V2_AUTHORIZATION_MAX_BYTES) {
        free(line);
        return -1;
      }
      memcpy(request->authorization, value, value_bytes);
      request->authorization[value_bytes] = '\0';
      have_authorization = 1;
    }
    free(line);
  }
}

static const char *reason_phrase(int status) {
  switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Content Too Large";
    case 415: return "Unsupported Media Type";
    case 500: return "Internal Server Error";
    default: return "Service Unavailable";
  }
}

static int send_response_headers(FILE *stream, int status, const char *content_type,
                                 const char *allow, int accept_query,
                                 const void *body, size_t body_bytes);
static int send_json_error_headers(FILE *stream, int status, const char *code,
                                   const char *message, const char *allow,
                                   int accept_query);

static int send_response(FILE *stream, int status, const char *content_type,
                         const void *body, size_t body_bytes) {
  return send_response_headers(stream, status, content_type, NULL, 0, body, body_bytes);
}

static int send_response_headers(FILE *stream, int status, const char *content_type,
                                 const char *allow, int accept_query,
                                 const void *body, size_t body_bytes) {
  if (fprintf(stream,
              "HTTP/1.1 %d %s\r\nServer: Yappo Search/2.0\r\n"
              "Content-Type: %s\r\nContent-Length: %zu\r\n"
              "Cache-Control: no-store\r\nConnection: close\r\n",
              status, reason_phrase(status), content_type, body_bytes) < 0 ||
      (allow != NULL && fprintf(stream, "Allow: %s\r\n", allow) < 0) ||
      (accept_query && fputs("Accept-Query: application/json\r\n", stream) == EOF) ||
      fputs("\r\n", stream) == EOF ||
      (body_bytes != 0U && fwrite(body, 1U, body_bytes, stream) != body_bytes) ||
      fflush(stream) != 0) return -1;
  return 0;
}

static int send_json_error(FILE *stream, int status, const char *code, const char *message) {
  return send_json_error_headers(stream, status, code, message, NULL, 0);
}

static int send_json_error_headers(FILE *stream, int status, const char *code,
                                   const char *message, const char *allow,
                                   int accept_query) {
  char body[512];
  int length = snprintf(body, sizeof(body),
                        "{\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}",
                        code, message);
  if (length < 0 || (size_t)length >= sizeof(body)) return -1;
  return send_response_headers(stream, status, "application/json; charset=utf-8",
                               allow, accept_query, body, (size_t)length);
}

static int discard_request_body(FILE *stream, size_t body_bytes) {
  /* Linux may reset a connection closed with unread request bytes and discard
   * the error response. Drain first into a bounded stack buffer. */
  unsigned char buffer[4096];
  size_t remaining = body_bytes;
  while (remaining > 0U) {
    size_t chunk = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
    size_t consumed = fread(buffer, 1U, chunk, stream);
    if (consumed == 0U) return -1;
    remaining -= consumed;
  }
  return 0;
}

static int core_roundtrip(worker_t *worker, endpoint_t endpoint,
                          const unsigned char *body, size_t body_bytes,
                          const char *authorization,
                          core_result_t *result) {
  YAP_V2_CORE_HTTP_RESPONSE response;
  memset(result, 0, sizeof(*result));
  YAP_V2_core_http_response_init(&response);
  if (YAP_V2_core_http_client_request(&worker->core_client,
                                      worker->core_host, worker->core_port,
                                      endpoint == ENDPOINT_INGEST ?
                                      runtime_policy.ingest_timeout_ms :
                                      runtime_policy.request_timeout_ms,
                                      routes[endpoint].core_route,
                                      endpoint == ENDPOINT_INGEST ? authorization : NULL,
                                      body, body_bytes, &response) != YAP_V2_CORE_HTTP_OK)
    return -1;
  result->status = response.status;
  result->body = response.body;
  result->body_bytes = response.body_bytes;
  response.body = NULL;
  YAP_V2_core_http_response_free(&response);
  return 0;
}

static int core_ready(worker_t *worker, YAP_V2_OPERATIONAL_STATE *state) {
  int ready = 0;
  YAP_V2_CORE_HTTP_RESPONSE response;
  YAP_V2_core_http_response_init(&response);
  if (YAP_V2_core_http_client_request(&worker->core_client,
                                      worker->core_host, worker->core_port,
                                      runtime_policy.request_timeout_ms,
                                      routes[ENDPOINT_READY].core_route, NULL, NULL, 0U,
                                      &response) == YAP_V2_CORE_HTTP_OK) {
    state->core_http_status = response.status;
    ready = response.status == 200 &&
            YAP_V2_operational_state_merge_core_json(state, response.body,
                                                      response.body_bytes) == YAP_V2_OK;
  }
  state->core_ready = ready;
  YAP_V2_core_http_response_free(&response);
  return ready;
}

static void send_peer_states(void *context) {
  FILE *stream = context;
  char *body = NULL;
  size_t bytes = 0U;
  if (YAP_V2_console_peers_json(console_config->console_peers,
                                console_config->console_peer_count,
                                runtime_policy.request_timeout_ms, &body, &bytes) == YAP_V2_OK)
    (void)send_response(stream, 200, "application/json; charset=utf-8", body, bytes);
  else
    (void)send_json_error(stream, 500, "internal_error", "Internal Server Error");
  free(body);
  (void)fclose(stream);
}

static int handle_operational(FILE *stream, worker_t *worker, endpoint_t endpoint) {
  static const char live[] = "{\"status\":\"live\",\"service\":\"yappod_front\"}";
  YAP_V2_OPERATIONAL_STATE state;
  char error[256] = {0}, *body = NULL;
  size_t body_bytes = 0U;
  int status;
  if (endpoint == ENDPOINT_LIVE)
    return send_response(stream, 200, "application/json; charset=utf-8", live,
                         sizeof(live) - 1U);
  if (endpoint == ENDPOINT_CONSOLE)
    return send_response(stream, 200, "text/html; charset=utf-8", console_html, sizeof(console_html));
  if (endpoint == ENDPOINT_CONSOLE_CSS)
    return send_response(stream, 200, "text/css; charset=utf-8", console_css, sizeof(console_css));
  if (endpoint == ENDPOINT_CONSOLE_JS)
    return send_response(stream, 200, "text/javascript; charset=utf-8", console_js, sizeof(console_js));
  if (endpoint == ENDPOINT_CONSOLE_PEERS) {
    if (console_config->console_peer_count == 0U)
      return send_response(stream, 200, "application/json; charset=utf-8", "[]", 2U);
    /* Transfer the stream to a bounded worker. Slow peers must not occupy front I/O. */
    if (YAP_V2_executor_try_submit(&peer_executor, send_peer_states, stream) == YAP_V2_OK)
      return RESPONSE_DEFERRED;
    return send_json_error(stream, 503, "overloaded", "Service Unavailable");
  }
  status = YAP_V2_operational_probe_index_with_policy(
    worker->index_dir, &compaction_policy, &state, error, sizeof(error));
  /* The console reports the two processes independently even if disk probing failed. */
  if ((status == YAP_V2_OK || endpoint == ENDPOINT_CONSOLE_STATE) && !core_ready(worker, &state))
    state.ready = 0;
  if (status != YAP_V2_OK) state.ready = 0;
  if (endpoint == ENDPOINT_READY || endpoint == ENDPOINT_CONSOLE_STATE) {
    int result;
    if (endpoint == ENDPOINT_CONSOLE_STATE) {
      const YAP_V2_CONSOLE_SOURCE source = {
        worker->core_host, worker->core_port, console_config->front_io_threads,
        console_config->console_peer_count, &runtime_limiter, &ingest_limiter
      };
      result = YAP_V2_console_state_json(&state, &metrics, &source, &body, &body_bytes);
    } else {
      result = YAP_V2_operational_state_json(&state, "yappod_front", &body, &body_bytes);
    }
    if (result != YAP_V2_OK)
      return send_json_error(stream, 500, "internal_error", "Internal Server Error");
    status = send_response(stream, state.ready ? 200 : 503,
                           "application/json; charset=utf-8", body, body_bytes);
  } else {
    size_t inflight, inflight_bytes, max_inflight, max_inflight_bytes;
    if (YAP_V2_runtime_limiter_snapshot(&runtime_limiter, &inflight, &inflight_bytes,
                                        &max_inflight, &max_inflight_bytes) != YAP_V2_OK ||
        YAP_V2_metrics_render(&metrics, &state, inflight, inflight_bytes, max_inflight,
                              max_inflight_bytes, &body, &body_bytes) != YAP_V2_OK)
      return send_json_error(stream, 500, "internal_error", "Internal Server Error");
    status = send_response(stream, 200, "text/plain; version=0.0.4; charset=utf-8",
                           body, body_bytes);
  }
  free(body);
  return status;
}

static YAP_V2_OBSERVE_OPERATION observe_operation(endpoint_t endpoint) {
  return endpoint == ENDPOINT_SEARCH ? YAP_V2_OBSERVE_SEARCH :
         (endpoint == ENDPOINT_RETRIEVE || endpoint == ENDPOINT_PREPARE) ?
         YAP_V2_OBSERVE_RETRIEVE : YAP_V2_OBSERVE_INGEST;
}

static int query_endpoint(endpoint_t endpoint) {
  return routes[endpoint].methods == METHODS_QUERY_POST;
}

static int send_endpoint_error(FILE *stream, endpoint_t endpoint, int status,
                               const char *code, const char *message) {
  return send_json_error_headers(stream, status, code, message, NULL,
                                 query_endpoint(endpoint));
}

static int handle_client(FILE *stream, worker_t *worker) {
  http_request_t request;
  char *line = NULL;
  unsigned char *body = NULL;
  core_result_t result;
  YAP_V2_RUNTIME_LIMITER *admission_limiter = NULL;
  int read_status, header_status, response_status = 500;
  uint64_t started = 0U;
  read_status = read_line(stream, &line);
  if (read_status <= 0 || parse_request_line(line, &request) != 0) {
    free(line);
    return send_json_error(stream, 400, "invalid_request", "Bad Request");
  }
  free(line);
  if (request.endpoint == ENDPOINT_INGEST)
    (void)YAP_V2_socket_set_deadline(fileno(stream), runtime_policy.ingest_timeout_ms);
  header_status = parse_headers(stream, &request);
  if (header_status != 0) {
    response_status = header_status == -2 ? 413 : header_status == -3 ? 415 : 400;
    return send_json_error_headers(stream, response_status,
      response_status == 413 ? "body_too_large" :
      response_status == 415 ? "unsupported_media_type" : "invalid_request",
      reason_phrase(response_status), NULL, query_endpoint(request.endpoint));
  }
  if (request.endpoint == ENDPOINT_UNKNOWN) {
    endpoint_t target = request.target_endpoint;
    int known = target != ENDPOINT_UNKNOWN;
    if (known && request.have_content_length)
      (void)discard_request_body(stream, request.content_length);
    return send_json_error_headers(stream, known ? 405 : 404,
      known ? "method_not_allowed" : "not_found",
      known ? "Method Not Allowed" : "Not Found",
      known ? allow_methods[routes[target].methods] : NULL, query_endpoint(target));
  }
  if (routes[request.endpoint].methods == METHODS_GET) {
    if (request.have_content_length) {
      /* Finish reading the declared body before switching the socket stream to output. */
      (void)discard_request_body(stream, request.content_length);
      return send_json_error(stream, 400, "invalid_request", "Bad Request");
    }
    return handle_operational(stream, worker, request.endpoint);
  }
  started = YAP_V2_monotonic_microseconds();
  if (!request.json_content_type) {
    response_status = 415;
    (void)send_endpoint_error(stream, request.endpoint, response_status,
                              "unsupported_media_type", "Unsupported Media Type");
    goto observed;
  }
  if (!request.have_content_length) {
    response_status = 400;
    (void)send_endpoint_error(stream, request.endpoint, response_status,
                              "invalid_request", "Bad Request");
    goto observed;
  }
  if (request.endpoint == ENDPOINT_INGEST &&
      YAP_V2_authorize_write(&runtime_policy,
        request.authorization[0] == '\0' ? NULL : request.authorization) != YAP_V2_OK) {
    response_status = 401;
    (void)discard_request_body(stream, request.content_length);
    (void)send_endpoint_error(stream, request.endpoint, response_status,
                              "unauthorized", "Unauthorized");
    goto observed;
  }
  admission_limiter = request.endpoint == ENDPOINT_INGEST ?
                      &ingest_limiter : &runtime_limiter;
  if (YAP_V2_runtime_limiter_acquire(admission_limiter, request.content_length) != YAP_V2_OK) {
    admission_limiter = NULL;
    response_status = 503;
    (void)discard_request_body(stream, request.content_length);
    (void)send_endpoint_error(stream, request.endpoint, response_status,
                              "overloaded", "Service Unavailable");
    goto observed;
  }
  body = malloc(request.content_length);
  if (body == NULL || fread(body, 1U, request.content_length, stream) != request.content_length) {
    response_status = body == NULL ? 500 : 400;
    (void)send_endpoint_error(stream, request.endpoint, response_status,
                              response_status == 500 ? "internal_error" : "invalid_request",
                              reason_phrase(response_status));
    goto observed;
  }
  if (request.endpoint == ENDPOINT_PREPARE) {
    char *prepared = NULL; size_t prepared_bytes = 0U;
    if (YAP_V2_http_execute(worker->index_dir, YAP_V2_HTTP_PREPARE, body,
                            request.content_length, &result.status, &prepared,
                            &prepared_bytes) != 0) {
      response_status = 503;
      (void)send_endpoint_error(stream, request.endpoint, response_status,
                                "prepare_unavailable", "Service Unavailable");
      goto observed;
    }
    result.body = (unsigned char *)prepared; result.body_bytes = prepared_bytes;
  } else if (core_roundtrip(worker, request.endpoint, body, request.content_length,
                            request.authorization[0] == '\0' ? NULL : request.authorization,
                            &result) != 0) {
    response_status = 503;
    (void)send_endpoint_error(stream, request.endpoint, response_status,
                              "core_unavailable", "Service Unavailable");
    goto observed;
  }
  response_status = result.status;
  (void)send_response_headers(stream, result.status,
                              "application/json; charset=utf-8", NULL,
                              query_endpoint(request.endpoint),
                              result.body, result.body_bytes);
  free(result.body);
observed:
  if (admission_limiter != NULL)
    YAP_V2_runtime_limiter_release(admission_limiter, request.content_length);
  free(body);
  YAP_V2_metrics_record(&metrics, observe_operation(request.endpoint), response_status,
                        YAP_V2_monotonic_microseconds() - started);
  return 0;
}

static void *run_worker(void *opaque) {
  worker_t *worker = opaque;
  while (!shutdown_requested) {
    struct sockaddr_storage address;
    socklen_t address_bytes = sizeof(address);
    FILE *stream = NULL;
    int descriptor = -1;
    if (YAP_Net_accept_stream(worker->listen_socket, (struct sockaddr *)&address,
                              &address_bytes, &stream, &descriptor, "front",
                              (int)worker->id) != 0) {
      if (shutdown_requested) break;
      continue;
    }
    if (YAP_V2_socket_set_deadline(descriptor, runtime_policy.request_timeout_ms) == YAP_V2_OK &&
        handle_client(stream, worker) == RESPONSE_DEFERRED)
      continue;
    YAP_Net_close_stream(&stream, &descriptor);
  }
  return NULL;
}

int main(int argc, char **argv) {
  const char *index_dir = NULL, *core_host = NULL, *config_path = NULL;
  const char *listen_host = NULL;
  YAP_APPLICATION_CONFIG application;
  int port = DEFAULT_FRONT_PORT, core_port = DEFAULT_CORE_PORT, i, daemon_status;
  char policy_error[256] = {0}, probe_error[256] = {0};
  YAP_V2_OPERATIONAL_STATE state;
  sigset_t shutdown_signals;
  pthread_t *threads = NULL;
  worker_t *workers = NULL;
  size_t started = 0U, clients_opened = 0U;
  size_t io_threads = YAP_APPLICATION_DEFAULT_IO_THREADS;
  size_t writer_queue_capacity = 1U;
  size_t writer_queue_bytes = YAP_APPLICATION_DEFAULT_WRITER_QUEUE_BYTES;
  int foreground = 0, have_port = 0, have_core_port = 0;
  YAP_V2_compaction_policy_init(&compaction_policy);
  for (i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      usage(stdout, argv[0]);
      return EXIT_SUCCESS;
    }
    if (strcmp(argv[i], "--foreground") == 0) {
      foreground = 1;
    } else if (strcmp(argv[i], "--index") == 0 || strcmp(argv[i], "--core-host") == 0 ||
        strcmp(argv[i], "--config") == 0) {
      const char **target = strcmp(argv[i], "--index") == 0 ? &index_dir :
                            strcmp(argv[i], "--core-host") == 0 ? &core_host : &config_path;
      if (++i >= argc) { usage(stderr, argv[0]); return EXIT_FAILURE; }
      *target = argv[i];
    } else if (strcmp(argv[i], "--port") == 0 || strcmp(argv[i], "--core-port") == 0) {
      int *target = strcmp(argv[i], "--port") == 0 ? &port : &core_port;
      if (strcmp(argv[i], "--port") == 0) have_port = 1; else have_core_port = 1;
      if (++i >= argc || parse_port(argv[i], target) != 0) {
        usage(stderr, argv[0]);
        return EXIT_FAILURE;
      }
    } else {
      fprintf(stderr, "Unknown option: %s\n", argv[i]);
      usage(stderr, argv[0]);
      return EXIT_FAILURE;
    }
  }
  if (config_path != NULL &&
      (index_dir != NULL || core_host != NULL || have_port || have_core_port)) {
    fputs("--config cannot be combined with legacy daemon options\n", stderr);
    return EXIT_FAILURE;
  }
  if (config_path != NULL) {
    if (YAP_application_config_load(config_path, &application, policy_error,
                                    sizeof(policy_error)) != YAP_V2_OK) {
      fprintf(stderr, "Invalid application config: %s\n", policy_error);
      return EXIT_FAILURE;
    }
    index_dir = application.index_directory;
    core_host = application.core_host;
    core_port = application.core_port;
    listen_host = application.front_host;
    port = application.front_port;
    if (application.console_enabled) console_config = &application;
    runtime_policy = application.runtime_policy;
    io_threads = application.front_io_threads;
    writer_queue_capacity = application.core_writer_queue_capacity;
    writer_queue_bytes = application.core_writer_queue_bytes;
    compaction_policy = application.compaction_policy;
    if (!foreground && set_run_paths(application.run_directory) != 0) {
      fprintf(stderr, "Cannot create run directory: %s\n", strerror(errno));
      return EXIT_FAILURE;
    }
  } else {
    YAP_V2_runtime_policy_init(&runtime_policy);
  }
  if (index_dir == NULL || core_host == NULL ||
      YAP_V2_operational_probe_index_with_policy(
        index_dir, &compaction_policy, &state, probe_error,
        sizeof(probe_error)) != YAP_V2_OK ||
      !state.ready || state.segment_count == 0U) {
    fprintf(stderr, "Invalid v2 index: %s\n", probe_error);
    return EXIT_FAILURE;
  }
  threads = calloc(io_threads, sizeof(*threads));
  workers = calloc(io_threads, sizeof(*workers));
  if (threads == NULL || workers == NULL) {
    fputs("Cannot allocate worker state\n", stderr);
    free(threads); free(workers);
    return EXIT_FAILURE;
  }
  memset(&runtime_limiter, 0, sizeof(runtime_limiter));
  memset(&ingest_limiter, 0, sizeof(ingest_limiter));
  {
    YAP_V2_RUNTIME_POLICY ingest_policy = runtime_policy;
    ingest_policy.max_inflight = writer_queue_capacity + 1U;
    ingest_policy.max_inflight_bytes = writer_queue_bytes;
    if (YAP_V2_runtime_limiter_init(&runtime_limiter, &runtime_policy) != YAP_V2_OK ||
        YAP_V2_runtime_limiter_init(&ingest_limiter, &ingest_policy) != YAP_V2_OK ||
        YAP_V2_metrics_init(&metrics) != YAP_V2_OK) {
      fprintf(stderr, "Invalid runtime policy: %s\n", policy_error);
      YAP_V2_runtime_limiter_close(&ingest_limiter);
      YAP_V2_runtime_limiter_close(&runtime_limiter);
      free(threads); free(workers);
      return EXIT_FAILURE;
    }
  }
  listen_socket = create_listener(listen_host, port);
  if (listen_socket < 0) {
    fprintf(stderr, "Cannot listen on port %d: %s\n", port, strerror(errno));
    YAP_V2_metrics_close(&metrics);
    YAP_V2_runtime_limiter_close(&ingest_limiter);
    YAP_V2_runtime_limiter_close(&runtime_limiter);
    free(threads); free(workers);
    return EXIT_FAILURE;
  }
  if (!foreground) {
    daemon_status = daemonize_process();
    if (daemon_status != 0) {
      (void)close(listen_socket);
      YAP_V2_metrics_close(&metrics);
      YAP_V2_runtime_limiter_close(&ingest_limiter);
      YAP_V2_runtime_limiter_close(&runtime_limiter);
      free(threads); free(workers);
      return daemon_status > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
  }
  if (prepare_signal_wait(&shutdown_signals) != 0) {
    (void)close(listen_socket); listen_socket = -1;
    YAP_V2_metrics_close(&metrics);
    YAP_V2_runtime_limiter_close(&ingest_limiter);
    YAP_V2_runtime_limiter_close(&runtime_limiter);
    free(threads); free(workers);
    return EXIT_FAILURE;
  }
  for (clients_opened = 0U; clients_opened < io_threads; clients_opened++) {
    YAP_V2_core_http_client_init(&workers[clients_opened].core_client);
    if (YAP_V2_core_http_client_open(
          &workers[clients_opened].core_client) != YAP_V2_CORE_HTTP_OK)
      break;
  }
  YAP_V2_executor_init(&peer_executor);
  if (clients_opened != io_threads ||
      (console_config != NULL && console_config->console_peer_count > 0U &&
       YAP_V2_executor_open(&peer_executor, 1U, 1U) != YAP_V2_OK)) {
    for (i = 0; i < (int)clients_opened; i++)
      YAP_V2_core_http_client_close(&workers[i].core_client);
    (void)close(listen_socket); listen_socket = -1;
    YAP_V2_metrics_close(&metrics);
    YAP_V2_runtime_limiter_close(&ingest_limiter);
    YAP_V2_runtime_limiter_close(&runtime_limiter);
    free(threads); free(workers);
    return EXIT_FAILURE;
  }
  for (started = 0U; started < io_threads; started++) {
    workers[started].id = started;
    workers[started].listen_socket = listen_socket;
    workers[started].index_dir = index_dir;
    workers[started].core_host = core_host;
    workers[started].core_port = core_port;
    if (pthread_create(&threads[started], NULL, run_worker, &workers[started]) != 0) break;
  }
  if (started != io_threads) {
    request_shutdown(SIGTERM);
  } else {
    int signal_number;
    if (sigwait(&shutdown_signals, &signal_number) != 0) signal_number = SIGTERM;
    request_shutdown(signal_number);
  }
  for (i = 0; i < (int)started; i++) (void)pthread_join(threads[i], NULL);
  YAP_V2_executor_close(&peer_executor);
  for (i = 0; i < (int)clients_opened; i++)
    YAP_V2_core_http_client_close(&workers[i].core_client);
  if (listen_socket >= 0) (void)close(listen_socket);
  YAP_V2_metrics_close(&metrics);
  YAP_V2_runtime_limiter_close(&ingest_limiter);
  YAP_V2_runtime_limiter_close(&runtime_limiter);
  free(threads); free(workers);
  return started == io_threads ? EXIT_SUCCESS : EXIT_FAILURE;
}
