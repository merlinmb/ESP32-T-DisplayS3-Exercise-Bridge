# Strava Exercise Load Monitor

This project drives a LilyGo T-Display S3 as a Strava exercise-load dashboard. The firmware renders multiple on-device views, while a small local Python bridge reads the SQLite database produced by `statistics-for-strava` and exposes compact JSON for the device stack.

The display firmware does not access Wi-Fi directly. Network access, configuration storage, and optional MQTT brightness control are handled by the companion D1 Mini bridge in [../D1_Mini/README.md](../D1_Mini/README.md).

## 5-Minute Setup

1. Start the Python bridge:

   ```powershell
   python strava_bridge.py --db C:\path\to\your\strava.sqlite3 --port 8082
   ```

   For Docker or remote deployment, copy `.env.example` to `.env` and fill in your local bridge paths and host values first.

2. Flash the LilyGo firmware after updating `upload_port` and `monitor_port` in `platformio.ini` if needed:

   ```powershell
   pio run -e lilygo-t-display-s3 -t upload
   ```

3. Flash the companion D1 firmware using [../D1_Mini/README.md](../D1_Mini/README.md).

4. Wire the two boards:

   ```text
   LilyGo GPIO17 / Serial1 TX  ---->  D1 D6 / GPIO12 RX
   LilyGo GPIO18 / Serial1 RX  <----  D1 D5 / GPIO14 TX
   LilyGo GND                 -----  D1 GND
   ```

5. Open the D1 config page at `http://<d1-ip>:8080/`, set the bridge URL, and save.

If the D1 has no saved Wi-Fi credentials yet, join `ESP-Bridge-Setup` first and browse to `http://192.168.4.1/`.

For serial framing and config-sync details, see [../D1_Mini/docs/serial-protocol.md](../D1_Mini/docs/serial-protocol.md).

## What It Does

- Displays multiple on-device screens for status, exercise load, calories, and trends.
- Rotates automatically through available data screens once a valid payload is received.
- Receives configuration, HTTP payloads, and brightness updates from the D1 Mini over UART.
- Uses NVS so the display can retain synchronized settings locally.
- Supports optional MQTT-driven brightness, routed through the D1 Mini.

## Screen Functionality

The firmware uses five screen modes and switches between the ones that are currently valid:

1. **Status**
   - Shown while data is unavailable.
   - Displays proxy state, endpoint health, and setup status.
   - Covers startup, serial bridge loss, and upstream fetch failures.

2. **Exercise Load Grid**
   - Uses 53-week source data from the bridge in minutes per day.
   - Renders the most recent configurable history window from `1-12` months.
   - Shows month labels and separators for the visible range.
   - Can animate the most active days with a breathing effect.

3. **Exercise Stats**
   - Three cards: current month load, total active days, and busiest day.
   - Footer includes a relative data age indicator.

4. **Calories Grid**
   - Uses the same grid layout as the load view.
   - Colors cells from per-day calorie totals delivered by the bridge.

5. **7 Day Burn (Calorie Trend)**
   - Draws a smoothed 7-day sparkline with weekday markers.
   - Highlights the most recent day and its calorie value.
   - Shows a simple up, down, or flat trend marker.

### Rotation Behavior

- Before the first successful fetch, the status screen remains active.
- After valid data arrives, rotation includes load grid, stats, calories grid, and 7-day trend.
- Rotation is weighted so the stats view uses `screen_switch_secs`, while the other data screens use `screen_switch_secs * 3`.

### Hardware Buttons

- Left button (`BTN_A`) short press: move to the next available screen.
- Right button (`BTN_B`) short press: show a temporary proxy status overlay.
- Long press on `BTN_A` for 5 seconds: send `RESET_WM` to the D1 bridge.
- Long press on `BTN_B` for about 1.2 seconds: reboot the device.

## Architecture

The deployed stack has three parts:

1. Firmware in `src/` built with PlatformIO and Arduino for the LilyGo T-Display S3.
2. The D1 Mini serial/Wi-Fi bridge in [../D1_Mini/README.md](../D1_Mini/README.md), which owns Wi-Fi, the config UI, HTTP fetches, and MQTT.
3. A lightweight Python bridge in `strava_bridge.py` that reads the Strava statistics SQLite database and serves `GET /api/exercise-load`.

At runtime, the LilyGo requests data from the D1 over UART, the D1 fetches JSON from `strava_bridge.py`, and the LilyGo renders the result.

## Hardware Pairing

This firmware expects to be paired with the ESP8266 bridge firmware in [../D1_Mini/README.md](../D1_Mini/README.md).

| LilyGo T-Display S3 | Role | D1 Mini |
|---------------------|------|---------|
| GPIO17 / `Serial1` TX | TX from LilyGo | `D6` / GPIO12 RX |
| GPIO18 / `Serial1` RX | RX into LilyGo | `D5` / GPIO14 TX |
| `GND` | Ground | `GND` |

The LilyGo uses `38400` baud for this link. For framing and acknowledgements, see [../D1_Mini/docs/serial-protocol.md](../D1_Mini/docs/serial-protocol.md).

## Hardware Target

| Component | Details |
|-----------|---------|
| Board | LilyGo T-Display S3 |
| MCU | ESP32-S3 |
| Display | Integrated ST7789V 170x320 LCD |
| RGB LED | None on this board |
| Framework | Arduino via PlatformIO |
| UI | LVGL-style custom drawing pipeline |

