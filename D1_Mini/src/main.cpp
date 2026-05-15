#include <ESP8266WiFi.h>
#include <WiFiManager.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClient.h>
#include <SoftwareSerial.h>
#include <EEPROM.h>
#include <PubSubClient.h>
#include <ctype.h>
#include "bridge_defaults.h"

static WiFiManager wm;
static ESP8266WebServer s_web_cfg(8080);
static SoftwareSerial bridgeSerial(D6, D5);  // RX, TX on safe GPIOs (GPIO12, GPIO14)
static WiFiClient s_mqtt_wifi_client;
static PubSubClient s_mqtt(s_mqtt_wifi_client);

static constexpr uint8_t MAX_RETRIES = 3;
static constexpr size_t RX_BUF_SIZE = 320;
static constexpr uint32_t BRIDGE_UART_BAUD = 38400;
static constexpr uint8_t CFG_ITEM_COUNT = 11;
static constexpr uint32_t CFG_ACK_TIMEOUT_MS = 1500;
static constexpr uint8_t CFG_ACK_MAX_RETRIES = 3;
static constexpr uint32_t MQTT_RECONNECT_MS = 5000;
static constexpr size_t DATA_CHUNK_SIZE = 96;
static constexpr uint32_t CFG_MAGIC = 0x43464731UL;  // CFG1
static constexpr uint16_t CFG_VERSION = 1;
static constexpr char CFG_PORTAL_SSID[] = BRIDGE_PORTAL_SSID;
static constexpr char CFG_PORTAL_PASSWORD[] = BRIDGE_PORTAL_PASSWORD;
static constexpr bool CFG_PORTAL_HAS_PASSWORD = sizeof(BRIDGE_PORTAL_PASSWORD) > 1;

static uint8_t s_fail_counter = 0;
static bool s_last_wifi_connected = false;
static char s_rx_buf[RX_BUF_SIZE];
static size_t s_rx_len = 0;
static uint32_t s_cfg_next_txid = 1;
static uint32_t s_mqtt_last_reconnect_ms = 0;

struct PendingCfgTx {
    bool active;
    bool single_key;
    uint32_t txid;
    uint32_t checksum;
    uint8_t item_count;
    uint8_t retries_left;
    uint32_t deadline_ms;
    char key[24];
};

static PendingCfgTx s_cfg_tx = {};

struct BridgeConfig {
    uint32_t magic;
    uint16_t version;

    char srv_url[160];
    uint8_t brightness;
    uint16_t switch_sec;
    uint16_t refresh_min;
    uint8_t hist_months;
    uint8_t anim_pct;
    uint16_t anim_ms;
    uint8_t flip_screen;
    char mqtt_host[64];
    uint16_t mqtt_port;
    char mqtt_lcd[128];
};

static BridgeConfig s_cfg;

static WiFiManagerParameter *p_srv_url = nullptr;
static WiFiManagerParameter *p_brightness = nullptr;
static WiFiManagerParameter *p_switch_sec = nullptr;
static WiFiManagerParameter *p_refresh_min = nullptr;
static WiFiManagerParameter *p_hist_months = nullptr;
static WiFiManagerParameter *p_anim_pct = nullptr;
static WiFiManagerParameter *p_anim_ms = nullptr;
static WiFiManagerParameter *p_flip_screen = nullptr;
static WiFiManagerParameter *p_mqtt_host = nullptr;
static WiFiManagerParameter *p_mqtt_port = nullptr;
static WiFiManagerParameter *p_mqtt_lcd = nullptr;

static char s_brightness_buf[8];
static char s_switch_sec_buf[8];
static char s_refresh_min_buf[8];
static char s_hist_months_buf[8];
static char s_anim_pct_buf[8];
static char s_anim_ms_buf[8];
static char s_flip_screen_buf[8];
static char s_mqtt_port_buf[8];

static void logBoth(const char *msg) {
    Serial.println(msg);
    bridgeSerial.println(msg);
}

static void logBoth(const String &msg) {
    Serial.println(msg);
    bridgeSerial.println(msg);
}

static void logBothf(const char *fmt, ...) {
    char buf[220];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    Serial.println(buf);
    bridgeSerial.println(buf);
}

static bool parse_u8(const char *s, uint8_t &out) {
    if (!s || !s[0]) return false;
    char *end = nullptr;
    long v = strtol(s, &end, 10);
    if (!end || *end != '\0' || v < 0 || v > 255) return false;
    out = (uint8_t)v;
    return true;
}

static bool parse_u16(const char *s, uint16_t &out) {
    if (!s || !s[0]) return false;
    char *end = nullptr;
    long v = strtol(s, &end, 10);
    if (!end || *end != '\0' || v < 0 || v > 65535) return false;
    out = (uint16_t)v;
    return true;
}

static void cfg_set_defaults(BridgeConfig &cfg) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = CFG_MAGIC;
    cfg.version = CFG_VERSION;
    strncpy(cfg.srv_url, BRIDGE_SERVER_URL, sizeof(cfg.srv_url) - 1);
    cfg.brightness = BRIDGE_BRIGHTNESS;
    cfg.switch_sec = BRIDGE_SCREEN_SWITCH_SECS;
    cfg.refresh_min = BRIDGE_REFRESH_INTERVAL_MIN;
    cfg.hist_months = BRIDGE_HISTORY_MONTHS;
    cfg.anim_pct = BRIDGE_ANIM_TOP_PCT;
    cfg.anim_ms = BRIDGE_ANIM_PERIOD_MS;
    cfg.flip_screen = BRIDGE_FLIP_SCREEN ? 1 : 0;
    strncpy(cfg.mqtt_host, BRIDGE_MQTT_BROKER, sizeof(cfg.mqtt_host) - 1);
    cfg.mqtt_port = BRIDGE_MQTT_PORT;
    strncpy(cfg.mqtt_lcd, BRIDGE_MQTT_LCD_TOPIC, sizeof(cfg.mqtt_lcd) - 1);
}

