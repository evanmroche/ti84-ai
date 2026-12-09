#pragma once

// BLE relay protocol constants shared with the iOS app.
//
// The ESP32 is a NimBLE GATT server; the iPhone is the central. Only the
// ESP32 notifies, and only the phone writes: the phone reacts to every
// REQ notification, so no polling is needed on either side.
//
// GATT layout (all UUIDs must match the iOS app exactly):
//
//   Service  CF6CFB03-E882-4440-B6EA-A5A58B3D6363
//   REQ      E05F9EA2-DA51-4E06-91DF-BD829E3CD62B  NOTIFY  (ESP32 -> phone)
//   RESP     6B4821BA-0660-4685-8754-58209AA8B0D5  WRITE   (phone -> ESP32)
//   INFO     7D0F0CCA-EF5C-4C18-B88E-14DA94063ABB  READ    (phone reads)
//
// Frame layout is defined in frame_codec.h: 4-byte header
// (msgId u16 LE, fragIndex u8, flags u8 bit0 = LAST) + payload chunk,
// header + chunk <= MTU - 3. Reassembled messages cap at 4096 bytes.
// Retries reuse the same msgId.
//
// Message payloads are JSON strings.
//
//   Request (REQ notify):
//     {"id":<u16>,"method":"POST","url":"https://openrouter.ai/...",
//      "headers":{...},"body":"<escaped json>"}
//     or a time request: {"id":<u16>,"type":"time"}
//
//   Response (RESP write):
//     {"id":<u16>,"err":<enum>,"status":<http>,"body":"<escaped>",
//      "t":<epoch seconds>}
//
//   err semantics:
//     0 ok        - response is complete, body holds the HTTP body
//     1 deferred  - phone accepted the request and is still working;
//                   ESP32 keeps waiting up to kDeferredWaitMs
//     2 bad frame - phone could not parse the request
//     3 timeout   - phone gave up waiting for its own HTTP response
//     4 http      - phone got a non-2xx HTTP status
//     5 internal  - phone-side error (no network, TLS, etc.)
//
//   t: epoch seconds. Any response carrying t > kTimeMinEpoch updates the
//   ESP32 RTC via settimeofday (replaces NTP).

#include <stdint.h>

namespace ble {

// Advertised device name. The iOS app scans for this name; it fits in the
// advertising packet alongside the 128-bit service UUID (30 of 31 bytes).
static const char kDeviceName[] = "TI84-AI";

// GATT UUIDs (match the iOS app).
static const char kServiceUuid[] = "CF6CFB03-E882-4440-B6EA-A5A58B3D6363";
static const char kReqUuid[]     = "E05F9EA2-DA51-4E06-91DF-BD829E3CD62B";
static const char kRespUuid[]    = "6B4821BA-0660-4685-8754-58209AA8B0D5";
static const char kInfoUuid[]    = "7D0F0CCA-EF5C-4C18-B88E-14DA94063ABB";

// err enum (see comment above).
enum RelayErr : uint8_t {
    kRelayOk       = 0,
    kRelayDeferred = 1,
    kRelayBadFrame = 2,
    kRelayTimeout  = 3,
    kRelayHttp     = 4,
    kRelayInternal = 5,
};

// Timing and queue policy.
constexpr unsigned long kRelayTimeoutMs    = 60000;  // wait for a response after the request is fully sent
constexpr unsigned long kRelayGraceMs      = 3000;   // extra wait past the request timeout (once per attempt)
constexpr unsigned long kTimeWaitMs        = 15000;  // wait for a time-sync response
constexpr unsigned long kDeferredWaitMs    = 60000;  // wait after a deferred response
constexpr uint8_t       kRetries           = 3;      // retries per request, same msgId
constexpr unsigned long kRetryBackoffMs[]  = {1000, 5000, 15000};
constexpr uint8_t       kQueueLimit        = 4;      // pending REQ frames before subscribe

// Advertising policy: 20 ms for 30 s, then one of Apple's listed intervals.
constexpr unsigned long kAdvFastWindowMs   = 30000;
constexpr uint16_t      kAdvIntervalFast   = 32;     // 32 * 0.625 ms = 20 ms
constexpr uint16_t      kAdvIntervalSlow   = 668;    // 668 * 0.625 ms = 417.5 ms

// Connection parameters (NimBLE units: interval 1.25 ms, timeout 10 ms).
// Idle: long intervals + slave latency to save power.
// Active: tight intervals while a request/response is in flight.
constexpr uint16_t kConnIdleMin      = 150;  // 187.5 ms
constexpr uint16_t kConnIdleMax      = 180;  // 225 ms
constexpr uint16_t kConnIdleLatency  = 4;
constexpr uint16_t kConnIdleTimeout  = 6000; // 60 s
constexpr uint16_t kConnActiveMin    = 15;   // 18.75 ms
constexpr uint16_t kConnActiveMax    = 30;   // 37.5 ms
constexpr uint16_t kConnActiveLatency = 0;
constexpr uint16_t kConnActiveTimeout = 6000;

// RTC sanity threshold: reject epoch values below this (11 Nov 2023).
constexpr int64_t kTimeMinEpoch = 1700000000;

} // namespace ble