The default PlatformIO environment is `lilygo-t-display-s3`.

## Data Contract

The Python bridge responds with JSON shaped like this:

```json
{
  "generated_at": "2026-05-08T12:00:00+00:00",
  "start": "2025-06-01",
  "weeks": 53,
  "days": [
    [0, 45.5, 320.0]
  ],
  "total_load": 12345.0,
  "total_activities": 156,
  "busiest_date": "2025-08-15",
  "busiest_load": 285.3
}
```

`start` is the Sunday for offset `0`. Each `days` entry is `[offset, load, calories]`, where:

- `offset` is days since `start`
- `load` is daily moving time in minutes
- `calories` is the total calories for that day, or `0` when the source schema does not provide calories

Zero-load days are omitted.

## Setup Notes

Copy the local bridge/deploy template before using Docker Compose or `deploy.ps1`:

```powershell
Copy-Item .env.example .env
```

The Python bridge computes the current week and `generated_at` in `Europe/London` by default so BST is applied automatically. Override that with `--timezone Area/City` or the `STRAVA_BRIDGE_TIMEZONE` environment variable if the bridge runs elsewhere.

To run the bridge with Docker after filling in `.env`:

```powershell
docker compose -f docker-compose.strava-bridge.yml up -d --build
```

To open the LilyGo serial monitor:

```powershell
pio device monitor -e lilygo-t-display-s3
```

## D1 Configuration Fields

These fields are edited on the D1 bridge and synchronized to the display over UART.

| Field | Key | Description |
|------|-----|-------------|
| Bridge server URL | `srv_url` | Full `strava_bridge.py` endpoint URL |
| LCD brightness | `brightness` | Display brightness from `0-100` |
| Screen switch interval | `switch_sec` | Base switch interval for screen rotation |
| Data refresh interval | `refresh_min` | How often the D1 refetches data |
| Grid history shown | `hist_months` | Visible months in grid screens from `1-12` |
| Flip screen | `flip_screen` | 180-degree rotation toggle |
| Animation top percent | `anim_pct` | Top percentage of active days that breathe |
| Animation period | `anim_ms` | Breathing animation period in ms |
| MQTT broker | `mqtt_host` | Broker host or IP |
| MQTT port | `mqtt_port` | Broker port |
| LCD brightness topic | `mqtt_lcd` | LCD brightness topic |

## Bridge Deployment Notes

`deploy.ps1` is a helper for copying the Python bridge files to a remote Docker host and restarting the container. It assumes SSH access and Docker Compose are already available on the target machine.

Before using it, check these values:

- `RemoteHost`
- `RemoteDir`
- `STRAVA_BRIDGE_PUBLIC_URL`
- `STRAVA_BRIDGE_DATA_DIR`

Those values are environment-specific, come from `.env`, and should stay out of tracked commits.

## Testing

Run the bridge tests with:

```powershell
python -m unittest discover -s tests -p test_strava_bridge.py
```

The test suite:

- Creates a temporary SQLite database.
- Verifies aggregate calculations.
- Starts a local ephemeral HTTP server and checks the API response.
- Checks schema fallback behavior for alternate date and calorie column names.
- Optionally checks a remote bridge endpoint using `STRAVA_BRIDGE_REMOTE_URL`.

## Sensitive Files

These files are intended to remain local only:

- `.env`
- `include/secrets.h`

Committed templates are provided here instead:

- `.env.example`
- `include/secrets.h.example`

If a real secret file was previously added to Git, ignoring it is not enough by itself. Remove it from the index with `git rm --cached <path>` and then commit the ignore/template changes.

## Project Layout

```text
include/
src/
  main.cpp                 Device setup, serial bridge handling, screen orchestration
  config.*                 NVS-backed device settings used after D1 sync
  strava_api.*             JSON parsing for bridge data received from the D1 proxy
  display_grid.*           53-week load and calorie grid screen logic
  display_stats.*          Stats screen
  display_status.*         Status and proxy-state rendering
  display_calorie_trend.*  7-day calorie trend screen
  web_server.*             Legacy direct-web config code, excluded from current build
  mqtt_client.*            Legacy direct-MQTT code, excluded from current build
strava_bridge.py           SQLite to JSON bridge service
docker-compose.strava-bridge.yml
deploy.ps1                 Optional remote bridge deployment helper
tests/test_strava_bridge.py
```

## Troubleshooting

**Blank screen after flash**

- Confirm you built `lilygo-t-display-s3`.
- Check serial output at `115200` baud.
- Verify the display powers up and the board is not browning out on USB.

**Device stuck waiting for proxy**

- Confirm the D1 Mini is powered, joined to Wi-Fi, and wired to GPIO17 and GPIO18.
- Check the D1 serial monitor and make sure it reports `SYSTEM:READY`.
- Verify the D1 config page has a valid bridge URL.

**No activity data appears**

- Verify the configured bridge URL from a browser first.
- Check that `strava_bridge.py` can read the SQLite database.
- Review LilyGo and D1 serial logs for fetch failures and proxy status messages.

**Config UI not reachable after Wi-Fi join**

- The config UI lives on the D1, not the LilyGo.
- Look up the D1 IP from serial output or DHCP leases.
- Ensure the laptop and D1 are on the same network.

## License

MIT. See `LICENSE`.
