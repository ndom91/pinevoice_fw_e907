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
#include "va_config.h"

#define TAG "va_client"
#define VA_MIC_FRAME_BYTES 320
#define VA_MIC_FRAMES_PER_CHUNK 2
#define VA_MIC_CHUNK_BYTES (VA_MIC_FRAME_BYTES * VA_MIC_FRAMES_PER_CHUNK)
#define VA_MIC_QUEUE_CAPACITY 16
#define VA_MIC_PREROLL_FRAMES 25
#define VA_PLAYBACK_RATE 24000

static rws_socket socket;
static volatile bool streaming;
static nsfifo_t *playback_fifo;
static player_t *player;
static aos_mutex_t lock;
static aos_mutex_t playback_lock;
static aos_mutex_t mic_lock;
static aos_sem_t mic_sem;
static uint8_t mic_queue[VA_MIC_QUEUE_CAPACITY][VA_MIC_CHUNK_BYTES];
static uint8_t mic_queue_head;
static uint8_t mic_queue_tail;
static uint8_t mic_queue_count;
static uint8_t mic_live_chunk[VA_MIC_CHUNK_BYTES];
static uint8_t mic_live_frames;
static uint8_t mic_preroll[VA_MIC_PREROLL_FRAMES][VA_MIC_FRAME_BYTES];
static uint8_t mic_preroll_index;
static uint8_t mic_preroll_count;
static uint32_t mic_captured_frames;
static uint32_t mic_queued_chunks;
static uint32_t mic_dropped_chunks;
static uint32_t mic_sent_chunks;
static uint32_t mic_send_failures;
static long long mic_last_stats_ms;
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

static void mic_queue_push_locked(const uint8_t *data) {
    if (mic_queue_count == VA_MIC_QUEUE_CAPACITY) {
        // Keep the newest speech when Wi-Fi stalls instead of letting latency grow.
        mic_queue_head = (mic_queue_head + 1) % VA_MIC_QUEUE_CAPACITY;
        mic_queue_count--;
        mic_dropped_chunks++;
    }
    memcpy(mic_queue[mic_queue_tail], data, VA_MIC_CHUNK_BYTES);
    mic_queue_tail = (mic_queue_tail + 1) % VA_MIC_QUEUE_CAPACITY;
    mic_queue_count++;
    mic_queued_chunks++;
    aos_sem_signal(&mic_sem);
}

static bool mic_queue_pop(uint8_t *data) {
    bool available = false;

    aos_mutex_lock(&mic_lock, AOS_WAIT_FOREVER);
    if (mic_queue_count > 0) {
        memcpy(data, mic_queue[mic_queue_head], VA_MIC_CHUNK_BYTES);
        mic_queue_head = (mic_queue_head + 1) % VA_MIC_QUEUE_CAPACITY;
        mic_queue_count--;
        available = true;
    }
    aos_mutex_unlock(&mic_lock);
    return available;
}

static void mic_log_stats(bool force) {
    uint32_t captured;
    uint32_t queued;
    uint32_t dropped;
    uint32_t sent;
    uint32_t failures;
    long long now = aos_now_ms();

    aos_mutex_lock(&mic_lock, AOS_WAIT_FOREVER);
    if (!force && now - mic_last_stats_ms < 30000) {
        aos_mutex_unlock(&mic_lock);
        return;
    }
    mic_last_stats_ms = now;
    captured = mic_captured_frames;
    queued = mic_queued_chunks;
    dropped = mic_dropped_chunks;
    sent = mic_sent_chunks;
    failures = mic_send_failures;
    aos_mutex_unlock(&mic_lock);

    LOGI(TAG, "Mic health: captured=%u queued=%u sent=%u dropped=%u failed=%u",
         captured, queued, sent, dropped, failures);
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

    LOGI(TAG, "Connected to Voice PE Realtime at %s:%d, sent start message",
         va_config_host(), va_config_port());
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
        mic_log_stats(true);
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

    // Re-read KV each attempt so `kv set va_ws_host ...` takes effect on the
    // next retry instead of waiting for a reboot.
    va_config_reload();

    LOGI(TAG, "Attempting WebSocket connection to %s:%d", va_config_host(), va_config_port());

    next_socket = rws_socket_create();
    if (next_socket == NULL) {
        LOGE(TAG, "Unable to allocate realtime WebSocket");
        return;
    }
    rws_socket_set_scheme(next_socket, VA_WS_SCHEME);
    rws_socket_set_host(next_socket, va_config_host());
    rws_socket_set_path(next_socket, VA_WS_PATH);
    rws_socket_set_port(next_socket, va_config_port());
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
        if (mic_queue_pop(data)) {
            va_client_send_audio(data, sizeof(data));
            mic_log_stats(false);
        }
    }
}

