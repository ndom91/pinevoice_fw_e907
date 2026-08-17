#include <aos/kv.h>
#include <stdio.h>
#include <string.h>
#include <ulog/ulog.h>

#include "realtime_config.h"
#include "va_config.h"

#define TAG "va_config"

static char host[VA_CONFIG_HOST_MAX];
static int port;
static bool loaded;

bool va_config_reload(void) {
    char next_host[VA_CONFIG_HOST_MAX];
    char kv_host[VA_CONFIG_HOST_MAX];
    int next_port;
    int kv_port;

    memset(kv_host, 0, sizeof(kv_host));
    if (aos_kv_getstring(VA_CONFIG_HOST_KEY, kv_host, sizeof(kv_host)) >= 0 && kv_host[0] != '\0') {
        snprintf(next_host, sizeof(next_host), "%s", kv_host);
    } else {
        snprintf(next_host, sizeof(next_host), "%s", VA_WS_HOST);
    }

    // A port outside the valid range means the KV entry is unusable, not that
    // the operator wants port 0, so fall back rather than fail to connect.
    if (aos_kv_getint(VA_CONFIG_PORT_KEY, &kv_port) == 0 && kv_port > 0 && kv_port <= 65535) {
        next_port = kv_port;
    } else {
        next_port = VA_WS_PORT;
    }

    if (loaded && next_port == port && strcmp(next_host, host) == 0) {
        return false;
    }

    snprintf(host, sizeof(host), "%s", next_host);
    port = next_port;
    loaded = true;
    LOGI(TAG, "Realtime endpoint is %s:%d", host, port);
    return true;
}

const char *va_config_host(void) {
    if (!loaded) {
        va_config_reload();
    }
    return host;
}

int va_config_port(void) {
    if (!loaded) {
        va_config_reload();
    }
    return port;
}