static void cfg_apply_defaults(BridgeConfig &cfg) {
    if (cfg.brightness > 100) cfg.brightness = 100;
    if (cfg.switch_sec == 0) cfg.switch_sec = BRIDGE_SCREEN_SWITCH_SECS;
    if (cfg.refresh_min == 0) cfg.refresh_min = BRIDGE_REFRESH_INTERVAL_MIN;
    if (cfg.hist_months < 1 || cfg.hist_months > 12) cfg.hist_months = BRIDGE_HISTORY_MONTHS;
    if (cfg.anim_pct == 0 || cfg.anim_pct > 100) cfg.anim_pct = BRIDGE_ANIM_TOP_PCT;
    if (cfg.anim_ms == 0) cfg.anim_ms = BRIDGE_ANIM_PERIOD_MS;
    if (cfg.mqtt_port == 0) cfg.mqtt_port = BRIDGE_MQTT_PORT;
}

static void cfg_save() {
    s_cfg.magic = CFG_MAGIC;
    s_cfg.version = CFG_VERSION;
    EEPROM.put(0, s_cfg);
    EEPROM.commit();
}

static void cfg_load() {
    EEPROM.begin(sizeof(BridgeConfig));
    EEPROM.get(0, s_cfg);
    if (s_cfg.magic != CFG_MAGIC || s_cfg.version != CFG_VERSION) {
        cfg_set_defaults(s_cfg);
        cfg_save();
    }
    cfg_apply_defaults(s_cfg);
}

static void send_cfg_item(const char *key, const String &value) {
    String msg = String("CFG:ITEM:") + key + "=" + value;
    logBoth(msg);
}

static void send_cfg_item(const char *key, int value) {
    send_cfg_item(key, String(value));
}

static uint32_t fnv1a_update(uint32_t hash, const char *text) {
    if (!text) return hash;
    while (*text) {
        hash ^= (uint8_t)(*text++);
        hash *= 16777619UL;
    }
    return hash;
}

static uint32_t fnv1a_pair(uint32_t hash, const char *key, const String &value) {
    hash = fnv1a_update(hash, key);
    hash = fnv1a_update(hash, "=");
    hash = fnv1a_update(hash, value.c_str());
    hash = fnv1a_update(hash, "\n");
    return hash;
}

static bool cfg_value_for_key(const String &key, String &value) {
    if (key == "srv_url") {
        value = s_cfg.srv_url;
    } else if (key == "brightness") {
        value = String(s_cfg.brightness);
    } else if (key == "switch_sec") {
        value = String(s_cfg.switch_sec);
    } else if (key == "refresh_min") {
        value = String(s_cfg.refresh_min);
    } else if (key == "hist_months") {
        value = String(s_cfg.hist_months);
    } else if (key == "anim_pct") {
        value = String(s_cfg.anim_pct);
    } else if (key == "anim_ms") {
        value = String(s_cfg.anim_ms);
    } else if (key == "flip_screen") {
        value = String(s_cfg.flip_screen);
    } else if (key == "mqtt_host") {
        value = s_cfg.mqtt_host;
    } else if (key == "mqtt_port") {
        value = String(s_cfg.mqtt_port);
    } else if (key == "mqtt_lcd") {
        value = s_cfg.mqtt_lcd;
    } else {
        return false;
    }
    return true;
}

static uint32_t cfg_checksum_full() {
    uint32_t hash = 2166136261UL;
    hash = fnv1a_pair(hash, "srv_url", s_cfg.srv_url);
    hash = fnv1a_pair(hash, "brightness", String(s_cfg.brightness));
    hash = fnv1a_pair(hash, "switch_sec", String(s_cfg.switch_sec));
    hash = fnv1a_pair(hash, "refresh_min", String(s_cfg.refresh_min));
    hash = fnv1a_pair(hash, "hist_months", String(s_cfg.hist_months));
    hash = fnv1a_pair(hash, "anim_pct", String(s_cfg.anim_pct));
    hash = fnv1a_pair(hash, "anim_ms", String(s_cfg.anim_ms));
    hash = fnv1a_pair(hash, "flip_screen", String(s_cfg.flip_screen));
    hash = fnv1a_pair(hash, "mqtt_host", s_cfg.mqtt_host);
    hash = fnv1a_pair(hash, "mqtt_port", String(s_cfg.mqtt_port));
    hash = fnv1a_pair(hash, "mqtt_lcd", s_cfg.mqtt_lcd);
    return hash;
}

static void send_cfg_begin(uint32_t txid, uint8_t item_count, uint32_t checksum) {
    char checksum_hex[12];
    snprintf(checksum_hex, sizeof(checksum_hex), "%08lX", (unsigned long)checksum);
    String begin = String("CFG:BEGIN:") + txid + ":" + item_count + ":" + checksum_hex;
    logBoth(begin);
}

static void send_cfg_end(uint32_t txid) {
    logBoth(String("CFG:END:") + txid);
}

