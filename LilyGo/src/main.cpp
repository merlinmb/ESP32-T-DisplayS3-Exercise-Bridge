// Strava Exercise Load Monitor via ESP8266 serial WiFi proxy bridge.
// LilyGo T-Display S3, landscape 320x170.

#include <Arduino.h>
#include <ctype.h>
#include <OneButton.h>
#include "PINS_T_DISPLAY_S3.h"
#include "config.h"
#include "strava_api.h"
#include "display.h"
#include "display_calorie_trend.h"
#include "display_grid.h"
#include "display_stats.h"
#include "display_status.h"

// Screen indices
enum ScreenIndex {
    SCREEN_STATUS = 0,
    SCREEN_LOAD_GRID,
    SCREEN_STATS,
    SCREEN_CALORIES_GRID,
    SCREEN_CALORIE_TREND,
    SCREEN_COUNT,
};

enum ProxyState {
    PROXY_UNKNOWN = 0,
    PROXY_ONLINE,
    PROXY_ERROR,
};

// Globals
static Config     g_cfg;
static StravaData g_data;
static StravaData g_fetch_result;
static uint8_t    g_screen_index = SCREEN_STATUS;
static uint32_t   g_last_fetch_ms = 0;
static uint32_t   g_last_fetch_attempt_ms = 0;
static uint32_t   g_carousel_ms = 0;
static uint32_t   g_refresh_timer_ms = 0;
static bool       g_trend_refresh_pending = true;

static ProxyState g_proxy_state = PROXY_UNKNOWN;
static char       g_proxy_last_error[120] = "";

// Info overlay
static bool       g_info_visible = false;
static uint32_t   g_info_shown_ms = 0;

// Breathing animation (grid screens)
static float      g_anim_phase = 0.0f;
static uint32_t   g_anim_last_ms = 0;

// Buttons (active-LOW, internal pull-up)
static OneButton  btn_a(BTN_A, true, true);
static OneButton  btn_b(BTN_B, true, true);

// Serial bridge
static constexpr int      PROXY_UART_RX = 18;
static constexpr int      PROXY_UART_TX = 17;
static constexpr uint32_t PROXY_UART_BAUD = 38400;
static constexpr size_t   PROXY_RX_LINE_MAX = 21000;
static char               g_proxy_rx_line[PROXY_RX_LINE_MAX];
static size_t             g_proxy_rx_len = 0;
static char               g_proxy_data_buf[PROXY_RX_LINE_MAX];
static size_t             g_proxy_data_len = 0;
static bool               g_proxy_data_in_progress = false;
static uint32_t           g_last_cfg_req_ms = 0;
static bool               g_cfg_rx_in_progress = false;
static bool               g_cfg_rx_had_updates = false;
static Config             g_cfg_rx_staged;
static bool               g_cfg_rx_has_header = false;
static uint32_t           g_cfg_rx_txid = 0;
static uint32_t           g_cfg_rx_expected_checksum = 0;
static uint32_t           g_cfg_rx_running_checksum = 2166136261UL;
static uint8_t            g_cfg_rx_expected_items = 0;
static uint8_t            g_cfg_rx_received_items = 0;
static uint32_t           g_cfg_last_applied_txid = 0;
static bool               g_proxy_ready = false;
static bool               g_fetch_waiting_for_ready = false;
static uint32_t           g_proxy_expected_data_len = 0;
static uint32_t           g_last_ready_probe_ms = 0;

// Fetch flow via serial proxy
static const uint32_t FETCH_TIMEOUT_MS = 15000;
static const int      FETCH_MAX_RETRIES = 3;
static const uint32_t FETCH_RETRY_MS = 5000;

enum FetchState { FETCH_IDLE, FETCH_RUNNING, FETCH_DONE_OK, FETCH_DONE_FAIL };
static volatile FetchState g_fetch_state = FETCH_IDLE;
static uint32_t            g_fetch_started_ms = 0;
static uint8_t             g_fetch_attempt = 0;
static uint32_t            g_fetch_retry_due_ms = 0;

// Forward declarations
static void render_screen(uint8_t idx);
static void carousel_reset();
static bool screen_is_available(uint8_t idx);
static uint8_t first_available_screen();
static bool select_next_available_screen(uint8_t current, uint8_t &next);
static void advance_screen();
static void toggle_overlay();
static void parse_proxy_line(const char *line);
static void request_proxy_config();
static void cfg_sync_tick();
static void ready_probe_tick();
static void apply_proxy_payload(const char *payload);
static void mark_fetch_failed(const char *reason);

static uint32_t fnv1a_update(uint32_t hash, const char *text) {
    if (!text) return hash;
    while (*text) {
        hash ^= (uint8_t)(*text++);
        hash *= 16777619UL;
    }
    return hash;
}

