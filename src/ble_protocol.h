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
// Frame layout is defined in frame_codec.h: a 3-byte header (msgId u8,
// fragIndex u8, flags u8 bit0 = LAST) + a payload chunk, header + chunk <=
// MTU - 3. Reassembled messages cap at 4096 bytes in BOTH directions.
//
// Message payloads are JSON strings.
//
//   Request (REQ notify):
//     {"v":1,"id":"<hex>","method":"POST","url":"https://...",
//      "headers":{...},"body":"<escaped>","b64":false,"timeoutMs":7000}
//     id is the idempotency key (16 hex chars). The phone allowlists hosts;
//     a host not on the list answers err "not_allowed".
//
//   Response (RESP write):
//     {"v":1,"id":"...","status":200,"headers":{...},"body":"...",
//      "b64":false,"err":null,"t":1765200000000}
//     err is ALWAYS present and is a string or null. The phone picks the body
//     encoding, so always check b64 before treating body as text. t is Unix
//     time in MILLISECONDS, fresh on every send (including cached replays).
//
//   err values (see ErrCode):
//     null        - done; the phone caches the response by id
//     deferred    - the phone is working in the background; it caches this too
//     too_large   - request over 4096 B; do not retry
//     timeout     - the phone gave up on its HTTP call; retryable, not cached
//     network     - phone-side network failure; retryable, not cached
//     not_allowed - host not on the allowlist; no retry until it changes
//     bad_request - the ESP32 sent something the phone could not parse
//
//   HTTP errors are NOT relay errors: a 404 arrives as err null, status 404.

#include <stdint.h>
#include <string.h>

namespace ble {

// Advertised device name. The picker matches on the service UUID, so the name
// is cosmetic; it fits in the advertising packet alongside the 128-bit UUID.
static const char kDeviceName[] = "TI84-AI";

// GATT UUIDs (match the iOS app).
static const char kServiceUuid[] = "CF6CFB03-E882-4440-B6EA-A5A58B3D6363";
static const char kReqUuid[]     = "E05F9EA2-DA51-4E06-91DF-BD829E3CD62B";
static const char kRespUuid[]    = "6B4821BA-0660-4685-8754-58209AA8B0D5";
static const char kInfoUuid[]    = "7D0F0CCA-EF5C-4C18-B88E-14DA94063ABB";

// INFO handshake values the phone reads.
constexpr int kProtoVersion = 1;
static const char kFwVersion[] = "1.4.2";

// err values. errName() is the wire string; errParse() maps it back.
enum class ErrCode : uint8_t {
    kNone = 0,        // "null"  - done, cached by id
    kDeferred,        // "deferred" - background, cached
    kTooLarge,        // "too_large" - no retry
    kTimeout,         // "timeout" - retryable, not cached
    kNetwork,         // "network" - retryable, not cached
    kNotAllowed,      // "not_allowed" - no retry until the allowlist changes
    kBadRequest,      // "bad_request" - firmware bug, no retry
};

inline const char *errName(ErrCode e) {
    switch (e) {
        case ErrCode::kNone:       return "null";
        case ErrCode::kDeferred:   return "deferred";
        case ErrCode::kTooLarge:   return "too_large";
        case ErrCode::kTimeout:    return "timeout";
        case ErrCode::kNetwork:    return "network";
        case ErrCode::kNotAllowed: return "not_allowed";
        case ErrCode::kBadRequest: return "bad_request";
    }
    return "null";
}

// Map a wire err string back to ErrCode. A null pointer (JSON null) or an
// empty/unrecognised string maps to kNone. Returns true when recognised.
inline bool errParse(const char *s, ErrCode &out) {
    if (s == nullptr || s[0] == '\0') { out = ErrCode::kNone; return false; }
    if (strcmp(s, "deferred") == 0)   { out = ErrCode::kDeferred; return true; }
    if (strcmp(s, "too_large") == 0)  { out = ErrCode::kTooLarge; return true; }
    if (strcmp(s, "timeout") == 0)    { out = ErrCode::kTimeout; return true; }
    if (strcmp(s, "network") == 0)    { out = ErrCode::kNetwork; return true; }
    if (strcmp(s, "not_allowed") == 0){ out = ErrCode::kNotAllowed; return true; }
    if (strcmp(s, "bad_request") == 0){ out = ErrCode::kBadRequest; return true; }
    out = ErrCode::kNone;
    return false;
}

// True when a terminal err is worth retrying (the phone did not cache it).
inline bool errRetryable(ErrCode e) {
    return e == ErrCode::kTimeout || e == ErrCode::kNetwork;
}

// Timing and queue policy.
constexpr unsigned long kTimeoutMs        = 7000;    // request "timeoutMs": phone HTTP budget, one round trip
constexpr unsigned long kResponseTimeoutMs = kTimeoutMs + 3000;  // ESP32 per-attempt deadline
constexpr unsigned long kDeferredResendMs = 30000;   // resend the same id while deferred
constexpr unsigned long kDeferredMaxMs    = 120000;  // give up after this long deferred
constexpr uint8_t       kRetries          = 3;       // retries per request, same id
constexpr unsigned long kRetryBackoffMs[] = {1000, 5000, 15000};
constexpr uint8_t       kQueueLimit       = 4;       // pending REQ frames before subscribe

// Preferred local MTU so iOS can pick its largest value (typical 185/247).
// Must still work at the default 23.
constexpr uint16_t kPreferredMtu = 517;

// Advertising policy: 20 ms for 30 s, then one of Apple's listed intervals.
constexpr unsigned long kAdvFastWindowMs   = 30000;
constexpr uint16_t      kAdvIntervalFast   = 32;     // 32 * 0.625 ms = 20 ms
constexpr uint16_t      kAdvIntervalSlow   = 668;    // 668 * 0.625 ms = 417.5 ms

// Unlinked advertising timeout: stop advertising after this long with no
// central connected, to save battery. The calculator CONNECT command
// restarts advertising via ensureAdvertising().
constexpr unsigned long kAdvStopMs = 300000;  // 5 min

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

// RTC sanity threshold: reject epoch values below this (11 Nov 2023), in ms.
constexpr int64_t kTimeMinEpochMs = 1700000000000LL;

} // namespace ble