static void mic_event(int source, mic_event_id_t event, void *data, int size) {
    UNUSED(source);
    if (event == MIC_EVENT_SESSION_START) {
        va_client_start_session();
        return;
    }
    if (event != MIC_EVENT_PCM_DATA || data == NULL || size != VA_MIC_FRAME_BYTES) {
        return;
    }

    aos_mutex_lock(&mic_lock, AOS_WAIT_FOREVER);
    memcpy(mic_preroll[mic_preroll_index], data, VA_MIC_FRAME_BYTES);
    mic_preroll_index = (mic_preroll_index + 1) % VA_MIC_PREROLL_FRAMES;
    if (mic_preroll_count < VA_MIC_PREROLL_FRAMES) {
        mic_preroll_count++;
    }
    mic_captured_frames++;

    if (streaming) {
        memcpy(mic_live_chunk + (mic_live_frames * VA_MIC_FRAME_BYTES), data, size);
        mic_live_frames++;
        if (mic_live_frames == VA_MIC_FRAMES_PER_CHUNK) {
            mic_queue_push_locked(mic_live_chunk);
            mic_live_frames = 0;
        }
    }
    aos_mutex_unlock(&mic_lock);
}

void va_client_init(void) {
    ply_conf_t player_config;
    aos_task_t task;
    utask_t *mic_task;

    LOGI(TAG, "Step 1: Creating mutexes and semaphores");
    aos_mutex_new(&lock);
    aos_mutex_new(&playback_lock);
    aos_mutex_new(&mic_lock);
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
    uint8_t preroll_chunk[VA_MIC_CHUNK_BYTES];
    uint8_t frame;
    uint8_t first;
    uint8_t preroll_frames;

    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    if (!socket_connected_locked()) {
        aos_mutex_unlock(&lock);
        light_show_state_set(LIGHT_SHOW_ERROR);
        return;
    }

    rws_socket_send_text(socket, "{\"type\":\"wake\"}");
    aos_mutex_unlock(&lock);

    // Wake-word detection completes after speech has already started. Replay a
    // small, bounded pre-roll so the first word is not lost to that delay.
    aos_mutex_lock(&mic_lock, AOS_WAIT_FOREVER);
    mic_queue_head = 0;
    mic_queue_tail = 0;
    mic_queue_count = 0;
    mic_live_frames = 0;
    streaming = true;
    mic_captured_frames = 0;
    mic_queued_chunks = 0;
    mic_dropped_chunks = 0;
    mic_sent_chunks = 0;
    mic_send_failures = 0;
    mic_last_stats_ms = aos_now_ms();
    preroll_frames = mic_preroll_count;
    first = (mic_preroll_index + VA_MIC_PREROLL_FRAMES - mic_preroll_count)
        % VA_MIC_PREROLL_FRAMES;
    if (preroll_frames % VA_MIC_FRAMES_PER_CHUNK != 0) {
        first = (first + 1) % VA_MIC_PREROLL_FRAMES;
        preroll_frames--;
    }
    for (frame = 0; frame < preroll_frames; frame++) {
        memcpy(preroll_chunk + ((frame % VA_MIC_FRAMES_PER_CHUNK) * VA_MIC_FRAME_BYTES),
               mic_preroll[(first + frame) % VA_MIC_PREROLL_FRAMES], VA_MIC_FRAME_BYTES);
        if (frame % VA_MIC_FRAMES_PER_CHUNK == VA_MIC_FRAMES_PER_CHUNK - 1) {
            mic_queue_push_locked(preroll_chunk);
        }
    }
    aos_mutex_unlock(&mic_lock);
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
    bool sent = false;

    aos_mutex_lock(&lock, AOS_WAIT_FOREVER);
    send = streaming && socket_connected_locked();
    if (!send || length == 0 || (length % 2) != 0) {
        aos_mutex_unlock(&lock);
        return;
    }

    if (rws_socket_send_bin_start(socket, (const char *)data, length)
            && rws_socket_send_bin_finish(socket, "", 0)) {
        sent = true;
    }
    aos_mutex_unlock(&lock);

    aos_mutex_lock(&mic_lock, AOS_WAIT_FOREVER);
    if (sent) {
        mic_sent_chunks++;
    } else {
        mic_send_failures++;
    }
    aos_mutex_unlock(&mic_lock);
}