static uint32_t fnv1a_pair(uint32_t hash, const char *key, const char *value) {
    hash = fnv1a_update(hash, key);
    hash = fnv1a_update(hash, "=");
    hash = fnv1a_update(hash, value ? value : "");
    hash = fnv1a_update(hash, "\n");
    return hash;
}

static void send_cfg_ack(uint32_t txid, const char *status) {
    Serial1.print("CFG_ACK:");
    Serial1.print(txid);
    Serial1.print(":");
    Serial1.println(status);
    Serial.printf("[Proxy] Sent CFG_ACK txid=%lu status=%s\n", (unsigned long)txid, status);
}

static bool parse_u16(const char *s, uint16_t &out) {
    if (!s || !s[0]) return false;
    char *end = nullptr;
    long v = strtol(s, &end, 10);
    if (!end || *end != '\0' || v < 0 || v > 65535) return false;
    out = (uint16_t)v;
    return true;
}

static bool parse_u8(const char *s, uint8_t &out) {
    if (!s || !s[0]) return false;
    char *end = nullptr;
    long v = strtol(s, &end, 10);
    if (!end || *end != '\0' || v < 0 || v > 255) return false;
    out = (uint8_t)v;
    return true;
}

static bool apply_cfg_item(Config &cfg, const char *key, const char *value) {
    if (!key || !value) return false;

    if (strcmp(key, "srv_url") == 0) {
        strncpy(cfg.strava_server_url, value, sizeof(cfg.strava_server_url) - 1);
        cfg.strava_server_url[sizeof(cfg.strava_server_url) - 1] = '\0';
        return true;
    }
    if (strcmp(key, "mqtt_host") == 0) {
        strncpy(cfg.mqtt_broker, value, sizeof(cfg.mqtt_broker) - 1);
        cfg.mqtt_broker[sizeof(cfg.mqtt_broker) - 1] = '\0';
        return true;
    }
    if (strcmp(key, "mqtt_lcd") == 0) {
        strncpy(cfg.mqtt_lcd_topic, value, sizeof(cfg.mqtt_lcd_topic) - 1);
        cfg.mqtt_lcd_topic[sizeof(cfg.mqtt_lcd_topic) - 1] = '\0';
        return true;
    }

    uint16_t u16 = 0;
    uint8_t u8 = 0;
    if (strcmp(key, "brightness") == 0 && parse_u8(value, u8)) {
        cfg.brightness = u8;
        return true;
    }
    if (strcmp(key, "switch_sec") == 0 && parse_u16(value, u16)) {
        cfg.screen_switch_secs = u16;
        return true;
    }
    if (strcmp(key, "refresh_min") == 0 && parse_u16(value, u16)) {
        cfg.refresh_interval_min = u16;
        return true;
    }
    if (strcmp(key, "hist_months") == 0 && parse_u8(value, u8)) {
        cfg.history_months = u8;
        return true;
    }
    if (strcmp(key, "anim_pct") == 0 && parse_u8(value, u8)) {
        cfg.anim_top_pct = u8;
        return true;
    }
    if (strcmp(key, "anim_ms") == 0 && parse_u16(value, u16)) {
        cfg.anim_period_ms = u16;
        return true;
    }
    if (strcmp(key, "flip_screen") == 0 && parse_u8(value, u8)) {
        cfg.flip_screen = u8 ? 1 : 0;
        return true;
    }
    if (strcmp(key, "mqtt_port") == 0 && parse_u16(value, u16)) {
        cfg.mqtt_port = u16;
        return true;
    }

    return false;
}

// Display brightness
// 16-step pulse-counting driver on GPIO38. NOT PWM - do not use ledcWrite.
static void apply_brightness(uint8_t level) {
    static bool    backlight_initialized = false;
    static uint8_t current_level = 0;
    static constexpr uint8_t kBacklightSteps = 16;

    if (level > kBacklightSteps) level = kBacklightSteps;

    if (!backlight_initialized) {
        pinMode(GFX_BL, OUTPUT);
        digitalWrite(GFX_BL, LOW);
        backlight_initialized = true;
    }

    if (level == 0) {
        digitalWrite(GFX_BL, LOW);
        delay(3);
        current_level = 0;
        return;
    }

    if (current_level == 0) {
        digitalWrite(GFX_BL, HIGH);
        current_level = kBacklightSteps;
        delayMicroseconds(30);
    }

    int from = kBacklightSteps - current_level;
    int to = kBacklightSteps - level;
    int pulses = (kBacklightSteps + to - from) % kBacklightSteps;
    for (int i = 0; i < pulses; ++i) {
        digitalWrite(GFX_BL, LOW);
        digitalWrite(GFX_BL, HIGH);
    }
    current_level = level;
}

void set_screen_brightness_pct(uint8_t pct) {
    if (pct > 100) pct = 100;
    uint8_t level = 0;
    if (pct != 0) {
        level = (uint8_t)((pct * 16UL + 99UL) / 100UL);
        if (level == 0) level = 1;
    }
    apply_brightness(level);
}

