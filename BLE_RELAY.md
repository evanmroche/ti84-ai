# BLE Relay Protocol

This document is the contract between the ESP32 firmware and the iOS app.
The ESP32 is a NimBLE GATT server. The iPhone is the central. The ESP32
notifies requests. The phone writes responses. Both sides react to BLE
events only. No polling. No bonding. No encryption in v1.

Firmware modules: `ble_protocol.h` (constants), `frame_codec.h` (wire
format), `relay_id.h` (id generator), `relay_policy.h` (retry/deferred
state machine), `ble_transport.h` (GATT server), `relay_client.h`
(request client), `photo_sender.h` (chunked photo stream),
`power_manager.h` (power policy), `time_sync.h` (RTC sync).

## GATT layout

All UUIDs must match the iOS app exactly.

| Item | UUID | Properties | Direction |
|------|------|------------|-----------|
| Service | `CF6CFB03-E882-4440-B6EA-A5A58B3D6363` | - | - |
| REQ | `E05F9EA2-DA51-4E06-91DF-BD829E3CD62B` | NOTIFY | ESP32 -> phone |
| RESP | `6B4821BA-0660-4685-8754-58209AA8B0D5` | WRITE | phone -> ESP32 |
| INFO | `7D0F0CCA-EF5C-4C18-B88E-14DA94063ABB` | READ | phone reads |

- The picker matches on the 128-bit service UUID in the primary
  advertising packet; the advertised name (`TI84-AI`) is cosmetic. Both
  fit in one 31-byte packet.
- Address type: public. The ESP32-S3 base MAC is stable across boots, so
  the app sees a stable peer.
- Advertising is connectable and restarts at once after a disconnect.
  One connection at a time.
- REQ supports notify only. The NimBLE host adds the CCCD. The ESP32
  notifies the head request only after the phone enables notifications.
- RESP accepts writes with or without response. The ESP32 reassembles
  frames from every write.
- No bonding, no encryption: the characteristics are open, so a locked
  iPhone never hits a pairing prompt mid-relay.
- Local MTU preference is 517 so iOS can pick its largest value (typical
  185/247). Everything must still work at the default 23.

## Frame format

Every frame carries a 3-byte header plus a payload chunk. One frame fits
in one ATT payload of at most MTU - 3 bytes.

| Byte | Field | Notes |
|------|-------|-------|
| 0 | msgId | uint8. Identifies one message; echoed by the phone. |
| 1 | fragIndex | uint8, 0-based fragment counter. |
| 2 | flags | bit0 = LAST fragment of this message. |
| 3+ | payload | Chunk bytes. Header + chunk <= MTU - 3. |

Rules:

- The chunk size is `MTU - 6` bytes: 17 at MTU 23, 179 at MTU 185, 511
  at MTU 517.
- Message caps are asymmetric. REQ (ESP32 -> phone) assembles up to
  32768 bytes; RESP (phone -> ESP32) up to 4096, which sizes the
  ESP32's fixed reassembly buffers. The 256-fragment ceiling (uint8
  fragIndex) bounds any message at 256 x (MTU - 6) bytes: about 130 KB
  at MTU 517, 45 KB at 185, 4.3 KB at 23. The send-side request budget
  is min(32768, 256 x (MTU - 6)), so a forced MTU-23 link degrades
  gracefully to small messages instead of failing to frame.
- msgId wraps 255 -> 0. The phone echoes it. The ESP32 never reuses a
  msgId while that request is still deferred, so retries (and deferred
  resends) always take a fresh msgId; responses are matched by the JSON
  id, never the msgId.
- Reassembly (both sides): partials are keyed by msgId. Fragment 0
  replaces any partial for that msgId. A duplicate (lower index) is
  ignored. A gap discards the partial - later fragments are ignored
  until a new fragment 0. A fragment > 0 with no partial is discarded.
  A partial whose last fragment arrived more than 5 s ago is discarded
  (a per-fragment clock: a steady stream never times out, however long
  it runs). Overflow (over the direction's cap: 32768 for REQ on the
  phone, 4096 for RESP on the ESP32) discards the partial and ignores
  the rest.