static void send_cfg_tx_full(uint32_t txid, uint32_t checksum) {
    send_cfg_begin(txid, CFG_ITEM_COUNT, checksum);
    send_cfg_item("srv_url", s_cfg.srv_url);
    send_cfg_item("brightness", s_cfg.brightness);
    send_cfg_item("switch_sec", s_cfg.switch_sec);
    send_cfg_item("refresh_min", s_cfg.refresh_min);
    send_cfg_item("hist_months", s_cfg.hist_months);
    send_cfg_item("anim_pct", s_cfg.anim_pct);
    send_cfg_item("anim_ms", s_cfg.anim_ms);
    send_cfg_item("flip_screen", s_cfg.flip_screen);
    send_cfg_item("mqtt_host", s_cfg.mqtt_host);
    send_cfg_item("mqtt_port", s_cfg.mqtt_port);
    send_cfg_item("mqtt_lcd", s_cfg.mqtt_lcd);
    send_cfg_end(txid);
}

static void send_cfg_tx_single(uint32_t txid, const char *key, const String &value, uint32_t checksum) {
    send_cfg_begin(txid, 1, checksum);
    send_cfg_item(key, value);
    send_cfg_end(txid);
}

static void cfg_tx_activate_full() {
    s_cfg_tx.active = true;
    s_cfg_tx.single_key = false;
    s_cfg_tx.txid = s_cfg_next_txid++;
    s_cfg_tx.item_count = CFG_ITEM_COUNT;
    s_cfg_tx.checksum = cfg_checksum_full();
    s_cfg_tx.retries_left = CFG_ACK_MAX_RETRIES;
    s_cfg_tx.deadline_ms = millis() + CFG_ACK_TIMEOUT_MS;
    s_cfg_tx.key[0] = '\0';
    send_cfg_tx_full(s_cfg_tx.txid, s_cfg_tx.checksum);
}

static bool cfg_tx_activate_key(const String &key) {
    String value;
    if (!cfg_value_for_key(key, value)) {
        return false;
    }

    s_cfg_tx.active = true;
    s_cfg_tx.single_key = true;
    s_cfg_tx.txid = s_cfg_next_txid++;
    s_cfg_tx.item_count = 1;
    s_cfg_tx.checksum = fnv1a_pair(2166136261UL, key.c_str(), value);
    s_cfg_tx.retries_left = CFG_ACK_MAX_RETRIES;
    s_cfg_tx.deadline_ms = millis() + CFG_ACK_TIMEOUT_MS;
    strncpy(s_cfg_tx.key, key.c_str(), sizeof(s_cfg_tx.key) - 1);
    s_cfg_tx.key[sizeof(s_cfg_tx.key) - 1] = '\0';
    send_cfg_tx_single(s_cfg_tx.txid, s_cfg_tx.key, value, s_cfg_tx.checksum);
    return true;
}

static void cfg_tx_resend() {
    if (!s_cfg_tx.active) return;

    if (s_cfg_tx.single_key) {
        String value;
        if (!cfg_value_for_key(String(s_cfg_tx.key), value)) {
            s_cfg_tx.active = false;
            logBoth("ERROR:CFG resend key missing");
            return;
        }
        send_cfg_tx_single(s_cfg_tx.txid, s_cfg_tx.key, value, s_cfg_tx.checksum);
    } else {
        s_cfg_tx.checksum = cfg_checksum_full();
        send_cfg_tx_full(s_cfg_tx.txid, s_cfg_tx.checksum);
    }
    s_cfg_tx.deadline_ms = millis() + CFG_ACK_TIMEOUT_MS;
}

static void cfg_tx_tick() {
    if (!s_cfg_tx.active) return;
    if ((int32_t)(millis() - s_cfg_tx.deadline_ms) < 0) return;

    if (s_cfg_tx.retries_left == 0) {
        logBoth(String("ERROR:CFG ack timeout txid=") + s_cfg_tx.txid);
        s_cfg_tx.active = false;
        return;
    }

    s_cfg_tx.retries_left--;
    logBoth(String("SYSTEM:CFG_RESEND txid=") + s_cfg_tx.txid + " left=" + s_cfg_tx.retries_left);
    cfg_tx_resend();
}

static void resetDevice() {
    logBoth("SYSTEM:Resetting WiFiManager settings");
    wm.resetSettings();
    ESP.restart();
}

static void announce_ready() {
    logBoth("SYSTEM:BOOT D1 mini serial bridge starting");
    logBoth("SYSTEM:UART_READY Serial TX/RX bridge online");
    logBoth("SYSTEM:HANDSHAKE PING");
    cfg_tx_activate_full();
}

static void handle_failure(const String &reason) {
    s_fail_counter++;
    logBoth("ERROR:" + reason + " | fail=" + String(s_fail_counter));

    if (s_fail_counter >= MAX_RETRIES) {
        logBoth("SYSTEM:Max retries reached, resetting credentials");
        resetDevice();
    }
}

static void publish_wifi_state() {
    bool now_connected = (WiFi.status() == WL_CONNECTED);
    if (now_connected && !s_last_wifi_connected) {
        logBoth("SYSTEM:WiFi Connected");
        logBoth("SYSTEM:READY");
        s_fail_counter = 0;
    } else if (!now_connected && s_last_wifi_connected) {
        logBoth("SYSTEM:WiFi Disconnected");
        logBoth("SYSTEM:NOT_READY");
    }
    s_last_wifi_connected = now_connected;
}