static const char *proxy_state_text() {
    switch (g_proxy_state) {
        case PROXY_ONLINE: return "online";
        case PROXY_ERROR:  return "error";
        default:           return "unknown";
    }
}

static void set_proxy_error(const char *msg) {
    g_proxy_state = PROXY_ERROR;
    if (msg && msg[0]) {
        strncpy(g_proxy_last_error, msg, sizeof(g_proxy_last_error) - 1);
        g_proxy_last_error[sizeof(g_proxy_last_error) - 1] = '\0';
    }
}

static void request_proxy_config() {
    Serial1.println("CFG_REQ:ALL");
    g_last_cfg_req_ms = millis();
    Serial.println("[Proxy] Requested cfg from D1");
}

static bool payload_looks_complete(const char *payload) {
    if (!payload) return false;

    size_t len = strlen(payload);
    if (len < 2) return false;

    size_t first = 0;
    while (first < len && isspace((unsigned char)payload[first])) first++;
    if (first >= len || payload[first] != '{') return false;

    size_t last = len - 1;
    while (last > first && isspace((unsigned char)payload[last])) last--;
    return payload[last] == '}';
}

static void apply_proxy_payload(const char *payload) {
    if (!payload) return;

    uint32_t rx_len = (uint32_t)strlen(payload);
    Serial.printf("[Proxy] DATA rx bytes=%lu\n", (unsigned long)rx_len);

    if (g_proxy_expected_data_len != 0 && rx_len < g_proxy_expected_data_len) {
        Serial.printf("[Proxy] Incomplete DATA payload: expected=%lu got=%lu\n",
                      (unsigned long)g_proxy_expected_data_len,
                      (unsigned long)rx_len);
        mark_fetch_failed("Incomplete payload from proxy");
        g_proxy_expected_data_len = 0;
        return;
    }

    if (!payload_looks_complete(payload)) {
        Serial.println("[Proxy] DATA payload appears truncated");
        mark_fetch_failed("Incomplete payload from proxy");
        g_proxy_expected_data_len = 0;
        return;
    }

    g_proxy_expected_data_len = 0;

    if (strava_parse_payload(payload, g_fetch_result)) {
        g_proxy_state = PROXY_ONLINE;
        g_proxy_last_error[0] = '\0';
        g_fetch_state = FETCH_DONE_OK;
    } else {
        mark_fetch_failed("Bad JSON payload");
    }
}

static void send_fetch_request() {
    const char *url = g_cfg.strava_server_url;
    if (!url[0]) {
        set_proxy_error("Server URL not configured");
        request_proxy_config();
        return;
    }
    Serial1.print("GET:");
    Serial1.println(url);
    g_fetch_started_ms = millis();
    g_last_fetch_attempt_ms = g_fetch_started_ms;
    g_fetch_state = FETCH_RUNNING;
    Serial.printf("[Proxy] GET attempt %u/%u -> %s\n",
                  (unsigned)g_fetch_attempt,
                  (unsigned)FETCH_MAX_RETRIES,
                  url);
}

static void start_fetch_cycle() {
    if (g_fetch_state == FETCH_RUNNING) return;
    if (!g_proxy_ready) {
        if (!g_fetch_waiting_for_ready) {
            Serial.println("[Fetch] Deferred: proxy not ready");
        }
        g_fetch_waiting_for_ready = true;
        render_screen(g_screen_index);
        return;
    }

    g_fetch_waiting_for_ready = false;
    g_fetch_attempt = 1;
    g_fetch_retry_due_ms = 0;
    send_fetch_request();
    render_screen(g_screen_index);
}

static void mark_fetch_failed(const char *reason) {
    if (reason && reason[0]) {
        Serial.printf("[Proxy] Fetch failed: %s\n", reason);
        set_proxy_error(reason);
    }
    g_fetch_state = FETCH_DONE_FAIL;
}

