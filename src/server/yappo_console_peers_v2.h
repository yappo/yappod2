#ifndef YAPPO_CONSOLE_PEERS_V2_H
#define YAPPO_CONSOLE_PEERS_V2_H

#include "config/yappo_application_config.h"

/* Reads the configured fronts' local snapshots only. Never requests their peers. */
int YAP_V2_console_peers_json(const YAP_CONSOLE_PEER *peers, size_t count,
                              uint32_t timeout_ms, char **json, size_t *json_bytes);

#endif
