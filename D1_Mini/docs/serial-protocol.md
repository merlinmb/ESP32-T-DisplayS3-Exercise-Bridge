# D1 Mini <-> LilyGo Serial Protocol

This document describes the current UART integration between the D1 Mini bridge firmware and the LilyGo T-Display S3 firmware in this repository.

It is a debugging reference for message framing, config sync, payload chunking, and the readiness handshake.

## Link Settings

- Electrical level: 3.3 V on both boards
- Wiring: crossed UART plus shared ground
- Baud rate: `38400`
- D1 serial bridge pins: `D5` TX, `D6` RX
- LilyGo serial bridge pins: GPIO18 RX, GPIO17 TX

## Wiring

```text
D1 D5 / GPIO14 (TX)  ---->  LilyGo GPIO18 / Serial1 RX
D1 D6 / GPIO12 (RX)  <----  LilyGo GPIO17 / Serial1 TX
D1 GND              -----  LilyGo GND
```

## Startup And Ready Handshake

On boot, the D1 emits status lines including:

- `SYSTEM:BOOT D1 mini serial bridge starting`
- `SYSTEM:UART_READY Serial TX/RX bridge online`
- `SYSTEM:HANDSHAKE PING`

The LilyGo can also probe readiness by sending:

- `PING`

The D1 answers with:

- `SYSTEM:PONG`
- `SYSTEM:READY` when Wi-Fi is connected
- `SYSTEM:NOT_READY` when Wi-Fi is unavailable

The LilyGo treats `SYSTEM:PONG`, `SYSTEM:UART_READY`, and `SYSTEM:BOOT` as proof that the proxy is online.

## Fetch Flow

The LilyGo requests upstream data with:

```text
GET:http://host:8082/api/exercise-load
```

When the D1 accepts the request it emits status lines such as:

- `SYSTEM:FETCH_START`
- `SYSTEM:RX GET command accepted`
- `SYSTEM:TX HTTP request starting`

If the upstream request succeeds, the D1 sends:

1. `SYSTEM:TX DATA bytes=<len>`
2. `SYSTEM:TX DATA len_echo=<len>`
3. `DATA_BEGIN:<len>`
4. One or more `DATA_CHUNK:<payload>` lines
5. `DATA_END`
6. `SYSTEM:FETCH_OK`

Current chunk size is `96` bytes per `DATA_CHUNK` line.

The LilyGo accumulates the chunked payload, validates the expected byte length, checks that the payload still looks like complete JSON, and only then parses it.

If the D1 fails the upstream request, it emits `ERROR:<reason>` lines such as `HTTP_Error_404` or `WiFi_Disconnected`.

## Config Sync Flow

The D1 is the source of truth for configuration. It pushes config on boot, on save, and when the LilyGo explicitly requests it.

### Request Types

The LilyGo can request:

- `CFG_REQ:ALL`
- `CFG_REQ:<key>`

### Framing

Every config transaction is framed as:

1. `CFG:BEGIN:<txid>:<item_count>:<checksum_hex>`
2. One or more `CFG:ITEM:<key>=<value>` lines
3. `CFG:END:<txid>`

The checksum is an uppercase 8-digit hexadecimal FNV-1a hash over newline-separated `key=value` pairs.

### Keys In Full Sync

The current full sync contains these keys:

- `srv_url`
- `brightness`
- `switch_sec`
- `refresh_min`
- `hist_months`
- `anim_pct`
- `anim_ms`
- `flip_screen`
- `mqtt_host`
- `mqtt_port`
- `mqtt_lcd`

### Acknowledgements

After the LilyGo receives `CFG:END`, it validates the transaction and replies with:

- `CFG_ACK:<txid>:OK`
- `CFG_ACK:<txid>:BAD_END`
- `CFG_ACK:<txid>:BAD_COUNT`

The D1 expects an acknowledgement within `1500 ms` and retries up to `3` times before giving up.

Current firmware behavior is slightly permissive on checksum mismatch: the LilyGo logs the mismatch, still accepts the payload, and acknowledges `OK`. That is useful to know when debugging stale or duplicated config syncs.

## Reset And Recovery

The LilyGo can request a WiFiManager reset by sending:

- `RESET_WM`

The D1 then clears Wi-Fi settings and reboots into its setup flow.

When the D1 loses Wi-Fi after previously being connected, it emits:

- `SYSTEM:WiFi Disconnected`
- `SYSTEM:NOT_READY`

When it reconnects, it emits:

- `SYSTEM:WiFi Connected`
- `SYSTEM:READY`

## MQTT Brightness Forwarding

If MQTT is configured on the D1, brightness messages from the broker are forwarded to the LilyGo as:

- `MQTT:BRIGHTNESS:<pct>`

Accepted payloads are parsed as integer percentages and clamped to the range `0-100` before forwarding.

## Practical Debug Order

When the display is not updating, check in this order:

1. D1 boot and ready lines
2. `PING` / `PONG` behavior
3. Config sync begin, item, end, and ack lines
4. `GET:<url>` request and `DATA_BEGIN` / `DATA_CHUNK` / `DATA_END` flow
5. Upstream `strava_bridge.py` endpoint in a browser