static void parse_proxy_line(const char *line) {
    if (!line || !line[0]) return;

    if (strncmp(line, "CFG:BEGIN", 9) == 0) {
        g_cfg_rx_staged = g_cfg;
        g_cfg_rx_in_progress = true;
        g_cfg_rx_had_updates = false;
        g_cfg_rx_has_header = false;
        g_cfg_rx_txid = 0;
        g_cfg_rx_expected_checksum = 0;
        g_cfg_rx_running_checksum = 2166136261UL;
        g_cfg_rx_expected_items = 0;
        g_cfg_rx_received_items = 0;

        if (line[9] == ':') {
            char tmp[96];
            strncpy(tmp, line + 10, sizeof(tmp) - 1);
            tmp[sizeof(tmp) - 1] = '\0';

            char *tok_txid = strtok(tmp, ":");
            char *tok_items = strtok(nullptr, ":");
            char *tok_checksum = strtok(nullptr, ":");
            if (tok_txid && tok_items && tok_checksum) {
                g_cfg_rx_txid = (uint32_t)strtoul(tok_txid, nullptr, 10);
                g_cfg_rx_expected_items = (uint8_t)strtoul(tok_items, nullptr, 10);
                g_cfg_rx_expected_checksum = (uint32_t)strtoul(tok_checksum, nullptr, 16);
                g_cfg_rx_has_header = true;
            }
        }

        Serial.println("[Proxy] CFG transaction begin");
        return;
    }

    if (strncmp(line, "CFG:ITEM:", 9) == 0) {
        const char *item = line + 9;
        const char *eq = strchr(item, '=');
        if (!eq) return;

        char key[48];
        size_t key_len = (size_t)(eq - item);
        if (key_len == 0 || key_len >= sizeof(key)) return;
        memcpy(key, item, key_len);
        key[key_len] = '\0';
        const char *value = eq + 1;

        if (!g_cfg_rx_in_progress) return;
        Config &target = g_cfg_rx_staged;
        if (apply_cfg_item(target, key, value)) {
            g_cfg_rx_had_updates = true;
            Serial.printf("[Proxy] CFG item applied: %s\n", key);
        } else {
            Serial.printf("[Proxy] CFG item ignored: %s\n", key);
        }

        if (g_cfg_rx_has_header) {
            g_cfg_rx_running_checksum = fnv1a_pair(g_cfg_rx_running_checksum, key, value);
            g_cfg_rx_received_items++;
        }
        return;
    }

    if (strncmp(line, "CFG:END", 7) == 0) {
        bool valid = g_cfg_rx_in_progress;
        const char *ack_status = "OK";
        bool checksum_mismatch = false;

        if (g_cfg_rx_has_header) {
            uint32_t end_txid = g_cfg_rx_txid;
            if (line[7] == ':') {
                end_txid = (uint32_t)strtoul(line + 8, nullptr, 10);
            }
            if (end_txid != g_cfg_rx_txid) {
                valid = false;
                ack_status = "BAD_END";
            } else if (g_cfg_rx_received_items != g_cfg_rx_expected_items) {
                valid = false;
                ack_status = "BAD_COUNT";
            } else if (g_cfg_rx_running_checksum != g_cfg_rx_expected_checksum) {
                checksum_mismatch = true;
                Serial.printf("[Proxy] CFG checksum mismatch txid=%lu expected=%08lX got=%08lX (accepting payload)\n",
                              (unsigned long)g_cfg_rx_txid,
                              (unsigned long)g_cfg_rx_expected_checksum,
                              (unsigned long)g_cfg_rx_running_checksum);
            }
        }

        if (valid && g_cfg_rx_has_header && g_cfg_rx_txid == g_cfg_last_applied_txid) {
            Serial.printf("[Proxy] CFG tx replay acknowledged. txid=%lu\n", (unsigned long)g_cfg_rx_txid);
        } else if (valid && g_cfg_rx_had_updates) {
            config_apply_defaults(g_cfg_rx_staged);
            g_cfg = g_cfg_rx_staged;
            config_save(g_cfg);
            set_screen_brightness_pct(g_cfg.brightness == 0 ? 35 : g_cfg.brightness);
            g_proxy_last_error[0] = '\0';
            if (g_proxy_state == PROXY_ERROR) g_proxy_state = PROXY_UNKNOWN;
            Serial.printf("[Proxy] CFG transaction committed. srv_url=%s\n", g_cfg.strava_server_url);
            render_screen(g_screen_index);
            if (g_cfg_rx_has_header) g_cfg_last_applied_txid = g_cfg_rx_txid;
        } else if (valid) {
            if (g_cfg_rx_has_header) g_cfg_last_applied_txid = g_cfg_rx_txid;
        }

        if (g_cfg_rx_has_header) {
            send_cfg_ack(g_cfg_rx_txid, valid ? "OK" : ack_status);
            if (!valid && !checksum_mismatch) {
                request_proxy_config();
            }
        }

        g_cfg_rx_in_progress = false;
        g_cfg_rx_had_updates = false;
        g_cfg_rx_has_header = false;
        return;
    }

    if (strncmp(line, "CFG:SRV_URL=", 12) == 0) {
        const char *srv_url = line + 12;
        if (srv_url[0] != '\0') {
            strncpy(g_cfg.strava_server_url, srv_url, sizeof(g_cfg.strava_server_url) - 1);
            g_cfg.strava_server_url[sizeof(g_cfg.strava_server_url) - 1] = '\0';
            config_save(g_cfg);
            g_proxy_last_error[0] = '\0';
            if (g_proxy_state == PROXY_ERROR) g_proxy_state = PROXY_UNKNOWN;
            Serial.printf("[Proxy] Applied srv_url from D1: %s\n", g_cfg.strava_server_url);
            render_screen(g_screen_index);
        }
        return;
    }

    if (strncmp(line, "SYSTEM:", 7) == 0) {
        Serial.printf("[Proxy] %s\n", line);
        if (strstr(line, "SYSTEM:PONG") != nullptr ||
            strstr(line, "SYSTEM:UART_READY") != nullptr ||
            strstr(line, "SYSTEM:BOOT") != nullptr) {
            g_proxy_state = PROXY_ONLINE;
            if (g_proxy_last_error[0] != '\0') {
                g_proxy_last_error[0] = '\0';
            }
        }
        if (strstr(line, "SYSTEM:TX DATA bytes=") == line ||
            strstr(line, "SYSTEM:TX DATA len_echo=") == line) {
            const char *eq = strchr(line, '=');
            if (eq && eq[1] != '\0') {
                g_proxy_expected_data_len = (uint32_t)strtoul(eq + 1, nullptr, 10);
                Serial.printf("[Proxy] Expecting DATA payload bytes=%lu\n",
                              (unsigned long)g_proxy_expected_data_len);
            }
        }

        if (strstr(line, "WiFi Connected") != nullptr) {
            g_proxy_state = PROXY_ONLINE;
            g_proxy_last_error[0] = '\0';
            g_proxy_ready = true;
        }
        if (strstr(line, "SYSTEM:READY") != nullptr) {
            g_proxy_ready = true;
        }
        if (strstr(line, "WiFi Disconnected") != nullptr ||
            strstr(line, "SYSTEM:NOT_READY") != nullptr) {
            g_proxy_ready = false;
            g_proxy_state = PROXY_ONLINE;
            if (g_proxy_last_error[0] == '\0') {
                strncpy(g_proxy_last_error, "Proxy WiFi not connected", sizeof(g_proxy_last_error) - 1);
                g_proxy_last_error[sizeof(g_proxy_last_error) - 1] = '\0';
            }
        }

        if (g_proxy_ready && g_fetch_waiting_for_ready && g_fetch_state == FETCH_IDLE) {
            Serial.println("[Fetch] Proxy became ready - sending deferred request");
            g_fetch_waiting_for_ready = false;
            g_fetch_attempt = 1;
            g_fetch_retry_due_ms = 0;
            send_fetch_request();
            render_screen(g_screen_index);
        }
        return;
    }

    if (strncmp(line, "ERROR:", 6) == 0) {
        set_proxy_error(line + 6);
        if (g_fetch_state == FETCH_RUNNING) mark_fetch_failed(line + 6);
        return;
    }

    if (strncmp(line, "MQTT:BRIGHTNESS:", 16) == 0) {
        uint8_t pct = 0;
        if (!parse_u8(line + 16, pct)) {
            Serial.printf("[Proxy] Ignored bad MQTT brightness payload: %s\n", line + 16);
            return;
        }
        if (pct > 100) pct = 100;

        g_cfg.brightness = pct;
        set_screen_brightness_pct(pct);
        config_save(g_cfg);
        Serial.printf("[Proxy] Applied MQTT brightness: %u%%\n", (unsigned)pct);
        return;
    }

    if (strncmp(line, "DATA_BEGIN:", 11) == 0) {
        g_proxy_data_in_progress = true;
        g_proxy_data_len = 0;
        uint32_t announced = (uint32_t)strtoul(line + 11, nullptr, 10);
        if (announced != 0) {
            g_proxy_expected_data_len = announced;
        }
        Serial.printf("[Proxy] DATA_BEGIN expected=%lu\n", (unsigned long)g_proxy_expected_data_len);
        return;
    }

    if (strncmp(line, "DATA_CHUNK:", 11) == 0) {
        if (!g_proxy_data_in_progress) return;
        const char *chunk = line + 11;
        size_t chunk_len = strlen(chunk);
        if (g_proxy_data_len + chunk_len >= (PROXY_RX_LINE_MAX - 1)) {
            g_proxy_data_in_progress = false;
            g_proxy_data_len = 0;
            mark_fetch_failed("Proxy payload buffer overflow");
            return;
        }
        memcpy(g_proxy_data_buf + g_proxy_data_len, chunk, chunk_len);
        g_proxy_data_len += chunk_len;
        g_proxy_data_buf[g_proxy_data_len] = '\0';
        return;
    }

    if (strcmp(line, "DATA_END") == 0) {
        if (!g_proxy_data_in_progress) {
            mark_fetch_failed("Unexpected DATA_END from proxy");
            return;
        }
        g_proxy_data_in_progress = false;
        apply_proxy_payload(g_proxy_data_buf);
        g_proxy_data_len = 0;
        return;
    }

    const char *payload = nullptr;
    if (strncmp(line, "DATA:", 5) == 0) {
        payload = line + 5;
    } else if (line[0] == '{' || line[0] == '[') {
        payload = line;
    }

    if (!payload) return;
    apply_proxy_payload(payload);
}