static void perform_fetch(const String &url) {
    if (WiFi.status() != WL_CONNECTED) {
        handle_failure("WiFi_Disconnected");
        return;
    }

    logBoth("SYSTEM:FETCH_START");
    logBoth("SYSTEM:RX GET command accepted");
    logBoth("SYSTEM:TX HTTP request starting");

    WiFiClient client;
    HTTPClient http;
    http.setTimeout(5000);

    if (!http.begin(client, url)) {
        handle_failure("Invalid_URL");
        return;
    }

    int http_code = http.GET();
    if (http_code > 0 && http_code == HTTP_CODE_OK) {
        String payload = http.getString();
        logBothf("SYSTEM:TX DATA bytes=%u", (unsigned)payload.length());
        bridgeSerial.println(String("SYSTEM:TX DATA len_echo=") + String((unsigned long)payload.length()));
        bridgeSerial.println(String("DATA_BEGIN:") + String((unsigned long)payload.length()));
        size_t sent = 0;
        while (sent < payload.length()) {
            size_t chunk_len = payload.length() - sent;
            if (chunk_len > DATA_CHUNK_SIZE) chunk_len = DATA_CHUNK_SIZE;
            bridgeSerial.print("DATA_CHUNK:");
            bridgeSerial.write((const uint8_t *)payload.c_str() + sent, chunk_len);
            bridgeSerial.print("\n");
            sent += chunk_len;
            delay(2);
        }
        bridgeSerial.println("DATA_END");
        Serial.println("DATA:" + payload);
        s_fail_counter = 0;
        logBoth("SYSTEM:FETCH_OK");
    } else {
        handle_failure("HTTP_Error_" + String(http_code));
    }

    http.end();
}

static void on_params_saved() {
    if (!p_srv_url) return;

    strncpy(s_cfg.srv_url, p_srv_url->getValue(), sizeof(s_cfg.srv_url) - 1);
    s_cfg.srv_url[sizeof(s_cfg.srv_url) - 1] = '\0';

    uint8_t u8 = 0;
    uint16_t u16 = 0;

    if (parse_u8(p_brightness->getValue(), u8)) s_cfg.brightness = u8;
    if (parse_u16(p_switch_sec->getValue(), u16)) s_cfg.switch_sec = u16;
    if (parse_u16(p_refresh_min->getValue(), u16)) s_cfg.refresh_min = u16;
    if (parse_u8(p_hist_months->getValue(), u8)) s_cfg.hist_months = u8;
    if (parse_u8(p_anim_pct->getValue(), u8)) s_cfg.anim_pct = u8;
    if (parse_u16(p_anim_ms->getValue(), u16)) s_cfg.anim_ms = u16;
    if (parse_u8(p_flip_screen->getValue(), u8)) s_cfg.flip_screen = u8 ? 1 : 0;
    strncpy(s_cfg.mqtt_host, p_mqtt_host->getValue(), sizeof(s_cfg.mqtt_host) - 1);
    s_cfg.mqtt_host[sizeof(s_cfg.mqtt_host) - 1] = '\0';
    if (parse_u16(p_mqtt_port->getValue(), u16)) s_cfg.mqtt_port = u16;
    strncpy(s_cfg.mqtt_lcd, p_mqtt_lcd->getValue(), sizeof(s_cfg.mqtt_lcd) - 1);
    s_cfg.mqtt_lcd[sizeof(s_cfg.mqtt_lcd) - 1] = '\0';

    cfg_apply_defaults(s_cfg);
    cfg_save();

    if (s_mqtt.connected()) {
        s_mqtt.disconnect();
    }
    s_mqtt_last_reconnect_ms = 0;

    logBoth("SYSTEM:CFG_SAVED");
    cfg_tx_activate_full();
}

static void init_wm_params() {
    snprintf(s_brightness_buf, sizeof(s_brightness_buf), "%u", (unsigned)s_cfg.brightness);
    snprintf(s_switch_sec_buf, sizeof(s_switch_sec_buf), "%u", (unsigned)s_cfg.switch_sec);
    snprintf(s_refresh_min_buf, sizeof(s_refresh_min_buf), "%u", (unsigned)s_cfg.refresh_min);
    snprintf(s_hist_months_buf, sizeof(s_hist_months_buf), "%u", (unsigned)s_cfg.hist_months);
    snprintf(s_anim_pct_buf, sizeof(s_anim_pct_buf), "%u", (unsigned)s_cfg.anim_pct);
    snprintf(s_anim_ms_buf, sizeof(s_anim_ms_buf), "%u", (unsigned)s_cfg.anim_ms);
    snprintf(s_flip_screen_buf, sizeof(s_flip_screen_buf), "%u", (unsigned)s_cfg.flip_screen);
    snprintf(s_mqtt_port_buf, sizeof(s_mqtt_port_buf), "%u", (unsigned)s_cfg.mqtt_port);

    p_srv_url = new WiFiManagerParameter("srv_url", "Bridge URL", s_cfg.srv_url, sizeof(s_cfg.srv_url));
    p_brightness = new WiFiManagerParameter("brightness", "Brightness 0-100", s_brightness_buf, sizeof(s_brightness_buf));
    p_switch_sec = new WiFiManagerParameter("switch_sec", "Screen switch sec", s_switch_sec_buf, sizeof(s_switch_sec_buf));
    p_refresh_min = new WiFiManagerParameter("refresh_min", "Refresh min", s_refresh_min_buf, sizeof(s_refresh_min_buf));
    p_hist_months = new WiFiManagerParameter("hist_months", "History months 1-12", s_hist_months_buf, sizeof(s_hist_months_buf));
    p_anim_pct = new WiFiManagerParameter("anim_pct", "Anim top pct", s_anim_pct_buf, sizeof(s_anim_pct_buf));
    p_anim_ms = new WiFiManagerParameter("anim_ms", "Anim period ms", s_anim_ms_buf, sizeof(s_anim_ms_buf));
    p_flip_screen = new WiFiManagerParameter("flip_screen", "Flip screen 0/1", s_flip_screen_buf, sizeof(s_flip_screen_buf));
    p_mqtt_host = new WiFiManagerParameter("mqtt_host", "MQTT host", s_cfg.mqtt_host, sizeof(s_cfg.mqtt_host));
    p_mqtt_port = new WiFiManagerParameter("mqtt_port", "MQTT port", s_mqtt_port_buf, sizeof(s_mqtt_port_buf));
    p_mqtt_lcd = new WiFiManagerParameter("mqtt_lcd", "MQTT LCD topic", s_cfg.mqtt_lcd, sizeof(s_cfg.mqtt_lcd));

    wm.addParameter(p_srv_url);
    wm.addParameter(p_brightness);
    wm.addParameter(p_switch_sec);
    wm.addParameter(p_refresh_min);
    wm.addParameter(p_hist_months);
    wm.addParameter(p_anim_pct);
    wm.addParameter(p_anim_ms);
    wm.addParameter(p_flip_screen);
    wm.addParameter(p_mqtt_host);
    wm.addParameter(p_mqtt_port);
    wm.addParameter(p_mqtt_lcd);

    wm.setSaveParamsCallback(on_params_saved);
}

