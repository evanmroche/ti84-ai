#pragma once

// Pure chunk math for the PHOTO message path. The full-resolution snap-solve
// JPEG cannot fit one 4096-byte frame message, so the ESP32 streams it as
// base64 chunks, each wrapped in its own PHOTO envelope. Kept free of
// Arduino types so the native test suite can cover it.

#include <stddef.h>

namespace photochunk {

// Largest base64 payload per chunk. The envelope wrapper (v, id, method,
// flags, chunk counters) stays under ~200 bytes, so each message lands
// below the frame::kMaxRequestBytes cap (PHOTO streams ride the request
// direction). 3900 keeps the chunk count low at MTU 517 (8 fragments).
constexpr size_t kChunkBytes = 3900;

// Number of chunks for a base64 string of `total` characters. An empty
// string still yields one chunk; the sender never starts on empty input.
inline size_t chunkCount(size_t total) {
    if (total == 0) return 1;
    return (total + kChunkBytes - 1) / kChunkBytes;
}

// Length of chunk `index` (0-based) of a string with `total` characters.
// Returns 0 past the end.
inline size_t chunkLen(size_t index, size_t total) {
    const size_t off = index * kChunkBytes;
    if (off >= total) return 0;
    const size_t avail = total - off;
    return avail < kChunkBytes ? avail : kChunkBytes;
}

}  // namespace photochunk