Golden vectors (from the app guide):

| Input | Wire bytes |
|-------|------------|
| msgId 0x2A, "hello world", 4 bytes/frag | `2A 00 00 68 65 6C 6C` `2A 01 00 6F 20 77 6F` `2A 02 01 72 6C 64` |
| msgId 0x07, empty message | `07 00 01` |
| msgId 0xFF, 8-byte payload at 8 bytes/frag | `FF 00 01` + the 8 payload bytes |

## Message payloads

Payloads are JSON strings inside the frame payload.

### Request (REQ notify)

```json
{
  "v": 1,
  "id": "0a1b2c3d4e5f6071",
  "method": "POST",
  "url": "https://openrouter.ai/api/v1/chat/completions",
  "headers": {
    "Content-Type": "application/json",
    "Authorization": "Bearer sk-or-..."
  },
  "body": "<escaped JSON body>",
  "b64": false,
  "timeoutMs": 7000
}
```

- `id` is the idempotency key: 16 lowercase hex chars from 64 random
  bits (`esp_random()`), unique across ESP32 reboots. The phone caches
  the last 32 responses by id on disk, across relaunches.
- One id per logical request. A retry of the same request reuses the id;
  a new request gets a new id.
- `timeoutMs` stays at or below 7000 so one round trip fits the phone's
  7 s HTTP limit per wake.
- The host must be on the phone's allowlist (starts empty). `*.example.com`
  matches subdomains only, not the bare domain. A missing host answers
  `not_allowed`.
- Requests over the request cap (32768 bytes, or 256 x (MTU - 6) when
  lower) are refused locally by the ESP32 (never sent); if one ever got
  through, the phone answers `too_large`.

### Response (RESP write)

```json
{
  "v": 1,
  "id": "0a1b2c3d4e5f6071",
  "status": 200,
  "headers": {},
  "body": "<escaped response body>",
  "b64": false,
  "err": null,
  "t": 1765200000000
}
```

- `id` echoes the request id. `too_large` arrives with `id: ""` and is
  the one response matched by msgId instead.
- `err` is ALWAYS present: a string or null. HTTP errors are NOT relay
  errors - a 404 arrives as `err: null, status: 404`.
- The phone picks the body encoding: always check `b64` before treating
  `body` as text. The ESP32 decodes base64 bodies when `b64` is true.
- `t` is Unix time in MILLISECONDS, fresh on every send including cached
  replays. Any response whose `t` is above 1700000000000 sets the ESP32
  RTC to `t + RTT/2` (RTT = last request fragment sent -> last response
  fragment received). Even an errored response syncs the clock. NTP is
  gone in BLE mode; there is no separate time request any more.
- The whole response JSON stays at or below 4096 bytes, escaping
  included.

### err values

| err | Meaning | Cached by phone | ESP32 reaction |
|-----|---------|-----------------|----------------|
| `null` | Done; body holds the HTTP body or error JSON. | yes | Finish the request. |
| `deferred` | Phone is working in the background. | yes | Hold open; resend the same id every 30 s. |
| `too_large` | Request over the request cap. | - | Terminal, no retry. |
| `timeout` | Phone gave up on its HTTP call. | no | Retry same id (fresh msgId) after backoff. |
| `network` | Phone-side network failure. | no | Retry same id (fresh msgId) after backoff. |
| `not_allowed` | Host not on the allowlist. | - | Terminal until the allowlist changes. |
| `bad_request` | Phone could not parse the request. | - | Terminal (firmware bug). |

A duplicate id arriving while the phone still runs the first copy is
ignored by the phone (it sends nothing), so deferred resends are cheap
no-ops until the final result is ready.