static String html_attr(const char *s) {
    String out;
    for (; *s; ++s) {
        if (*s == '&')      out += F("&amp;");
        else if (*s == '"') out += F("&quot;");
        else if (*s == '<') out += F("&lt;");
        else if (*s == '>') out += F("&gt;");
        else                out += *s;
    }
    return out;
}

static void webcfg_handle_root() {
    bool ap_mode = (WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA);
    String ip = ap_mode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
    String html;
    html.reserve(6144);
    html += F("<!DOCTYPE html><html lang='en'><head>"
              "<meta charset='UTF-8'>"
              "<meta name='viewport' content='width=device-width,initial-scale=1'>"
              "<title>D1 Bridge Config</title>"
              "<style>"
              "*{box-sizing:border-box;margin:0;padding:0}"
              "body{background:#0d1117;color:#e6edf3;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;padding:20px}"
              "h1{color:#fc4c02;font-size:20px;margin-bottom:4px}"
              ".sub{color:#8b949e;font-size:13px;margin-bottom:24px}"
              ".warn{color:#d29922;font-size:12px;margin-left:8px}"
              ".card{background:#161b22;border:1px solid #30363d;border-radius:8px;padding:20px;margin-bottom:16px}"
              ".card h2{color:#e6edf3;font-size:14px;margin-bottom:14px;border-bottom:1px solid #30363d;padding-bottom:8px}"
              "label{display:block;color:#8b949e;font-size:12px;margin-bottom:4px;margin-top:10px}"
              "label:first-of-type{margin-top:0}"
              "input[type=text],input[type=number]{"
              "width:100%;background:#0d1117;border:1px solid #30363d;border-radius:6px;"
              "color:#e6edf3;padding:8px 10px;font-size:14px;outline:none}"
              "input:focus{border-color:#39d353}"
              "input[type=checkbox]{accent-color:#39d353}"
              "input[type=range]{width:100%;accent-color:#39d353}"
              ".range-row{display:flex;align-items:center;gap:10px;margin-top:4px}"
              ".range-row input{flex:1}"
              ".range-val{color:#39d353;font-size:13px;min-width:40px;text-align:right}"
              ".btn-row{display:grid;grid-template-columns:1fr 1fr 1fr;gap:8px;margin-top:16px}"
              ".btn-save,.btn-reboot,.btn-reset{border:none;border-radius:6px;padding:11px 6px;"
              "font-size:13px;font-weight:600;cursor:pointer;width:100%}"
              ".btn-save{background:#238636;color:#fff}"
              ".btn-save:hover{background:#2ea043}"
              ".btn-reboot{background:#1f6feb;color:#fff}"
              ".btn-reboot:hover{background:#388bfd}"
              ".btn-reset{background:#6e211a;color:#fff}"
              ".btn-reset:hover{background:#b91c1c}"
              "#toast{position:fixed;bottom:20px;left:50%;"
              "transform:translateX(-50%) translateY(20px);"
              "background:#1a7f37;color:#fff;padding:10px 20px;border-radius:8px;"
              "font-size:14px;opacity:0;transition:opacity .3s,transform .3s;"
              "pointer-events:none;z-index:999}"
              "</style></head><body>");
    html += F("<h1>D1 Mini Bridge</h1>");
    html += F("<div class='sub'>Device IP: ");
    html += ip;
    if (ap_mode) {
        html += F(" <span class='warn'>&#9888; Setup mode - connect to ");
        html += CFG_PORTAL_SSID;
        html += F(" then visit 192.168.4.1</span>");
    }
    html += F(":8080</div>");
    html += F("<form id='cfg' autocomplete='off'>");
    html += F("<div class='card'><h2>Strava Bridge</h2>"
              "<label>Bridge server URL (strava_bridge.py endpoint)</label>"
              "<input type='text' name='srv_url' value='");
    html += html_attr(s_cfg.srv_url);
    html += F("'></div>");
    html += F("<div class='card'><h2>Display</h2>"
              "<label>LCD Brightness (%)</label>"
              "<div class='range-row'>"
              "<input type='range' name='brightness' min='0' max='100' value='");
    html += s_cfg.brightness;
    html += F("' oninput='this.nextElementSibling.textContent=this.value+\"%\"'>"
              "<span class='range-val'>");
    html += s_cfg.brightness;
    html += F("%</span></div>"
              "<label>Screen switch interval (seconds)</label>"
              "<input type='number' name='switch_sec' min='5' max='3600' value='");
    html += s_cfg.switch_sec;
    html += F("'><label>Data refresh interval (minutes)</label>"
              "<input type='number' name='refresh_min' min='1' max='1440' value='");
    html += s_cfg.refresh_min;
    html += F("'><label>Grid history shown (months)</label>"
              "<input type='number' name='hist_months' min='1' max='12' value='");
    html += s_cfg.hist_months;
    html += F("'>"
              "<label style='display:flex;align-items:center;gap:8px;margin-top:10px;cursor:pointer'>"
              "<input type='checkbox' name='flip_screen' value='1'");
    if (s_cfg.flip_screen) html += F(" checked");
    html += F("> Flip screen 180&deg;</label></div>");
    html += F("<div class='card'><h2>Animation</h2>"
              "<label>Animate top % of active days</label>"
              "<div class='range-row'>"
              "<input type='range' name='anim_pct' min='1' max='100' value='");
    html += s_cfg.anim_pct;
    html += F("' oninput='this.nextElementSibling.textContent=this.value+\"%\"'>"
              "<span class='range-val'>");
    html += s_cfg.anim_pct;
    html += F("%</span></div>"
              "<label>Animation period (ms)</label>"
              "<input type='number' name='anim_ms' min='500' max='10000' value='");
    html += s_cfg.anim_ms;
    html += F("'></div>");
    html += F("<div class='card'><h2>MQTT</h2>"
              "<label>Broker host / IP (leave empty to disable)</label>"
              "<input type='text' name='mqtt_host' value='");
    html += html_attr(s_cfg.mqtt_host);
    html += F("'><label>Broker port</label>"
              "<input type='number' name='mqtt_port' min='1' max='65535' value='");
    html += s_cfg.mqtt_port;
    html += F("'><label>LCD brightness topic (0&#8211;100)</label>"
              "<input type='text' name='mqtt_lcd' value='");
    html += html_attr(s_cfg.mqtt_lcd);
    html += F("'></div>");
    html += F("<div class='btn-row'>"
              "<button type='button' class='btn-save' id='btnSave'>Save</button>"
              "<button type='button' class='btn-reboot' id='btnReboot'>Reboot</button>"
              "<button type='button' class='btn-reset' id='btnReset'>Factory Reset</button>"
              "</div>"
              "</form>"
              "<div id='toast'></div>"
              "<script>"
              "function showToast(m,ok){"
              "var t=document.getElementById('toast');"
              "t.textContent=m;"
              "t.style.background=ok?'#1a7f37':'#b91c1c';"
              "t.style.opacity='1';"
              "t.style.transform='translateX(-50%) translateY(0)';"
              "setTimeout(function(){t.style.opacity='0';"
              "t.style.transform='translateX(-50%) translateY(20px)';},2800);}"
              "document.getElementById('btnSave').onclick=function(){"
              "var p=new URLSearchParams(new FormData(document.getElementById('cfg')));"
              "fetch('/save',{method:'POST',"
              "headers:{'Content-Type':'application/x-www-form-urlencoded'},"
              "body:p.toString()})"
              ".then(function(r){return r.json();})"
              ".then(function(d){showToast(d.msg,d.ok);})"
              ".catch(function(){showToast('Save failed',false);});};"
              "document.getElementById('btnReboot').onclick=function(){"
              "if(!confirm('Reboot the device?'))return;"
              "fetch('/reboot',{method:'POST'})"
              ".then(function(){showToast('Rebooting...',true);});};"
              "document.getElementById('btnReset').onclick=function(){"
              "if(!confirm('This will erase saved settings and reboot. Continue?'))return;"
              "fetch('/reset',{method:'POST'})"
              ".then(function(){showToast('Resetting...',true);});};"
              "</script></body></html>");
    s_web_cfg.send(200, F("text/html"), html);
}

