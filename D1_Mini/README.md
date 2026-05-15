# D1 Mini Serial Wi-Fi Bridge

This project runs on an ESP8266 D1 Mini and acts as the network and configuration bridge for the LilyGo T-Display S3 dashboard in the sibling [LilyGo](../LilyGo/README.md) project.

The D1 Mini joins Wi-Fi, exposes a small configuration UI, fetches exercise-load JSON from `strava_bridge.py`, optionally listens for MQTT brightness updates, and forwards everything to the LilyGo over a UART link.

If you want custom first-boot defaults, a custom setup AP name, or a setup AP password, copy `include/bridge_local_config.h.example` to `include/bridge_local_config.h` and edit the values there. The local file is git-ignored.

## 5-Minute Setup

1. Start the upstream Strava bridge from the sibling LilyGo folder:

	```powershell
	cd ..\LilyGo
	python strava_bridge.py --db C:\path\to\your\strava.sqlite3 --port 8082
	```

2. Flash the D1 firmware after updating `upload_port` in `platformio.ini` if needed:

	```powershell
	pio run -e d1_mini -t upload
	```

3. Wire the D1 to the LilyGo with crossed UART lines and shared ground:

	```text
	D1 D5 / GPIO14 (TX)  ---->  LilyGo GPIO18 / Serial1 RX
	D1 D6 / GPIO12 (RX)  <----  LilyGo GPIO17 / Serial1 TX
	D1 GND              -----  LilyGo GND
	```

4. If the D1 has no saved Wi-Fi credentials, join the setup AP from `bridge_local_config.h` (the example default is `ESP-Bridge-Setup`) and open `http://192.168.4.1/`.

5. After the D1 joins your network, open `http://<d1-ip>:8080/`, set the bridge URL, and save. The D1 stores the config locally and pushes it to the LilyGo.

For the matching display firmware steps, see [../LilyGo/README.md](../LilyGo/README.md).

## Wiring To LilyGo

Use a common ground and cross the UART lines:

| D1 Mini | Role | LilyGo T-Display S3 |
|---------|------|---------------------|
| `D5` / GPIO14 | TX from D1 | GPIO18 / `Serial1` RX |
| `D6` / GPIO12 | RX into D1 | GPIO17 / `Serial1` TX |
| `GND` | Ground | `GND` |

Both boards are 3.3 V devices, so no level shifter is required for this UART link. The bridge UART runs at `38400` baud.

## Configuration Fields

The D1 bridge owns the live configuration used by the display.

| Field | Key | Purpose |
|------|-----|---------|
| Bridge server URL | `srv_url` | Full `strava_bridge.py` endpoint URL |
| LCD brightness | `brightness` | Display brightness from `0-100` |
| Screen switch interval | `switch_sec` | Base display rotation interval in seconds |
| Data refresh interval | `refresh_min` | Minutes between fetches |
| Grid history shown | `hist_months` | Visible history window from `1-12` months |
| Animation top percent | `anim_pct` | Percent of active days that animate |
| Animation period | `anim_ms` | Breathing animation period in milliseconds |
| Flip screen | `flip_screen` | `0` normal, `1` rotate 180 degrees |
| MQTT broker | `mqtt_host` | Broker host or IP, empty disables MQTT |
| MQTT port | `mqtt_port` | MQTT broker port |
| LCD brightness topic | `mqtt_lcd` | Topic carrying brightness values from `0-100` |

## What It Does

- Connects the display stack to Wi-Fi using WiFiManager.
- Hosts a browser-based config page on port `8080`.
- Persists bridge and display settings in EEPROM.
- Fetches `GET /api/exercise-load` from the Python Strava bridge on behalf of the LilyGo.
- Pushes config updates back to the LilyGo over serial.
- Optionally subscribes to an MQTT topic and forwards brightness changes to the display.
- Provides a fallback setup AP using the local `BRIDGE_PORTAL_SSID` and `BRIDGE_PORTAL_PASSWORD` values when Wi-Fi credentials are not available.

## Architecture

The deployed stack has three parts:

1. `LilyGo/` renders the dashboard UI on the T-Display S3.
2. `D1_Mini/` provides Wi-Fi, config storage, HTTP fetches, and optional MQTT integration.
3. `LilyGo/strava_bridge.py` reads the Strava SQLite database and serves compact JSON.

At runtime, the LilyGo requests data from the D1 over UART, the D1 performs the HTTP fetch, and the LilyGo renders the returned payload.

## Serial Integration

The full framing, retries, checksums, and message catalog now live in [docs/serial-protocol.md](docs/serial-protocol.md).

Use that document when you need to debug:

- config sync transactions
- `GET:<url>` fetch flow and payload chunking
- `PING` / `READY` handshake behavior
- MQTT brightness forwarding

## MQTT Brightness Integration

If `mqtt_host` is configured, the D1 connects as `D1Mini-Bridge` and subscribes to `mqtt_lcd`.

Accepted payloads are integer percentages from `0` to `100`. The D1 clamps out-of-range values and forwards the result to the LilyGo.

## Troubleshooting

**D1 stays in setup mode**

- Connect to the configured setup AP and browse to `192.168.4.1`.
- Confirm your Wi-Fi credentials are valid and the network is 2.4 GHz.

## Sensitive Files

These files are intended to remain local only:

- `include/bridge_local_config.h`

Committed templates are provided here instead:

- `include/bridge_local_config.h.example`

**LilyGo shows proxy not ready**

- Check the UART wiring, especially crossed TX and RX.
- Confirm both boards share ground.
- Verify the D1 serial monitor shows `SYSTEM:READY`.

**No activity data reaches the display**

- Test the configured `srv_url` from a browser first.
- Confirm `strava_bridge.py` is running and can read the SQLite database.
- Review the D1 serial log for `HTTP_Error_*` or fetch timeout messages.

**Config changes do not appear on the display**

- Save again and watch for `SYSTEM:CFG_SAVED` followed by config sync messages.
- Check that the LilyGo UART link is still connected.

## Project Layout

```text
include/bridge_defaults.h    Checked-in sanitized defaults with optional local override
include/bridge_local_config.h.example
src/main.cpp              ESP8266 bridge firmware
platformio.ini            PlatformIO environment and upload settings
docs/serial-protocol.md   Serial framing and integration reference
```