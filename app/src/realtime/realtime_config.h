#ifndef PINEVOICE_REALTIME_CONFIG_H_
#define PINEVOICE_REALTIME_CONFIG_H_

// The Voice PE Realtime add-on listens on the Home Assistant host network.
#define VA_WS_SCHEME "ws"
#define VA_WS_HOST "homeassistant.local"
#define VA_WS_PORT 8080

#define VA_WS_PATH "/"

// Keepalive period. The device pings and the backend answers with a pong;
// without traffic an idle WebSocket can be dropped silently by the backend or
// by anything NATing in between, and the firmware would not notice until its
// next wake failed.
#define VA_PING_INTERVAL_MS 20000

#endif