static void webcfg_handle_health() {
    s_web_cfg.send(200, F("text/plain"), F("ok"));
}

static void webcfg_handle_save() {
    if (s_web_cfg.method() != HTTP_POST) {
        s_web_cfg.send(405, F("text/plain"), F("Method Not Allowed"));
        return;
    }
    if (s_web_cfg.hasArg("srv_url")) {
        strncpy(s_cfg.srv_url, s_web_cfg.arg("srv_url").c_str(), sizeof(s_cfg.srv_url) - 1);
        s_cfg.srv_url[sizeof(s_cfg.srv_url) - 1] = '\0';
    }
    uint8_t u8 = 0;
    uint16_t u16 = 0;
    if (s_web_cfg.hasArg("brightness") && parse_u8(s_web_cfg.arg("brightness").c_str(), u8)) s_cfg.brightness = u8;
    if (s_web_cfg.hasArg("switch_sec") && parse_u16(s_web_cfg.arg("switch_sec").c_str(), u16)) s_cfg.switch_sec = u16;
    if (s_web_cfg.hasArg("refresh_min") && parse_u16(s_web_cfg.arg("refresh_min").c_str(), u16)) s_cfg.refresh_min = u16;
    if (s_web_cfg.hasArg("hist_months") && parse_u8(s_web_cfg.arg("hist_months").c_str(), u8)) s_cfg.hist_months = u8;
    if (s_web_cfg.hasArg("anim_pct") && parse_u8(s_web_cfg.arg("anim_pct").c_str(), u8)) s_cfg.anim_pct = u8;
    if (s_web_cfg.hasArg("anim_ms") && parse_u16(s_web_cfg.arg("anim_ms").c_str(), u16)) s_cfg.anim_ms = u16;
    s_cfg.flip_screen = s_web_cfg.hasArg("flip_screen") ? 1 : 0;
    if (s_web_cfg.hasArg("mqtt_host")) {
        strncpy(s_cfg.mqtt_host, s_web_cfg.arg("mqtt_host").c_str(), sizeof(s_cfg.mqtt_host) - 1);
        s_cfg.mqtt_host[sizeof(s_cfg.mqtt_host) - 1] = '\0';
    }
    if (s_web_cfg.hasArg("mqtt_port") && parse_u16(s_web_cfg.arg("mqtt_port").c_str(), u16)) s_cfg.mqtt_port = u16;
    if (s_web_cfg.hasArg("mqtt_lcd")) {
        strncpy(s_cfg.mqtt_lcd, s_web_cfg.arg("mqtt_lcd").c_str(), sizeof(s_cfg.mqtt_lcd) - 1);
        s_cfg.mqtt_lcd[sizeof(s_cfg.mqtt_lcd) - 1] = '\0';
    }

    cfg_apply_defaults(s_cfg);
    cfg_save();

    if (s_mqtt.connected()) s_mqtt.disconnect();
    s_mqtt_last_reconnect_ms = 0;
    logBoth("SYSTEM:CFG_SAVED");
    cfg_tx_activate_full();

    s_web_cfg.send(200, F("application/json"),
        F("{\"ok\":true,\"msg\":\"Saved. Config pushed to display.\"}"));
}

