# BLE Relay Protocol

This document is the contract between the ESP32 firmware and the iOS app.
The ESP32 is a NimBLE GATT server. The iPhone is the central. The ESP32
notifies requests. The phone writes responses. Both sides react to BLE
events only. No polling. No bonding. No encryption in v1.

Firmware modules: `ble_protocol.h` (constants), `frame_codec.h` (wire
format), `ble_transport.h` (GATT server), `relay_client.h` (retry and
timing), `power_manager.h` (power policy), `time_sync.h` (RTC sync).

## GATT layout

All UUIDs must match the iOS app exactly.

| Item | UUID | Properties | Direction |
|------|------|------------|-----------|
| Service | `CF6CFB03-E882-4440-B6EA-A5A58B3D6363` | - | - |
| REQ | `E05F9EA2-DA51-4E06-91DF-BD829E3CD62B` | NOTIFY | ESP32 -> phone |
| RESP | `6B4821BA-0660-4685-8754-58209AA8B0D5` | WRITE | phone -> ESP32 |
| INFO | `7D0F0CCA-EF5C-4C18-B88E-14DA94063ABB` | READ | phone reads |

- Advertised name: `TI84-AI`. The name and the 128-bit service UUID fit
  in one 31-byte advertising packet.
- Address type: public. The ESP32-S3 base MAC is stable across boots, so
  the app sees a stable peer.
- REQ supports notify only. The NimBLE host adds the CCCD. The ESP32
  notifies the head request only after the phone enables notifications.
- RESP accepts writes with or without response. The ESP32 reassembles
  frames from every write.
- INFO returns a status JSON. See "Status readings" below.

## Frame format

Every frame carries a 4-byte header plus a payload chunk. One frame fits
in one ATT payload of at most MTU - 3 bytes.

| Byte | Field | Notes |
|------|-------|-------|
| 0-1 | msgId | uint16, little-endian. Identifies one exchange. |
| 2 | fragIndex | uint8, 0-based fragment counter. |
| 3 | flags | bit0 = LAST fragment of this message. |
| 4+ | payload | Chunk bytes. Header + chunk <= MTU - 3. |

Rules:

- The chunk size is `MTU - 7` bytes. At MTU 255, each chunk is 248 bytes.
- A message starts at fragIndex 0. A receiver restarts reassembly when it
  sees fragIndex 0, even with a repeated msgId.
- Retries reuse the same msgId and restart at fragment 0.
- The ESP32 reassembles responses at most 4096 bytes per message. A longer
  response ends the request with "response too long".
- Requests have no size cap on the ESP32 side. A vision envelope is about
  30 to 40 KB. The phone must reassemble the full request.
- msgId values run from 1 to 65535 and wrap. 0 is never used.

## Message payloads

Payloads are JSON strings inside the frame payload.

### Request (REQ notify)

An HTTP relay request:

```json
{
  "id": 42,
  "method": "POST",
  "url": "https://openrouter.ai/api/v1/chat/completions",
  "headers": {
    "Content-Type": "application/json",
    "Authorization": "Bearer sk-or-..."
  },
  "body": "<escaped JSON body>"
}
```

A time-sync request:

```json
{"id": 43, "type": "time"}
```

The ESP32 sends a time request when the phone connects and no other
request is in flight. The phone answers it with the current epoch.

### Response (RESP write)

```json
{
  "id": 42,
  "err": 0,
  "status": 200,
  "body": "<escaped response body>",
  "t": 1765400000
}
```

- `id` echoes the request id.
- `status` is the HTTP status the phone received. Use 0 for time
  responses and for errors with no HTTP exchange.
- `body` holds the HTTP body for err 0 and err 4. It holds diagnostics
  for other codes. Keep the whole reassembled message at or below 4096
  bytes, escaping included.
- `t` is epoch seconds. Every response should carry it. Any value above
  1700000000 sets the ESP32 RTC. The phone is the time source. NTP is
  gone in BLE mode.
- Send the response as frames with the same msgId. Set the LAST flag on
  the final frame.

### err codes

| err | Name | Meaning | ESP32 reaction |
|-----|------|---------|----------------|
| 0 | ok | Response is complete. body holds the HTTP body. | Finish the request. |
| 1 | deferred | The phone accepted the request and is still working. | Wait up to 60 s more. No retry used. |
| 2 | bad frame | The phone could not parse the request. | Fail without retry. |
| 3 | timeout | The phone gave up on its own HTTP response. | Fail without retry. |
| 4 | http | The phone got a non-2xx HTTP status. | Fail without retry. body holds the error JSON. |
| 5 | internal | Phone-side error: no network, TLS, and so on. | Fail without retry. |

The ESP32 retries cover only "no response at all". Codes 2 to 5 are
terminal.

## Timing and retry policy

Constants live in `ble_protocol.h`.

| Constant | Value | Meaning |
|----------|-------|---------|
| kRelayTimeoutMs | 60000 | Wait for a response after a request starts sending. |
| kRelayGraceMs | 3000 | One extra wait past the deadline, per attempt. |
| kTimeWaitMs | 15000 | Deadline for a time-sync response. |
| kDeferredWaitMs | 60000 | Wait after a deferred response. |
| kRetries | 3 | Retries per request, same msgId. |
| kRetryBackoffMs | 1000, 5000, 15000 | Backoff before each retry. |
| kQueueLimit | 4 | Pending requests before the queue rejects new ones. |

