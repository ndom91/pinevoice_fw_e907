#include <aos/kernel.h>
#include <avutil/named_straightfifo.h>
#include <librws.h>
#include <player.h>
#include <string.h>
#include <ulog/ulog.h>
#include <yoc/mic.h>

#include "../display/pwm_led/pwm_led.h"
#include "../wifi/app_net.h"
#include "realtime_config.h"
#include "va_client.h"

#define TAG "va_client"
#define VA_MIC_CHUNK_BYTES (320 * 5)
#define VA_PLAYBACK_RATE 24000

static rws_socket socket;
static bool streaming;
static nsfifo_t *playback_fifo;
static player_t *player;
static aos_mutex_t lock;
static aos_mutex_t playback_lock;
static aos_sem_t mic_sem;
static uint8_t mic_buffers[2][VA_MIC_CHUNK_BYTES];
static uint8_t mic_buffer_index;
static uint8_t mic_buffer_count;
static bool mic_buffer_ready;
// Last pong seen, used to notice a link that has gone quiet without the TCP
// stack noticing. Zeroed on connect so a fresh socket starts with a clean slate.
static long long last_pong_ms;
// True while the keepalive task is itself releasing the socket. The release
// makes librws fire socket_disconnected, which normally hands the socket to a
// release task of its own — doing that here would release it twice.
static bool self_releasing;

static bool socket_connected_locked(void) {
    return socket != NULL && rws_socket_is_connected(socket) == rws_true;
}

static void playback_close(void) {
    if (playback_fifo != NULL) {
        nsfifo_close(playback_fifo);
        playback_fifo = NULL;
    }
}

static void playback_finish(void) {
    aos_mutex_lock(&playback_lock, AOS_WAIT_FOREVER);
    if (playback_fifo != NULL) {
        nsfifo_set_eof(playback_fifo, 0, 1);
    }
    aos_mutex_unlock(&playback_lock);
}

static bool playback_active(void) {
    bool active;

    aos_mutex_lock(&playback_lock, AOS_WAIT_FOREVER);
    active = playback_fifo != NULL;
    aos_mutex_unlock(&playback_lock);
    return active;
}

static void player_event(void *unused, uint8_t type, const void *data, uint32_t length) {
    UNUSED(unused);
    UNUSED(data);
    UNUSED(length);

    if (type == PLAYER_EVENT_ERROR || type == PLAYER_EVENT_FINISH) {
        player_stop(player);
        aos_mutex_lock(&playback_lock, AOS_WAIT_FOREVER);
        playback_close();
        aos_mutex_unlock(&playback_lock);
        light_show_state_set(LIGHT_SHOW_READY);
    }
}

static void playback_start(void) {
    char url[128];

    if (playback_fifo != NULL) {
        return;
    }

    snprintf(url, sizeof(url),
             "fifo://va_tts?avformat=rawaudio&avcodec=pcm_s16le&channel=1&rate=%d",
             VA_PLAYBACK_RATE);
    playback_fifo = nsfifo_open(url, O_CREAT, 1024 * 1024);
    if (playback_fifo == NULL) {
        LOGE(TAG, "Unable to open realtime playback FIFO");
        return;
    }

    player_play(player, url, 0);
}

static void playback_write(const uint8_t *data, uint32_t length) {
    uint32_t offset = 0;

    aos_mutex_lock(&playback_lock, AOS_WAIT_FOREVER);
    playback_start();
    if (playback_fifo == NULL) {
        aos_mutex_unlock(&playback_lock);
        return;
    }

    while (offset < length) {
        char *position;
        int available = nsfifo_get_wpos(playback_fifo, &position, 10000);
        if (available <= 0) {
            LOGW(TAG, "Realtime playback FIFO stopped accepting audio");
            aos_mutex_unlock(&playback_lock);
            return;
        }

        uint32_t count = (uint32_t)available;
        if (count > length - offset) {
            count = length - offset;
        }
        memcpy(position, data + offset, count);
        nsfifo_set_wpos(playback_fifo, count);
        offset += count;
    }
    aos_mutex_unlock(&playback_lock);
}