static void webcfg_handle_reboot() {
    if (s_web_cfg.method() != HTTP_POST) {
        s_web_cfg.send(405, F("text/plain"), F("Method Not Allowed"));
        return;
    }
    s_web_cfg.send(200, F("application/json"), F("{\"ok\":true}"));
    delay(500);
    ESP.restart();
}

static void webcfg_handle_reset() {
    if (s_web_cfg.method() != HTTP_POST) {
        s_web_cfg.send(405, F("text/plain"), F("Method Not Allowed"));
        return;
    }

    cfg_set_defaults(s_cfg);
    cfg_save();
    wm.resetSettings();

    s_web_cfg.send(200, F("application/json"), F("{\"ok\":true}"));
    delay(500);
    ESP.restart();
}

static void webcfg_start() {
    s_web_cfg.on("/", HTTP_GET, webcfg_handle_root);
    s_web_cfg.on("/health", HTTP_GET, webcfg_handle_health);
    s_web_cfg.on("/save", HTTP_POST, webcfg_handle_save);
    s_web_cfg.on("/reboot", HTTP_POST, webcfg_handle_reboot);
    s_web_cfg.on("/reset", HTTP_POST, webcfg_handle_reset);
    s_web_cfg.begin();
    logBothf("SYSTEM:WEB_CFG http://%s:8080/", WiFi.localIP().toString().c_str());
}

static void handle_command(const char *line) {
    if (!line || !line[0]) return;

    logBothf("SYSTEM:RX_LINE [%s]", line);

    if (strncmp(line, "GET:", 4) == 0) {
        perform_fetch(String(line + 4));
        return;
    }

    if (strcmp(line, "RESET_WM") == 0) {
        logBoth("SYSTEM:Manual Reset Triggered");
        resetDevice();
        return;
    }

    if (strcmp(line, "PING") == 0) {
        logBoth("SYSTEM:PONG");
        logBoth((WiFi.status() == WL_CONNECTED) ? "SYSTEM:READY" : "SYSTEM:NOT_READY");
        return;
    }

    if (strncmp(line, "CFG_ACK:", 8) == 0) {
        const char *payload = line + 8;
        const char *sep = strchr(payload, ':');
        if (!sep) {
            logBoth("ERROR:Bad_CFG_ACK");
            return;
        }

        uint32_t ack_txid = (uint32_t)strtoul(payload, nullptr, 10);
        const char *status = sep + 1;

        if (!s_cfg_tx.active || ack_txid != s_cfg_tx.txid) {
            logBothf("SYSTEM:CFG_ACK stale txid=%lu", (unsigned long)ack_txid);
            return;
        }

        if (strcmp(status, "OK") == 0) {
            logBothf("SYSTEM:CFG_ACK ok txid=%lu", (unsigned long)ack_txid);
            s_cfg_tx.active = false;
            return;
        }

        logBothf("SYSTEM:CFG_ACK fail txid=%lu status=%s", (unsigned long)ack_txid, status);
        if (s_cfg_tx.retries_left > 0) {
            s_cfg_tx.retries_left--;
            cfg_tx_resend();
        } else {
            s_cfg_tx.active = false;
        }
        return;
    }

    if (strncmp(line, "CFG_REQ", 7) == 0) {
        if (line[7] == '\0' || strcmp(line + 7, ":ALL") == 0) {
            cfg_tx_activate_full();
            return;
        }
        if (line[7] == ':') {
            String key = String(line + 8);
            if (!cfg_tx_activate_key(key)) {
                logBoth("ERROR:Unknown_Config_Key");
            }
            return;
        }
        logBoth("ERROR:Bad_CFG_REQ");
        return;
    }

    logBoth("ERROR:Unknown_Command");
}