Flow per attempt:

1. The ESP32 notifies all frames of the head request.
2. It waits 60 s (15 s for time requests) for a response.
3. Past the deadline, it grants one 3 s grace extension.
4. Still nothing: it retries with the same msgId after the backoff.
5. After 3 retries it fails with "relay timeout".

A deferred response resets the deadline to 60 s from now. It does not
consume a retry. The phone can send deferred as many times as it needs.

The queue holds at most 4 requests. Only the head request notifies. The
rest wait. One request runs at a time on the ESP32 side.

## Power policy (Mode A: stay connected)

The link stays up. The ESP32 never drops the phone on its own.

Advertising:

- 20 ms interval for the first 30 s after boot or disconnect. This makes
  reconnection fast.
- 417.5 ms interval afterwards. This is one of Apple's listed intervals.

Connection parameters (NimBLE units: interval 1.25 ms, timeout 10 ms):

| State | Interval | Latency | Timeout | When |
|-------|----------|---------|---------|------|
| Active | 18.75 to 37.5 ms | 0 | 60 s | A request is queued or the link saw traffic in the last 5 s. |
| Idle | 187.5 to 225 ms | 4 | 60 s | The queue is empty and the link has been quiet 5 s. |

The ESP32 applies active parameters on connect, then idles when quiet.
The phone should accept both. iOS picks the final values.

No light sleep yet. Measure first, add later.

## Security notes

- The API key travels inside the request envelope as the Authorization
  header value. BLE v1 has no encryption. The key is visible to any
  central in range. Acceptable for a home and office link. Revisit if the
  device leaves the house.
- No bonding, no pairing, no passkey in v1.
- The phone allowlists one host for relayed HTTP: `openrouter.ai`.

## Status readings

Read the INFO characteristic for diagnostics:

```json
{"st": 2, "sub": 1, "mtu": 255, "q": 0, "heap": 307200}
```

- `st`: 0 = disconnected, 1 = connected without notify, 2 = connected
  with notify on.
- `sub`: 1 when the phone enabled REQ notifications.
- `mtu`: the negotiated ATT MTU.
- `q`: pending requests in the queue.
- `heap`: free heap in bytes.

## iOS app checklist

1. Scan for the name `TI84-AI`, or filter by the service UUID.
2. Connect. The address is public and stable.
3. Let iOS negotiate the MTU. Request 255 if the API allows it.
4. Discover the service. Enable notifications on REQ.
5. Read INFO to confirm `st` = 2.
6. React to every REQ notification. Reassemble frames per msgId. Reset on
   fragIndex 0.
7. For a complete request, parse the JSON. Then either answer a time
   request or run the HTTP POST.
8. Write response frames to RESP with the same msgId. Mark the LAST
   fragment. Keep the message at or below 4096 bytes.
9. Include `t` (epoch seconds) in every response.
10. Send a deferred response (err 1) while a long HTTP call runs, if the
    phone wants to keep the ESP32 waiting without a timeout.
11. No bonding or pairing needed.

## Calculator-side behavior

- Command 1 (connect): the ESP32 advertises and waits up to 20 s. It
  queues "CONNECTED" or "BLE FAILED".
- Command 2 (disconnect): the ESP32 drops the link and stops advertising.
- The heartbeat line prints `ble=0/1/2` (disconnected, connected,
  subscribed) every 10 s.
- On the connect edge, the ESP32 sends a time request when idle.
- Snap-solve and text prompts queue a request even when the link is down.
  The retry and timeout logic covers the gap.

Serial log markers: `[ble] connected`, `[ble] mtu=`, `[relay] sending`,
`[relay] done`, `[relay] retry`, `[time] RTC set`.

## Measured numbers

Firmware build stats (xiao_esp32s3, huge_app partition):

| Metric | Value |
|--------|-------|
| RAM | 24.1% (79032 B of 327680 B) |
| Flash | 32.5% (1022101 B of 3145728 B) |
| Free heap at idle | ~300 KB |

Power and latency, fill in after the test run:

| Metric | Value |
|--------|-------|
| Idle current (connected, idle params) | - |
| Active current (request in flight) | - |
| Advertising current (slow interval) | - |
| Text request round trip | - |
| Vision request round trip | - |

## Test procedure

1. Flash: `pio run -e xiao_esp32s3 -t upload`.
2. Capture serial with the termios script on `/dev/cu.usbmodem1101` at
   115200 baud.
3. On the phone: scan, connect to `TI84-AI`, enable REQ notifications.
   Confirm INFO shows `st` = 2 and a negotiated MTU.
4. Send a manual time response. Check the serial log for
   `[time] RTC set`.
5. On the calculator: run `Send({1})` to link. Expect "CONNECTED".
6. Send a text prompt. Expect an answer within the relay timeout.
7. Run snap-solve. Expect the vision answer. Watch the heap in INFO.
8. Disconnect the phone mid-test, then reconnect. Confirm the fast
   advertising window and a clean reconnect.