static void socket_connected(rws_socket connected_socket) {
    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    socket = connected_socket;
    last_pong_ms = aos_now_ms();
    aos_mutex_unlock(&lock);

    // Send start message IMMEDIATELY - server expects this before sending hello
    rws_socket_send_text(connected_socket, "{\"type\":\"start\"}");

    LOGI(TAG, "Connected to Voice PE Realtime at %s:%d as '%s', sent start message",
         VA_WS_HOST, VA_WS_PORT, VA_DEVICE_ID);
}

static void release_socket_task(void *argument) {
    rws_socket_disconnect_and_release((rws_socket)argument);
}

static void socket_disconnected(rws_socket disconnected_socket) {
    aos_task_t task;
    rws_error error = rws_socket_get_error(disconnected_socket);

    LOGI(TAG, "WebSocket disconnected callback triggered");

    if (error != NULL) {
        LOGW(TAG, "Disconnect reason: %s (code: %d)",
             rws_error_get_description(error),
             rws_error_get_code(error));
    } else {
        LOGI(TAG, "Clean disconnect (no error)");
    }

    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    bool already_releasing = self_releasing;
    streaming = false;
    socket = NULL;
    aos_mutex_unlock(&lock);
    light_show_state_set(LIGHT_SHOW_SAT_CONN_PENDING);
    if (already_releasing) {
        // The keepalive task is inside rws_socket_disconnect_and_release for
        // this very socket and will free it when that returns. Spawning the
        // release task here as well would free it twice.
        return;
    }
    // librws calls this from its worker thread. Release from another task so it
    // can join only after this callback and its worker have returned.
    aos_task_new_ext(&task, "realtime_ws_free", release_socket_task,
                     disconnected_socket, 4096, AOS_DEFAULT_APP_PRI);
}

static void socket_text(rws_socket unused, const char *text, const unsigned int length, bool complete) {
    char message[512];
    UNUSED(unused);

    if (text == NULL) {
        LOGW(TAG, "Received NULL text message");
        return;
    }

    if (length >= sizeof(message)) {
        LOGW(TAG, "Received oversized text message (len=%d, max=%d)", length, sizeof(message));
        return;
    }

    if (!complete) {
        LOGW(TAG, "Received incomplete text message (len=%d), waiting for more...", length);
        return;
    }

    memcpy(message, text, length);
    message[length] = '\0';

    LOGI(TAG, "Received text message (%d bytes): %s", length, message);

    // Handle hello message from server
    if (strstr(message, "\"type\":\"hello\"") != NULL) {
        LOGI(TAG, "Received hello from server, connection established");
        light_show_state_set(LIGHT_SHOW_READY);
        // The periodic keepalive lives in keepalive_task; a single ping here
        // kept nothing alive beyond the first few seconds.
        return;
    }

    // Handle pong response from server
    if (strstr(message, "\"type\":\"pong\"") != NULL) {
        aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
        last_pong_ms = aos_now_ms();
        aos_mutex_unlock(&lock);
        LOGD(TAG, "Received pong from server");
        return;
    }

    if (strstr(message, "\"value\":\"listening\"") != NULL) {
        light_show_state_set(LIGHT_SHOW_LISTENING);
    } else if (strstr(message, "\"value\":\"thinking\"") != NULL) {
        light_show_state_set(LIGHT_SHOW_PROCESSING);
    } else if (strstr(message, "\"value\":\"replying\"") != NULL) {
        aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
        streaming = false;
        aos_mutex_unlock(&lock);
        light_show_state_set(LIGHT_SHOW_ANSWER);
    } else if (strstr(message, "\"value\":\"idle\"") != NULL) {
        aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
        streaming = false;
        aos_mutex_unlock(&lock);
        playback_finish();
        if (!playback_active()) {
            light_show_state_set(LIGHT_SHOW_READY);
        }
    }
}

static void socket_binary(rws_socket unused, const void *data, const unsigned int length, bool complete) {
    UNUSED(unused);
    UNUSED(complete);
    if (data != NULL && length > 0) {
        playback_write(data, length);
    }
}