static void proxy_serial_tick() {
    while (Serial1.available() > 0) {
        char ch = (char)Serial1.read();
        if (ch == '\r') continue;
        if (ch == '\n') {
            g_proxy_rx_line[g_proxy_rx_len] = '\0';
            parse_proxy_line(g_proxy_rx_line);
            g_proxy_rx_len = 0;
            continue;
        }

        if (g_proxy_rx_len < (PROXY_RX_LINE_MAX - 1)) {
            g_proxy_rx_line[g_proxy_rx_len++] = ch;
        } else {
            g_proxy_rx_len = 0;
            mark_fetch_failed("Proxy line overflow");
        }
    }
}

static void fetch_tick() {
    if (g_fetch_state == FETCH_RUNNING) {
        if (millis() - g_fetch_started_ms >= FETCH_TIMEOUT_MS) {
            mark_fetch_failed("Timeout waiting proxy response");
        }
        return;
    }

    if (g_fetch_state == FETCH_DONE_OK) {
        g_fetch_state = FETCH_IDLE;
        g_fetch_attempt = 0;
        g_fetch_retry_due_ms = 0;
        g_last_fetch_ms = millis();
        g_data = g_fetch_result;
        g_trend_refresh_pending = true;
        Serial.println("[Fetch] Data applied");

        if (g_data.valid) {
            if (!screen_is_available(g_screen_index) || g_screen_index == SCREEN_STATUS) {
                g_screen_index = screen_is_available(SCREEN_LOAD_GRID)
                                 ? SCREEN_LOAD_GRID
                                 : first_available_screen();
            }
        }

        render_screen(g_screen_index);
        carousel_reset();
        return;
    }

    if (g_fetch_state == FETCH_DONE_FAIL) {
        g_fetch_state = FETCH_IDLE;
        if (g_fetch_attempt < FETCH_MAX_RETRIES) {
            g_fetch_attempt++;
            g_fetch_retry_due_ms = millis() + FETCH_RETRY_MS;
            Serial.printf("[Fetch] Retry scheduled (%u/%u)\n",
                          (unsigned)g_fetch_attempt,
                          (unsigned)FETCH_MAX_RETRIES);
        } else {
            Serial.println("[Fetch] All attempts failed");
            g_fetch_attempt = 0;
            g_fetch_retry_due_ms = 0;
        }
        render_screen(g_screen_index);
        return;
    }

    if (g_fetch_state == FETCH_IDLE && g_fetch_retry_due_ms != 0) {
        if ((int32_t)(millis() - g_fetch_retry_due_ms) >= 0) {
            g_fetch_retry_due_ms = 0;
            if (!g_proxy_ready) {
                g_fetch_waiting_for_ready = true;
                Serial.println("[Fetch] Retry deferred: proxy not ready");
                render_screen(g_screen_index);
            } else {
                send_fetch_request();
                render_screen(g_screen_index);
            }
        }
    }
}