### Photo message (REQ notify, method PHOTO)

After a snap-solve answers, the ESP32 streams a full-resolution copy of
the photo to the phone. The model's image is downscaled to fit the
request cap; the saved copy is not. Each chunk is its own frame message
wrapped in a PHOTO envelope:

```json
{"v":1,"id":"<id>","method":"PHOTO","url":"","body":"<base64 chunk>",
 "b64":true,"chunk":0,"chunks":27,"timeoutMs":7000}
```

- One chunk is one frame message: 3900 base64 chars, a msgId from the
  shared transport counter. Reassembly and the request cap apply per
  chunk, never across chunks (3900 B fits every cap).
- The id is one fresh relay id for the whole photo. The phone
  accumulates chunks by id, saves the decoded JPEG to the photo library
  when the last chunk lands, and answers once with that id (err null,
  status 200). Intermediate chunks get no answer.
- The ESP32 ignores the photo answer: the relay is idle and the id is
  unknown to the request client. Chunks are fire-and-forget; the queue
  and notify back-pressure pace the stream. A lost chunk means the
  phone answers `bad_request` instead of saving.
- Queue etiquette: at most kQueueLimit-1 photo entries are ever queued,
  so a relay request always has a free slot. `headSent()` ignores photo
  heads, so a request queued behind chunks starts its deadline only
  when its own frames went out.
- The photo preset is a compile-time knob: `PHOTO_FRAMESIZE` /
  `PHOTO_JPEG_QUALITY` in config.h. The default (SVGA q10) lands near
  60-90 KB of JPEG: about 20-30 chunks, a second or two of BLE after
  the answer.

## Timing and retry policy

Constants live in `ble_protocol.h`; the state machine lives in
`relay_policy.h` (pure, unit-tested).

| Constant | Value | Meaning |
|----------|-------|---------|
| kTimeoutMs | 7000 | Request `timeoutMs`: the phone's HTTP budget. |
| kResponseTimeoutMs | 10000 | ESP32 per-attempt deadline (timeoutMs + 3000). |
| kDeferredResendMs | 30000 | Resend the same id while deferred. |
| kDeferredMaxMs | 120000 | Give up after this long deferred. |
| kRetries | 3 | Retries per request, same id, fresh msgId. |
| kRetryBackoffMs | 1000, 5000, 15000 | Backoff before each retry. |
| kQueueLimit | 4 | Pending requests before the queue rejects new ones. |

Flow per attempt:

1. The ESP32 notifies all frames of the head request.
2. Once the last fragment went out, the 10 s deadline starts (it also
   anchors the RTT measurement used for clock sync).
3. A retryable outcome (deadline, phone `timeout`, phone `network`)
   backs off, then re-sends the SAME id under a FRESH msgId.
4. After 3 retries the request fails with "relay timeout".
5. `deferred` holds the request open: the same id is resent every 30 s
   (fresh msgId each time) until a final result arrives or 120 s pass.

Back-pressure: every `notify()` return is checked. When the NimBLE mbuf
pool is full (BLE_HS_ENOMEM) the pump stops without advancing the
offset, so the remaining fragments go out on the next poll.

## Vision path under the request cap

The snap-solve path budgets the image (`OpenAI::visionImageBudget`) and
`Camera::captureBase64Fit` walks the sensor down until the capture fits:
configured preset -> SVGA q10 -> VGA q10 -> QVGA q12 -> QQVGA q10 ->
QQVGA q20 -> 96x96 q20, then restores the configured preset.

The budget is MTU-aware. On a healthy link (MTU >= 134) the cap is the
full 32768 bytes: after the envelope, API key, model, and prompt
(~1.5 KB), roughly 30 KB of base64 is left, so documents land on SVGA
(800x600) - 25x the linear resolution of the old QQVGA floor. A forced
MTU-23 link shrinks the budget to ~4 KB and steps the ladder down to
QQVGA as before. Fine print readability still depends on focus: the
fixed-focus module has one sweet spot, usually near 1 m.