static void connect_socket(void) {
    rws_socket next_socket;

    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    bool socket_exists = socket != NULL;
    aos_mutex_unlock(&lock);
    if (socket_exists) {
        return;
    }

    LOGI(TAG, "Attempting WebSocket connection to %s:%d", VA_WS_HOST, VA_WS_PORT);

    next_socket = rws_socket_create();
    if (next_socket == NULL) {
        LOGE(TAG, "Unable to allocate realtime WebSocket");
        return;
    }
    rws_socket_set_scheme(next_socket, VA_WS_SCHEME);
    rws_socket_set_host(next_socket, VA_WS_HOST);
    rws_socket_set_path(next_socket, VA_WS_PATH);
    rws_socket_set_port(next_socket, VA_WS_PORT);
    rws_socket_set_on_connected(next_socket, socket_connected);
    rws_socket_set_on_disconnected(next_socket, socket_disconnected);
    rws_socket_set_on_received_text(next_socket, socket_text);
    rws_socket_set_on_received_bin(next_socket, socket_binary);
    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    if (socket != NULL) {
        aos_mutex_unlock(&lock);
        rws_socket_delete(next_socket);
        return;
    }
    socket = next_socket;
    aos_mutex_unlock(&lock);
    if (!rws_socket_connect(next_socket)) {
        aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
        socket = NULL;
        aos_mutex_unlock(&lock);
        rws_socket_delete(next_socket);
    }
}

static void reconnect_task(void *unused) {
    UNUSED(unused);

    // Wait 5 seconds for network to be ready
    // WiFi typically connects within 13 seconds of boot, and this task starts at ~33 seconds
    LOGI(TAG, "Waiting 5 seconds before starting WebSocket reconnect loop...");
    aos_msleep(5000);
    LOGI(TAG, "Starting WebSocket reconnect loop");

    while (true) {
        connect_socket();
        aos_msleep(5000);
    }
}

static void keepalive_task(void *unused) {
    UNUSED(unused);

    // An idle WebSocket carries no traffic between turns, so a link that has
    // silently died (backend restart, NAT idle timeout, AP roam) looks
    // identical to a healthy one until the next wake fails. Ping periodically
    // and let the backend's pong prove the path is still there.
    while (true) {
        aos_msleep(VA_PING_INTERVAL_MS);

        aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
        if (!socket_connected_locked()) {
            aos_mutex_unlock(&lock);
            continue;
        }
        // Two intervals with no pong means the pings are going nowhere. Drop
        // the socket so the reconnect loop can build a fresh one; without this
        // the device sits on a dead link looking connected.
        long long silent_ms = aos_now_ms() - last_pong_ms;
        if (silent_ms > (VA_PING_INTERVAL_MS * 2)) {
            rws_socket dead = socket;
            socket = NULL;
            streaming = false;
            self_releasing = true;
            aos_mutex_unlock(&lock);
            LOGW(TAG, "No pong for %lld ms, dropping the socket to reconnect", silent_ms);
            light_show_state_set(LIGHT_SHOW_SAT_CONN_PENDING);
            // Blocks until librws has run its disconnect callback and joined
            // its worker, so clearing the flag afterwards is safe.
            rws_socket_disconnect_and_release(dead);
            aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
            self_releasing = false;
            aos_mutex_unlock(&lock);
            continue;
        }

        rws_socket_send_text(socket, "{\"type\":\"ping\"}");
        aos_mutex_unlock(&lock);
    }
}

static void mic_streamer_task(void *unused) {
    uint8_t data[VA_MIC_CHUNK_BYTES];
    UNUSED(unused);

    while (true) {
        aos_sem_wait(&mic_sem, AOS_WAIT_FOREVER);
        aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
        if (mic_buffer_ready) {
            uint8_t completed_buffer = mic_buffer_index ? 0 : 1;
            memcpy(data, mic_buffers[completed_buffer], sizeof(data));
            mic_buffer_ready = false;
            aos_mutex_unlock(&lock);
            va_client_send_audio(data, sizeof(data));
        } else {
            aos_mutex_unlock(&lock);
        }
    }
}

static void mic_event(int source, mic_event_id_t event, void *data, int size) {
    UNUSED(source);
    if (event == MIC_EVENT_SESSION_START) {
        va_client_start_session();
        return;
    }
    if (event != MIC_EVENT_PCM_DATA || data == NULL || size != 320) {
        return;
    }

    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    memcpy(mic_buffers[mic_buffer_index] + (320 * mic_buffer_count), data, size);
    mic_buffer_count++;
    if (mic_buffer_count == 5) {
        mic_buffer_count = 0;
        if (!mic_buffer_ready) {
            mic_buffer_index = mic_buffer_index ? 0 : 1;
            mic_buffer_ready = true;
            aos_sem_signal(&mic_sem);
        }
    }
    aos_mutex_unlock(&lock);
}

