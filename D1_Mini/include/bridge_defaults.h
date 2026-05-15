#pragma once

#if __has_include("bridge_local_config.h")
#include "bridge_local_config.h"
#endif

#ifndef BRIDGE_SERVER_URL
#define BRIDGE_SERVER_URL "http://bridge-host:8082/api/exercise-load"
#endif

#ifndef BRIDGE_BRIGHTNESS
#define BRIDGE_BRIGHTNESS 100
#endif

#ifndef BRIDGE_SCREEN_SWITCH_SECS
#define BRIDGE_SCREEN_SWITCH_SECS 15
#endif

#ifndef BRIDGE_REFRESH_INTERVAL_MIN
#define BRIDGE_REFRESH_INTERVAL_MIN 30
#endif

#ifndef BRIDGE_HISTORY_MONTHS
#define BRIDGE_HISTORY_MONTHS 6
#endif

#ifndef BRIDGE_ANIM_TOP_PCT
#define BRIDGE_ANIM_TOP_PCT 20
#endif

#ifndef BRIDGE_ANIM_PERIOD_MS
#define BRIDGE_ANIM_PERIOD_MS 2000
#endif

#ifndef BRIDGE_FLIP_SCREEN
#define BRIDGE_FLIP_SCREEN 0
#endif

#ifndef BRIDGE_MQTT_BROKER
#define BRIDGE_MQTT_BROKER ""
#endif

#ifndef BRIDGE_MQTT_PORT
#define BRIDGE_MQTT_PORT 1883
#endif

#ifndef BRIDGE_MQTT_LCD_TOPIC
#define BRIDGE_MQTT_LCD_TOPIC "cmnd/bridge/lcd_brightness"
#endif

#ifndef BRIDGE_PORTAL_SSID
#define BRIDGE_PORTAL_SSID "ESP-Bridge-Setup"
#endif

#ifndef BRIDGE_PORTAL_PASSWORD
#define BRIDGE_PORTAL_PASSWORD ""
#endif