#ifndef PINEVOICE_REALTIME_CONFIG_H_
#define PINEVOICE_REALTIME_CONFIG_H_

// The Voice PE Realtime add-on listens on the Home Assistant host network.
#define VA_WS_SCHEME "ws"
#define VA_WS_HOST "10.0.3.20"
#define VA_WS_PORT 8080

// Identifies this device to the backend. The backend keys each device's
// conversation, its phase messages, and announcement/timer targeting on this
// id, and falls back to the client IP when it is absent — which is not stable
// across DHCP renewals and cannot tell two devices apart behind one NAT.
// Give every PineVoice and Voice PE in the house a distinct value.
#define VA_DEVICE_ID "pinevoice"

// Sent as a query parameter so the id survives without a protocol change.
#define VA_WS_PATH "/?device_id=" VA_DEVICE_ID

// Keepalive period. The device pings and the backend answers with a pong;
// without traffic an idle WebSocket can be dropped silently by the backend or
// by anything NATing in between, and the firmware would not notice until its
// next wake failed.
#define VA_PING_INTERVAL_MS 20000

#endif