static void serial_command_tick() {
    while (bridgeSerial.available() > 0) {
        char ch = (char)bridgeSerial.read();
        if (ch == '\r') continue;
        if (ch == '\n') {
            s_rx_buf[s_rx_len] = '\0';
            handle_command(s_rx_buf);
            s_rx_len = 0;
            continue;
        }

        if (s_rx_len < RX_BUF_SIZE - 1) {
            s_rx_buf[s_rx_len++] = ch;
        } else {
            s_rx_len = 0;
            handle_failure("Command_Overflow");
        }
    }
}

static bool mqtt_topic_valid() {
    return s_cfg.mqtt_lcd[0] != '\0';
}

static bool mqtt_parse_pct(const byte *payload, unsigned int len, uint8_t &pct_out) {
    if (!payload || len == 0 || len >= 16) return false;

    char buf[16];
    memcpy(buf, payload, len);
    buf[len] = '\0';

    char *start = buf;
    while (*start && isspace((unsigned char)*start)) ++start;

    char *end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1])) --end;
    *end = '\0';

    if (*start == '"' && end - start >= 2 && end[-1] == '"') {
        ++start;
        --end;
        *end = '\0';
        while (*start && isspace((unsigned char)*start)) ++start;
        while (end > start && isspace((unsigned char)end[-1])) --end;
        *end = '\0';
    }

    if (*start == '\0') return false;

    char *parse_end = nullptr;
    long raw = strtol(start, &parse_end, 10);
    if (parse_end == start) return false;

    while (*parse_end && isspace((unsigned char)*parse_end)) ++parse_end;
    if (*parse_end == '.') {
        ++parse_end;
        while (*parse_end == '0') ++parse_end;
        while (*parse_end && isspace((unsigned char)*parse_end)) ++parse_end;
    }
    if (*parse_end != '\0') return false;

    if (raw < 0) raw = 0;
    if (raw > 100) raw = 100;
    pct_out = (uint8_t)raw;
    return true;
}

static void mqtt_on_message(char *topic, byte *payload, unsigned int len) {
    if (!topic || !payload || !mqtt_topic_valid()) return;
    if (strcmp(topic, s_cfg.mqtt_lcd) != 0) return;

    uint8_t pct = 0;
    if (!mqtt_parse_pct(payload, len, pct)) {
        unsigned int preview_len = len < 32 ? len : 32;
        logBothf("SYSTEM:MQTT bad brightness payload topic=%s payload=%.*s",
                 topic,
                 (int)preview_len,
                 (const char *)payload);
        return;
    }

    if (s_cfg.brightness != pct) {
        s_cfg.brightness = pct;
        cfg_save();
    }

    bridgeSerial.print("MQTT:BRIGHTNESS:");
    bridgeSerial.println((unsigned)pct);
    Serial.printf("[MQTT] Brightness -> %u%%\n", (unsigned)pct);
}

static bool mqtt_try_connect() {
    if (WiFi.status() != WL_CONNECTED) return false;
    if (s_cfg.mqtt_host[0] == '\0') return false;

    s_mqtt.setServer(s_cfg.mqtt_host, s_cfg.mqtt_port);
    if (!s_mqtt.connect("D1Mini-Bridge")) {
        Serial.printf("[MQTT] Connect failed state=%d\n", s_mqtt.state());
        return false;
    }

    if (mqtt_topic_valid()) {
        bool ok = s_mqtt.subscribe(s_cfg.mqtt_lcd);
        Serial.printf("[MQTT] %s '%s'\n", ok ? "Subscribed" : "Subscribe failed", s_cfg.mqtt_lcd);
    } else {
        Serial.println("[MQTT] Connected with empty LCD topic");
    }
    return true;
}

static void mqtt_tick() {
    if (WiFi.status() != WL_CONNECTED || s_cfg.mqtt_host[0] == '\0') return;

    if (s_mqtt.connected()) {
        s_mqtt.loop();
        return;
    }

    uint32_t now = millis();
    if (now - s_mqtt_last_reconnect_ms < MQTT_RECONNECT_MS) return;
    s_mqtt_last_reconnect_ms = now;
    mqtt_try_connect();
}

void setup() {
    Serial.begin(115200);
    bridgeSerial.begin(BRIDGE_UART_BAUD);

    cfg_load();
    s_mqtt.setCallback(mqtt_on_message);

    WiFi.setAutoReconnect(true);
    WiFi.persistent(true);

    init_wm_params();

    wm.setConfigPortalBlocking(false);
    bool connected = CFG_PORTAL_HAS_PASSWORD
        ? wm.autoConnect(CFG_PORTAL_SSID, CFG_PORTAL_PASSWORD)
        : wm.autoConnect(CFG_PORTAL_SSID);

    if (connected || WiFi.status() == WL_CONNECTED) {
        wm.startWebPortal();
        logBothf("SYSTEM:WEB_PORTAL http://%s/", WiFi.localIP().toString().c_str());
        webcfg_start();
    } else {
        if (CFG_PORTAL_HAS_PASSWORD) {
            wm.startConfigPortal(CFG_PORTAL_SSID, CFG_PORTAL_PASSWORD);
        } else {
            wm.startConfigPortal(CFG_PORTAL_SSID);
        }
        logBoth("SYSTEM:NOT_READY");
        logBoth(String("SYSTEM:CFG_PORTAL AP=") + CFG_PORTAL_SSID + " host=192.168.4.1");
    }

    announce_ready();
    publish_wifi_state();
}

void loop() {
    wm.process();
    s_web_cfg.handleClient();
    publish_wifi_state();
    serial_command_tick();
    cfg_tx_tick();
    mqtt_tick();
}