// Screen availability
static bool screen_is_available(uint8_t idx) {
    switch (idx) {
        case SCREEN_STATUS:
            return !g_data.valid;
        case SCREEN_LOAD_GRID:
        case SCREEN_STATS:
        case SCREEN_CALORIES_GRID:
        case SCREEN_CALORIE_TREND:
            return g_data.valid;
        default:
            return false;
    }
}

static uint8_t first_available_screen() {
    for (uint8_t i = 0; i < SCREEN_COUNT; i++) {
        if (screen_is_available(i)) return i;
    }
    return SCREEN_STATUS;
}

static bool select_next_available_screen(uint8_t current, uint8_t &next) {
    for (int step = 0; step < (int)SCREEN_COUNT; step++) {
        uint8_t candidate = (uint8_t)((current + 1 + step) % SCREEN_COUNT);
        if (screen_is_available(candidate)) {
            next = candidate;
            return true;
        }
    }
    return false;
}

// Carousel
static void carousel_reset() { g_carousel_ms = millis(); }

static void carousel_tick() {
    uint16_t secs = g_cfg.screen_switch_secs ? g_cfg.screen_switch_secs : 5;
    if (millis() - g_carousel_ms < (uint32_t)secs * 1000UL) return;
    uint8_t next = 0;
    if (select_next_available_screen(g_screen_index, next)) {
        g_screen_index = next;
        render_screen(g_screen_index);
    }
    carousel_reset();
}

// Overlay
static void build_proxy_overlay_text(char *out, size_t out_len) {
    if (!out || out_len == 0) return;
    const char *url = g_cfg.strava_server_url[0] ? g_cfg.strava_server_url : "not configured";
    uint32_t age_min = (g_last_fetch_ms == 0) ? 0 : ((millis() - g_last_fetch_ms) / 60000UL);
    snprintf(out, out_len,
             "Proxy: %s\nLast update: %lu min ago\nURL: %.56s",
             proxy_state_text(),
             (unsigned long)age_min,
             url);
}

