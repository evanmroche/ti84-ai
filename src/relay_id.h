#pragma once

// Request-id helper for the BLE relay. Pure C++ so native tests can cover it.
//
// The id is a 16-char lowercase hex string carrying 64 random bits. It is the
// idempotency key: the phone caches the last 32 responses by id on disk across
// relaunches, so ids must be unique across ESP32 reboots and stable for the
// life of one logical request (a retry reuses the id; a new request gets a new
// id). Responses are matched by id, not by the frame msgId.

#include <stddef.h>
#include <stdint.h>

namespace relayid {

constexpr size_t kIdLen = 16;  // hex chars (64 bits)

// Write v as 16 lowercase hex chars followed by a NUL into out (>= 17 bytes).
inline void formatId(uint64_t v, char out[17]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 15; i >= 0; i--) {
        out[i] = hex[v & 0xF];
        v >>= 4;
    }
    out[16] = '\0';
}

}  // namespace relayid