## Power policy (Mode A: stay connected)

The link stays up. The ESP32 never drops the phone on its own.

Advertising:

- 20 ms interval for the first 30 s after boot or disconnect. This makes
  reconnection fast. Advertising restarts at once on disconnect.
- 417.5 ms interval afterwards. This is one of Apple's listed intervals.

Connection parameters (NimBLE units: interval 1.25 ms, timeout 10 ms):

| State | Interval | Latency | Timeout | When |
|-------|----------|---------|---------|------|
| Active | 18.75 to 37.5 ms | 0 | 60 s | A request is queued or the link saw traffic in the last 5 s. |
| Idle | 187.5 to 225 ms | 4 | 60 s | The queue is empty and the link has been quiet 5 s. |

The ESP32 applies active parameters on connect, then idles when quiet.
iOS picks the final values.

Battery policy (compile-time knobs in `power_manager.h`, `camera.h`, and
`ble_protocol.h`):

- CPU: 80 MHz (`PowerManager::kCpuMhz`). BLE, CBL2, and the camera XCLK
  (LEDC-driven) do not depend on the CPU clock.
- Light sleep: implemented but **disabled** (`kLightSleepEnabled = false`).
  With it on, the board reset ~6 s after boot, before the first heartbeat:
  an ESP32-S3 light-sleep entry/exit hang that the RTC WDT resets
  (esp-idf#19355, IDFGH-18606), possibly compounded by the native USB CDC
  interaction (arduino-esp32#6581). The reset-reason boot line should say
  4/5 (WDT). Flip the flag to retry on a newer core.
- Camera: deinit 60 s after the last capture (`kCameraSleepMs`). PWDN is
  unwired on the XIAO Sense, so sleep is a full deinit. The next capture
  re-inits (about 0.5 s) and re-applies the configured preset.
- Advertising: stops 5 min after an unlink (`kAdvStopMs`). The calculator
  CONNECT command restarts it via ensureAdvertising().

Seeed specifies roughly 5 mA in light sleep for the Sense board, because
the camera LDOs stay powered. Awake current at 240 MHz is roughly
30-40 mA. The board has no battery ADC pin; add a 2x 200k divider from
BAT+ to A0 for voltage telemetry.

## Security notes

- The API key travels inside the request envelope as the Authorization
  header value. BLE v1 has no encryption. The key is visible to any
  central in range. Acceptable for a home and office link. Revisit if the
  device leaves the house.
- No bonding, no pairing, no passkey in v1. The phone allowlist is the
  only guard; do not put secrets in requests unless the link is trusted.
- The phone allowlists the relayed HTTP hosts. It starts empty: add
  `openrouter.ai` (and `httpbin.org` for the guide's C tests) in the app.

## Status readings

Read the INFO characteristic for the handshake and diagnostics:

```json
{"proto":1,"fw":"1.4.0","maxMsg":4096,"maxReq":32768,"st":2,"sub":1,"mtu":185,"q":0,"heap":300000}
```

- `proto`: protocol version. The phone warns if it is not 1.
- `fw`: firmware version, logged whole by the phone.
- `maxMsg`: the ESP32-side reassembly cap (RESP direction, 4096).
- `maxReq`: the request cap (REQ direction, 32768). The phone assembles
  requests up to this size; the live ceiling is min(this, 256 x (MTU-6)).
- `st`: 0 = disconnected, 1 = connected without notify, 2 = connected
  with notify on.
- `sub`: 1 when the phone enabled REQ notifications.
- `mtu`: the negotiated ATT MTU.
- `q`: pending requests in the queue.
- `heap`: free heap in bytes.

## iOS app checklist

1. Scan; the picker matches on the service UUID (name `TI84-AI`).
2. Connect. The address is public and stable. Allow one connection.
3. Let iOS negotiate the MTU (the ESP32 prefers 517).
4. Discover the service. Enable notifications on REQ.
5. Read INFO to confirm `proto` = 1 and `st` = 2.
6. React to every REQ notification. Reassemble frames per the rules
   above (key partials by msgId, 5 s staleness, gap/dup/overflow).
7. For a complete request, parse the JSON, check the host allowlist,
   then run the HTTP POST within `timeoutMs`.
8. Write response frames to RESP. Keep the message at or below 4096
   bytes. Match by id; `too_large` echoes the msgId with `id: ""`.
9. Include `t` (Unix ms, fresh on every send) in every response.
10. Answer `deferred` while a long HTTP call runs in the background;
    the ESP32 resends the same id every 30 s and ignores duplicates.
11. No bonding or pairing needed.

## Calculator-side behavior

- Command 1 (connect): the ESP32 advertises and waits up to 20 s. It
  queues "CONNECTED" or "BLE FAILED".
- Command 2 (disconnect): the ESP32 drops the link and stops advertising.
- The heartbeat line prints `ble=0/1/2` (disconnected, connected,
  subscribed) every 10 s.
- The RTC syncs from the `t` field of any relay response; there is no
  connect-edge time request.
- Snap-solve captures within the vision budget (see above) and queues a
  request even when the link is down. The retry and timeout logic covers
  the gap.
- After the snap-solve answer, the ESP32 also streams the full-resolution
  photo copy to the app as PHOTO messages (see above); the phone saves
  it to the photo library.

Serial log markers: `[ble] connected`, `[ble] mtu=`, `[relay] sending`,
`[relay] done`, `[relay] deferred`, `[relay] resend`, `[relay] retry`,
`[time] RTC set`, `Camera sensor:`, `Vision step`.

## Measured numbers

Firmware build stats (xiao_esp32s3, huge_app partition):

| Metric | Value |
|--------|-------|
| RAM | 25.4% (83224 B of 327680 B) |
| Flash | 32.6% (1025921 B of 3145728 B) |
| Free heap at idle | ~300 KB |

The RAM increase over the pre-conformance build is the reassembler's
two 4096-byte partial buffers (8 KB BSS). The raised request cap costs
no static RAM: the ESP32 reassembles only responses (fixed buffers),
while requests stream from heap vectors through the queue.

Power and latency, fill in after the test run:

| Metric | Value |
|--------|-------|
| Idle current (connected, idle params) | - |
| Active current (request in flight) | - |
| Advertising current (slow interval) | - |
| Text request round trip | - |
| Vision request round trip | - |

## Test procedure

Unit tests (native): `pio test -e native` runs the A-suite - golden
vectors, codec boundaries, every reassembly rule, the id generator, err
strings, the retry/deferred state machine, and clock-from-`t` math.

Board tests (B): flash and connect a test central (nRF Connect or a
Python `bleak` script on the Mac). Verify INFO `proto`/`st`, the MTU,
notify back-pressure at a small MTU, advertising restart at once after
disconnect, and the golden vectors on the wire.

End-to-end tests (C, real app):

1. Flash: `pio run -e xiao_esp32s3 -t upload`.
2. Capture serial with the termios script on the board's
   `/dev/cu.usbmodem*` at 115200 baud.
3. On the phone: scan, connect to `TI84-AI`, enable REQ notifications.
   Confirm INFO shows `proto` = 1, `st` = 2, and a negotiated MTU.
4. Add `httpbin.org` (and `openrouter.ai`) to the phone allowlist.
5. On the calculator: run `Send({1})` to link. Expect "CONNECTED".
6. Send a text prompt. Expect an answer and a `[time] RTC set` line.
7. Run snap-solve. Watch the `Vision step` lines for the downscale
   ladder and check the heap in INFO afterwards.
8. Disconnect the phone mid-test, then reconnect. Confirm the fast
   advertising window and a clean reconnect.