static void draw_info_overlay(TFT_eSprite &spr) {
    char text[180];
    build_proxy_overlay_text(text, sizeof(text));
    const int ox = (DISP_W - 260) / 2;
    const int oy = 10;
    spr.fillRoundRect(ox, oy, 260, 86, 8, RGB565(0x0D, 0x1B, 0x26));
    spr.drawRoundRect(ox, oy, 260, 86, 8, RGB565(0x39, 0xD3, 0x53));
    draw_multiline(spr, text, ox + 8, oy + 8, TFT_WHITE, 2, 20);
}

static void toggle_overlay() {
    g_info_visible = !g_info_visible;
    if (g_info_visible) g_info_shown_ms = millis() | 1u;
    render_screen(g_screen_index);
}

static void overlay_tick() {
    if (!g_info_visible) return;
    if (millis() - g_info_shown_ms >= 4000UL) {
        g_info_visible = false;
        render_screen(g_screen_index);
    }
}

// Status screen text builder
static void build_status_content(char *title, size_t title_sz,
                                 char *body, size_t body_sz,
                                 uint16_t &accent) {
    const char *server_url = g_cfg.strava_server_url[0] ? g_cfg.strava_server_url : "";
    const bool fetch_running = (g_fetch_state == FETCH_RUNNING);

    auto short_url = [&](char *dst, size_t dst_sz) {
        if (!server_url[0]) {
            strncpy(dst, "not configured", dst_sz - 1);
            dst[dst_sz - 1] = '\0';
        } else if (strlen(server_url) > 34) {
            memcpy(dst, server_url, 31);
            dst[31] = '.';
            dst[32] = '.';
            dst[33] = '.';
            dst[34] = '\0';
        } else {
            strncpy(dst, server_url, dst_sz - 1);
            dst[dst_sz - 1] = '\0';
        }
    };

    if (!server_url[0]) {
        strncpy(title, "Server not set", title_sz - 1);
        accent = C_RED_ERR;
        strncpy(body, "Set the Strava bridge URL in config before requesting data.", body_sz - 1);
    } else if (fetch_running && !g_data.valid) {
        strncpy(title, "Fetching via proxy", title_sz - 1);
        accent = C_CYAN;
        char url_s[36];
        short_url(url_s, sizeof(url_s));
        snprintf(body, body_sz, "Proxy: %s\nAttempt: %u/%u\n\nEndpoint:\n%s",
                 proxy_state_text(),
                 (unsigned)g_fetch_attempt,
                 (unsigned)FETCH_MAX_RETRIES,
                 url_s);
    } else if (g_proxy_state == PROXY_ERROR) {
        strncpy(title, "Connection failed", title_sz - 1);
        accent = C_RED_ERR;
        char url_s[36];
        short_url(url_s, sizeof(url_s));
        snprintf(body, body_sz, "Proxy error:\n%s\n\nEndpoint:\n%s",
                 g_proxy_last_error[0] ? g_proxy_last_error : "unknown",
                 url_s);
    } else {
        strncpy(title, "Waiting for data", title_sz - 1);
        accent = C_AMBER;
        char url_s[36];
        short_url(url_s, sizeof(url_s));
        snprintf(body, body_sz, "Proxy: %s\nEndpoint:\n%s\n\nNo payload received yet.",
                 proxy_state_text(),
                 url_s);
    }

    title[title_sz - 1] = '\0';
    body[body_sz - 1] = '\0';
}

// Central render dispatch
static uint32_t age_minutes() {
    if (g_last_fetch_ms == 0) return 0;
    return (millis() - g_last_fetch_ms) / 60000UL;
}

static void render_screen(uint8_t idx) {
    g_sprite.fillSprite(TFT_BLACK);
    switch (idx) {
        case SCREEN_STATUS: {
            char title[64] = "";
            char body[220] = "";
            uint16_t accent = C_CYAN;
            build_status_content(title, sizeof(title), body, sizeof(body), accent);
            display_status_render(g_sprite, title, body, accent);
            break;
        }
        case SCREEN_LOAD_GRID:
            display_grid_render(g_sprite, g_data, false, g_anim_phase, g_cfg);
            break;
        case SCREEN_STATS:
            display_stats_render(g_sprite, g_data, age_minutes());
            break;
        case SCREEN_CALORIES_GRID:
            display_grid_render(g_sprite, g_data, true, g_anim_phase, g_cfg);
            break;
        case SCREEN_CALORIE_TREND:
            display_calorie_trend_render(g_sprite, g_data);
            break;
        default:
            break;
    }

    if (g_info_visible) draw_info_overlay(g_sprite);
    display_push();
}

// Advance screen (button A click)
static void advance_screen() {
    uint8_t next = 0;
    if (!select_next_available_screen(g_screen_index, next)) return;
    g_screen_index = next;
    render_screen(g_screen_index);
    carousel_reset();
}

