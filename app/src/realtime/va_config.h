#ifndef PINEVOICE_VA_CONFIG_H_
#define PINEVOICE_VA_CONFIG_H_

#include <stdbool.h>

// Longest endpoint hostname we keep in KV, including the terminator.
#define VA_CONFIG_HOST_MAX 64

// KV keys holding the runtime endpoint override. Set them from the serial
// console and the next reconnect picks them up, no reflash required:
//
//   kv set    va_ws_host hassio.puff.lan
//   kv setint va_ws_port 8080
//
// Deleting a key falls back to the value compiled into realtime_config.h.
#define VA_CONFIG_HOST_KEY "va_ws_host"
#define VA_CONFIG_PORT_KEY "va_ws_port"

// Re-reads the endpoint from KV. Returns true when it changed, so callers can
// log the new target without spamming on every reconnect attempt.
bool va_config_reload(void);

// Both load from KV on first use, so callers never see an empty endpoint.
const char *va_config_host(void);
int va_config_port(void);

#endif
