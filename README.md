# Strava Exercise Load Display (LilyGo + D1 Mini bridge)

A desk display that shows your Strava exercise load on a LilyGo T-Display S3. The display has no Wi-Fi of its own. An ESP8266 D1 Mini wired to it over UART handles Wi-Fi, configuration and HTTP fetches. A small Python service reads your [statistics-for-strava](https://github.com/robiningelbrecht/statistics-for-strava) SQLite database and serves compact JSON.

This is the split-board version of [ESP32-T-DisplayS3-Exercise](https://github.com/merlinmb/ESP32-T-DisplayS3-Exercise), where the T-Display S3 connects to Wi-Fi itself.

## How it fits together

```text
statistics-for-strava DB ──> strava_bridge.py (HTTP :8082) ──> D1 Mini (Wi-Fi, config, MQTT) ──UART 38400──> LilyGo T-Display S3 (UI)
```

| Folder | What it is |
|--------|------------|
| [`LilyGo/`](LilyGo/README.md) | T-Display S3 firmware (status, load grid, stats, calories grid, 7-day trend screens), plus `strava_bridge.py`, its Dockerfile, Compose file and `deploy.ps1` |
| [`D1_Mini/`](D1_Mini/README.md) | ESP8266 bridge firmware: WiFiManager setup, config page on port 8080, EEPROM settings, optional MQTT brightness |
| [`D1_Mini/docs/serial-protocol.md`](D1_Mini/docs/serial-protocol.md) | UART framing, handshake, config sync and payload chunking |

`D1_proxy_Lilygo.code-workspace` opens both PlatformIO projects in one VS Code window.

## Quick start

1. **Run the Python bridge** (from `LilyGo/`):

   ```powershell
   python strava_bridge.py --db C:\path\to\strava.db --port 8082
   ```

   Or with Docker: copy `.env.example` to `.env`, set `STRAVA_BRIDGE_DATA_DIR`, then run
   `docker compose -f docker-compose.strava-bridge.yml up -d --build`.
   Check it works at `http://<host>:8082/api/exercise-load`.

2. **Flash the D1 Mini** (from `D1_Mini/`): `pio run -e d1_mini -t upload`.
   You can put your own defaults in `include/bridge_local_config.h`, copied from the `.example` file. That file is git-ignored.

3. **Flash the LilyGo** (from `LilyGo/`): `pio run -e lilygo-t-display-s3 -t upload`.

4. **Wire the boards** (cross TX/RX, share ground; both are 3.3 V):

   | D1 Mini | | LilyGo T-Display S3 |
   |---------|---|---------------------|
   | D5 / GPIO14 (TX) | → | GPIO18 (Serial1 RX) |
   | D6 / GPIO12 (RX) | ← | GPIO17 (Serial1 TX) |
   | GND | — | GND |

5. **Configure**: on first boot, join the `ESP-Bridge-Setup` AP and open `http://192.168.4.1/` to set Wi-Fi. Then open `http://<d1-ip>:8080/` and enter the bridge URL. The D1 saves the settings and sends them to the display.

See the READMEs in each folder for screen details, configuration fields, MQTT brightness control and troubleshooting.

## License

MIT (see [`LilyGo/LICENSE`](LilyGo/LICENSE)).