// Animation tick (10 fps breathing on grid screens)
static void anim_tick() {
    const bool on_grid = (g_screen_index == SCREEN_LOAD_GRID ||
                          g_screen_index == SCREEN_CALORIES_GRID);
    if (!on_grid) return;
    if (millis() - g_anim_last_ms < 100) return;
    g_anim_last_ms = millis();
    g_anim_phase = (sinf((float)millis() * 0.001f) + 1.0f) * 0.5f;
    render_screen(g_screen_index);
}

// Status screen tick
static void status_screen_tick() {
    static uint32_t s_last_ms = 0;
    if (millis() - s_last_ms < 1000UL) return;
    s_last_ms = millis();
    if (g_screen_index == SCREEN_STATUS && g_data.valid) {
        g_screen_index = screen_is_available(SCREEN_LOAD_GRID)
                         ? SCREEN_LOAD_GRID
                         : first_available_screen();
        render_screen(g_screen_index);
        carousel_reset();
    } else if (g_screen_index == SCREEN_STATUS) {
        render_screen(SCREEN_STATUS);
    }
}

// Bootstrap fetch retry
static void bootstrap_fetch_retry_tick() {
    static constexpr uint32_t kBootstrapRetryMs = 60000UL;
    if (g_data.valid) return;
    if (g_fetch_state != FETCH_IDLE) return;
    if (g_last_fetch_attempt_ms != 0 &&
        millis() - g_last_fetch_attempt_ms < kBootstrapRetryMs) return;
    start_fetch_cycle();
}

// Periodic data refresh timer
static void refresh_timer_tick() {
    if (g_refresh_timer_ms == 0) {
        g_refresh_timer_ms = millis();
        return;
    }

    uint32_t interval_ms = (uint32_t)(g_cfg.refresh_interval_min
                                      ? g_cfg.refresh_interval_min
                                      : 15) * 60000UL;
    if (millis() - g_refresh_timer_ms < interval_ms) return;
    g_refresh_timer_ms = millis();
    start_fetch_cycle();
}

static void cfg_sync_tick() {
    static constexpr uint32_t kCfgReqIntervalMs = 10000UL;
    if (g_cfg.strava_server_url[0] != '\0') return;
    if (millis() - g_last_cfg_req_ms < kCfgReqIntervalMs) return;
    request_proxy_config();
}

static void ready_probe_tick() {
    static constexpr uint32_t kReadyProbeMs = 5000UL;
    if (!g_fetch_waiting_for_ready || g_proxy_ready) return;
    if (millis() - g_last_ready_probe_ms < kReadyProbeMs) return;

    g_last_ready_probe_ms = millis();
    Serial1.println("PING");
    Serial.println("[Proxy] Sent readiness probe PING");
}

// Button callbacks
static void on_btn_a_click() {
    advance_screen();
}

static void on_btn_a_long_press() {
    Serial.println("[Buttons] A long press - resetting proxy WiFi settings");
    Serial1.println("RESET_WM");
    set_proxy_error("Reset command sent to proxy");
    render_screen(SCREEN_STATUS);
}

static void on_btn_b_click() {
    toggle_overlay();
}

static void on_btn_b_long_press() {
    Serial.println("[Buttons] B long press - rebooting");
    ESP.restart();
}

// setup
void setup() {
    Serial.begin(115200);
    Serial1.setRxBufferSize(PROXY_RX_LINE_MAX + 256);
    Serial1.begin(PROXY_UART_BAUD, SERIAL_8N1, PROXY_UART_RX, PROXY_UART_TX);

    config_load(g_cfg);
    Serial.printf("[Main] Loaded config: brightness=%u flip=%u\n",
                  g_cfg.brightness, g_cfg.flip_screen);

    display_init(g_cfg.flip_screen);
    set_screen_brightness_pct(100);

    btn_a.setPressMs(5000);
    btn_b.setPressMs(1200);
    btn_a.attachClick(on_btn_a_click);
    btn_a.attachLongPressStart(on_btn_a_long_press);
    btn_b.attachClick(on_btn_b_click);
    btn_b.attachLongPressStart(on_btn_b_long_press);

    if (g_cfg.brightness == 0) {
        set_screen_brightness_pct(35);
    } else {
        set_screen_brightness_pct(g_cfg.brightness);
    }

    render_screen(SCREEN_STATUS);
    carousel_reset();
    request_proxy_config();
    Serial1.println("PING");
    start_fetch_cycle();
}

// loop
void loop() {
    btn_a.tick();
    btn_b.tick();

    proxy_serial_tick();
    fetch_tick();
    overlay_tick();
    carousel_tick();
    anim_tick();
    bootstrap_fetch_retry_tick();
    refresh_timer_tick();
    cfg_sync_tick();
    ready_probe_tick();
    status_screen_tick();

    static uint32_t s_heartbeat_ms = 0;
    if (millis() - s_heartbeat_ms >= 5000UL) {
        s_heartbeat_ms = millis();
        Serial.printf("[Loop] alive proxy=%s free=%lu\n",
                      proxy_state_text(),
                      (unsigned long)ESP.getFreeHeap());
    }
}