void va_client_init(void) {
    ply_conf_t player_config;
    aos_task_t task;
    utask_t *mic_task;

    LOGI(TAG, "Step 1: Creating mutexes and semaphores");
    aos_mutex_new(&lock);
    aos_mutex_new(&playback_lock);
    aos_sem_create(&mic_sem, 0, NULL);

    LOGI(TAG, "Step 2: Initializing player");
    player_conf_init(&player_config);
    player_config.resample_rate = 48000;
    player_config.event_cb = player_event;
    player = player_new(&player_config);

    LOGI(TAG, "Step 3: Registering microphone");
    aui_mic_register();

    LOGI(TAG, "Step 4: Creating mic task");
    mic_task = utask_new("realtime_mic", 10 * 1024, 20, AOS_DEFAULT_APP_PRI);

    LOGI(TAG, "Step 5: Initializing microphone");
    aui_mic_init(mic_task);
    aos_msleep(100);

    LOGI(TAG, "Step 6: Registering mic event handler");
    aui_mic_event_register(mic_event);

    LOGI(TAG, "Step 7: Starting microphone");
    aui_mic_start();

    LOGI(TAG, "Step 8: Creating streamer tasks");
    aos_task_new_ext(&task, "realtime_mic", mic_streamer_task, NULL, 4096, AOS_DEFAULT_APP_PRI);
    aos_task_new_ext(&task, "realtime_ws", reconnect_task, NULL, 6144, AOS_DEFAULT_APP_PRI);
    aos_task_new_ext(&task, "realtime_ka", keepalive_task, NULL, 3072, AOS_DEFAULT_APP_PRI);

    // Start PCM data flow after tasks are created - this enables audio streaming to server
    // and tells C906 to start forwarding PCM data via SESSION_START_EVENT
    LOGI(TAG, "Step 9: Starting PCM data flow");
    aos_msleep(100);  // Small delay to ensure tasks are ready
    aui_mic_control(MIC_CTRL_START_PCM);

    LOGI(TAG, "Voice assistant client initialized successfully");
}

static void delayed_init_task(void *unused) {
    UNUSED(unused);

    // Wait for network to be fully ready
    LOGI(TAG, "Waiting 30 seconds for network to stabilize...");
    aos_msleep(30000);

    LOGI(TAG, "Starting voice assistant client");
    va_client_init();
}

void va_client_delayed_init(void) {
    aos_task_t task;
    aos_task_new_ext(&task, "va_delayed_init", delayed_init_task, NULL, 4096, AOS_DEFAULT_APP_PRI);
}

bool va_client_is_connected(void) {
    bool connected;

    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    connected = socket_connected_locked();
    aos_mutex_unlock(&lock);
    return connected;
}

void va_client_start_session(void) {
    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    if (!socket_connected_locked()) {
        aos_mutex_unlock(&lock);
        light_show_state_set(LIGHT_SHOW_ERROR);
        return;
    }

    rws_socket_send_text(socket, "{\"type\":\"wake\"}");
    streaming = true;
    aos_mutex_unlock(&lock);
    light_show_state_set(LIGHT_SHOW_LISTENING);
}

void va_client_interrupt(void) {
    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    if (socket_connected_locked()) {
        rws_socket_send_text(socket, "{\"type\":\"interrupt\"}");
    }
    streaming = false;
    aos_mutex_unlock(&lock);
    light_show_state_set(LIGHT_SHOW_READY);
}

void va_client_send_audio(const uint8_t *data, uint32_t length) {
    bool send;

    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    send = streaming && socket_connected_locked();
    if (!send || length == 0 || (length % 2) != 0) {
        aos_mutex_unlock(&lock);
        return;
    }

    rws_socket_send_bin_start(socket, (const char *)data, length);
    rws_socket_send_bin_finish(socket, "", 0);
    aos_mutex_unlock(&lock);
}
