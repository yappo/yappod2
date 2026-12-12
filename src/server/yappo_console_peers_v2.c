#include "server/yappo_console_peers_v2.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define MAX_STATE_BYTES (64U * 1024U)
#define MAX_PEER_TIMEOUT_MS 3000U

typedef struct {
  CURL *handle;
  CURLcode result;
  size_t bytes;
  char body[MAX_STATE_BYTES];
} transfer_t;

static size_t receive_state(void *input, size_t size, size_t count, void *opaque) {
  transfer_t *transfer = opaque;
  size_t bytes;
  if (size == 0U || count > (sizeof(transfer->body) - transfer->bytes) / size) return 0U;
  bytes = size * count;
  memcpy(transfer->body + transfer->bytes, input, bytes);
  transfer->bytes += bytes;
  return bytes;
}

static int start_request(CURLM *multi, const YAP_CONSOLE_PEER *peer, long timeout_ms,
                         transfer_t *transfer) {
  char url[YAP_APPLICATION_HOST_BYTES + 64U];
  const char *format = strchr(peer->host, ':') != NULL ?
    "http://[%s]:%u/console/state.json" : "http://%s:%u/console/state.json";
  int n = snprintf(url, sizeof(url), format, peer->host, (unsigned)peer->port);
  CURL *handle;
  if (n < 0 || (size_t)n >= sizeof(url)) return YAP_V2_OUT_OF_RANGE;
  handle = curl_easy_init();
  if (handle == NULL) return YAP_V2_ALLOCATION_FAILED;
  if (curl_easy_setopt(handle, CURLOPT_URL, url) != CURLE_OK ||
      curl_easy_setopt(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1) != CURLE_OK ||
      curl_easy_setopt(handle, CURLOPT_PROXY, "") != CURLE_OK ||
      curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
      curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
      curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, timeout_ms) != CURLE_OK ||
      curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receive_state) != CURLE_OK ||
      curl_easy_setopt(handle, CURLOPT_WRITEDATA, transfer) != CURLE_OK ||
      curl_multi_add_handle(multi, handle) != CURLM_OK) {
    curl_easy_cleanup(handle);
    return YAP_V2_IO_ERROR;
  }
  transfer->handle = handle;
  transfer->result = CURLE_FAILED_INIT;
  return YAP_V2_OK;
}

static int fetch_all(CURLM *multi, transfer_t *transfers, size_t count) {
  int active, pending;
  CURLMsg *message;
  /* Submit the whole set before waiting, so timeouts do not add up per host. */
  do {
    if (curl_multi_perform(multi, &active) != CURLM_OK) return YAP_V2_IO_ERROR;
    if (active && curl_multi_poll(multi, NULL, 0U, 250, NULL) != CURLM_OK)
      return YAP_V2_IO_ERROR;
  } while (active);
  while ((message = curl_multi_info_read(multi, &pending)) != NULL) {
    size_t i;
    if (message->msg != CURLMSG_DONE) continue;
    for (i = 0U; i < count; i++) {
      if (transfers[i].handle == message->easy_handle) {
        transfers[i].result = message->data.result;
        break;
      }
    }
  }
  return YAP_V2_OK;
}

static int append_peer(yyjson_mut_doc *document, yyjson_mut_val *items,
                       const YAP_CONSOLE_PEER *peer, const transfer_t *transfer) {
  yyjson_mut_val *item = yyjson_mut_obj(document);
  yyjson_mut_val *state = NULL;
  const char *error = "unreachable";
  long status = 0L;
  if (item == NULL) return 0;
  if (transfer->result == CURLE_OPERATION_TIMEDOUT) error = "timeout";
  else if (transfer->result == CURLE_WRITE_ERROR) error = "invalid_response";
  else if (transfer->result == CURLE_OK &&
           curl_easy_getinfo(transfer->handle, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK) {
    error = status == 404L ? "not_found" : "invalid_response";
    if (status == 200L || status == 503L) {
      yyjson_doc *response = yyjson_read(transfer->body, transfer->bytes, 0U);
      yyjson_val *root = response == NULL ? NULL : yyjson_doc_get_root(response);
      if (yyjson_is_obj(root) &&
          yyjson_equals_str(yyjson_obj_get(root, "service"), "yappod_front") &&
          yyjson_is_bool(yyjson_obj_get(root, "ready")) &&
          yyjson_is_obj(yyjson_obj_get(root, "front")) &&
          yyjson_is_obj(yyjson_obj_get(root, "core"))) {
        state = yyjson_val_mut_copy(document, root);
        error = NULL;
      }
      if (response != NULL) yyjson_doc_free(response);
    }
  }
  return yyjson_mut_obj_add_str(document, item, "name", peer->name) &&
         yyjson_mut_obj_add_str(document, item, "host", peer->host) &&
         yyjson_mut_obj_add_uint(document, item, "port", peer->port) &&
         (error != NULL ? yyjson_mut_obj_add_str(document, item, "error", error) :
                          state != NULL && yyjson_mut_obj_add_val(document, item, "state", state)) &&
         yyjson_mut_arr_append(items, item);
}

int YAP_V2_console_peers_json(const YAP_CONSOLE_PEER *peers, size_t count,
                              uint32_t timeout_ms, char **json, size_t *json_bytes) {
  CURLM *multi;
  transfer_t *transfers;
  yyjson_mut_doc *document;
  yyjson_mut_val *items;
  int status = YAP_V2_ALLOCATION_FAILED;
  size_t i;
  if (json == NULL || json_bytes == NULL || timeout_ms == 0U || count == 0U ||
      count > YAP_APPLICATION_MAX_CONSOLE_PEERS || peers == NULL)
    return YAP_V2_INVALID_ARGUMENT;
  *json = NULL;
  *json_bytes = 0U;
  if (timeout_ms > MAX_PEER_TIMEOUT_MS) timeout_ms = MAX_PEER_TIMEOUT_MS;
  transfers = calloc(count, sizeof(*transfers));
  multi = curl_multi_init();
  document = yyjson_mut_doc_new(NULL);
  if (multi == NULL || transfers == NULL || document == NULL) goto done;
  items = yyjson_mut_arr(document);
  if (items == NULL) goto done;
  yyjson_mut_doc_set_root(document, items);
  for (i = 0U; i < count; i++) {
    status = start_request(multi, &peers[i], (long)timeout_ms, &transfers[i]);
    if (status != YAP_V2_OK) goto done;
  }
  status = fetch_all(multi, transfers, count);
  if (status != YAP_V2_OK) goto done;
  status = YAP_V2_ALLOCATION_FAILED;
  for (i = 0U; i < count; i++)
    if (!append_peer(document, items, &peers[i], &transfers[i])) goto done;
  *json = yyjson_mut_write(document, 0U, json_bytes);
  if (*json != NULL) status = YAP_V2_OK;
done:
  if (document != NULL) yyjson_mut_doc_free(document);
  if (multi != NULL && transfers != NULL) {
    for (i = 0U; i < count; i++) {
      if (transfers[i].handle == NULL) continue;
      curl_multi_remove_handle(multi, transfers[i].handle);
      curl_easy_cleanup(transfers[i].handle);
    }
  }
  if (multi != NULL) curl_multi_cleanup(multi);
  free(transfers);
  return status;
}
