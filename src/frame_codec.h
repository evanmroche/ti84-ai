#pragma once

// Wire codec for the BLE relay frames shared with the iOS app.
// Pure C++17, no Arduino headers, so native unit tests can compile it.
//
// Frame layout, each frame sent inside one ATT payload of at most MTU - 3
// bytes. The header is 3 bytes, so the payload chunk is MTU - 6 bytes:
//
//   byte 0     msgId      uint8, identifies one request/response exchange
//   byte 1     fragIndex  uint8,  0-based fragment counter within the message
//   byte 2     flags      bit0 = LAST fragment of this message
//   byte 3..   payload    chunk bytes; header + chunk <= MTU - 3
//
// msgId is a uint8 that wraps 255 -> 0 and is echoed by the phone. Caps are
// asymmetric: responses (phone -> ESP32) reassemble into fixed 4 KB buffers,
// while requests (ESP32 -> phone) may reach kMaxRequestBytes (32 KB) so
// full-size snap-solve photos fit. The phone's reassembler is Data-based and
// the request queue copies into heap vectors, so the larger request cap
// costs no static RAM. Both directions stay under the 256-fragment ceiling:
// at the default MTU 23 a message caps at 256 x 17 = 4352 bytes, and the
// send-side budget uses maxRequestBytesForMtu().
//
// Retries reuse the same JSON id but get a FRESH msgId (the phone may still
// owe a response tagged with the old msgId, e.g. a late deferred reply). The
// receiver matches responses by the JSON id, not the msgId.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace frame {

constexpr size_t kHeaderLen = 3;
constexpr uint8_t kFlagLast = 0x01;
constexpr size_t kMaxMessageBytes = 4096;   // response cap; sizes the reassembly buffers
constexpr size_t kMaxRequestBytes = 32768;  // request cap (ESP32 -> phone)
constexpr size_t kMaxFragments = 256;       // fragIndex is uint8; wraps at 256
constexpr unsigned long kPartialTimeoutMs = 5000;  // stale-partial discard age
constexpr size_t kMaxPartials = 2;         // partials keyed by msgId

// Largest payload chunk that fits in one ATT payload alongside the header.
// The header is kHeaderLen bytes and ATT overhead is 3, so chunk = MTU - 6.
// inline (not constexpr): the xiao env compiles src/ with the framework's
// -std=gnu++11, which rejects multi-statement constexpr bodies.
inline size_t maxChunkForMtu(size_t mtu) {
    if (mtu <= kHeaderLen + 3) return 0;
    return mtu - 3 - kHeaderLen;
}

// Largest request that fits one message at this MTU: the kMaxRequestBytes
// cap or the 256-fragment ceiling, whichever is smaller. At MTU 23 that is
// 256 x 17 = 4352 bytes, so a forced low-MTU link degrades gracefully to
// small images instead of failing to frame.
inline size_t maxRequestBytesForMtu(size_t mtu) {
    const size_t byFragments = kMaxFragments * maxChunkForMtu(mtu);
    return byFragments < kMaxRequestBytes ? byFragments : kMaxRequestBytes;
}

inline size_t encodeHeader(uint8_t *out, size_t outCap, uint8_t msgId, uint8_t fragIndex, bool last) {
    if (outCap < kHeaderLen) return 0;
    out[0] = msgId;
    out[1] = fragIndex;
    out[2] = last ? kFlagLast : 0;
    return kHeaderLen;
}

inline bool decodeHeader(const uint8_t *data, size_t len, uint8_t &msgId, uint8_t &fragIndex, bool &last) {
    if (len < kHeaderLen) return false;
    msgId = data[0];
    fragIndex = data[1];
    last = (data[2] & kFlagLast) != 0;
    return true;
}

// Encode one frame. Returns bytes written, or 0 when the chunk does not fit.
inline size_t encodeFrame(uint8_t *out, size_t outCap, uint8_t msgId, uint8_t fragIndex, bool last,
                          const uint8_t *payload, size_t payloadLen) {
    if (outCap < kHeaderLen + payloadLen) return 0;
    encodeHeader(out, outCap, msgId, fragIndex, last);
    if (payloadLen > 0 && payload != nullptr) {
        memcpy(out + kHeaderLen, payload, payloadLen);
    }
    return kHeaderLen + payloadLen;
}

// Number of frames needed to send payloadLen bytes in chunks of at most chunk.
inline size_t frameCount(size_t payloadLen, size_t chunk) {
    if (chunk == 0) return 0;
    return payloadLen == 0 ? 1 : (payloadLen + chunk - 1) / chunk;
}

// Encode a whole message as back-to-back frames. Returns bytes written, or 0
// when outCap is too small. Empty payloads still produce one LAST frame.
inline size_t encodeFrames(uint8_t *out, size_t outCap, uint8_t msgId, const uint8_t *payload,
                           size_t payloadLen, size_t chunk) {
    const size_t count = frameCount(payloadLen, chunk);
    if (count == 0) return 0;
    size_t written = 0;
    for (size_t i = 0; i < count; i++) {
        const size_t offset = i * chunk;
        size_t chunkLen = payloadLen - offset;
        if (chunkLen > chunk) chunkLen = chunk;
        const bool last = (i + 1 == count);
        const size_t need = kHeaderLen + chunkLen;
        if (written + need > outCap) return 0;
        written += encodeFrame(out + written, outCap - written, msgId, uint8_t(i), last,
                               payload != nullptr ? payload + offset : nullptr, chunkLen);
    }
    return written;
}

enum class FeedResult : uint8_t {
    kPartial,   // fragment stored; more fragments expected
    kComplete,  // final fragment stored; data()/size() hold the message
    kIgnored,   // stale, duplicate, gap, or no-partial fragment; buffer unchanged
    kOverflow,  // message exceeds kMaxMessageBytes; buffer discarded
};

// One in-progress message. Partials are keyed by msgId so a late fragment for
// an abandoned msgId cannot corrupt the message being reassembled.
struct Partial {
    bool active = false;
    bool complete = false;
    bool overflowed = false;
    uint8_t msgId = 0;
    uint8_t nextIndex = 0;  // fragIndex expected next
    size_t size = 0;        // bytes stored so far
    unsigned long lastMs = 0;  // last fragment arrival (staleness clock)
};

// Reassembles response frames into whole messages. Owned by the NimBLE host
// task (fed only from the RESP write callback). nowMs is supplied by the
// caller (millis() on the board, a test counter natively) so staleness is
// deterministic in unit tests.
class Reassembler {
public:
    FeedResult feed(uint8_t msgId, uint8_t fragIndex, bool last,
                    const uint8_t *payload, size_t payloadLen, unsigned long nowMs) {
        Partial *p = nullptr;

        if (fragIndex == 0) {
            // fragIndex 0 replaces any partial for this msgId (or claims a slot).
            p = find(msgId);
            if (p == nullptr) p = allocate(nowMs);
            if (p == nullptr) return FeedResult::kIgnored;  // no free slot
            lastIdx_ = int(p - parts_);
            p->active = true;
            p->complete = false;
            p->overflowed = false;
            p->msgId = msgId;
            p->nextIndex = 1;
            p->size = 0;
            p->lastMs = nowMs;
        } else {
            p = find(msgId);
            if (p == nullptr || !p->active) return FeedResult::kIgnored;  // no partial
            lastIdx_ = int(p - parts_);
            if (nowMs - p->lastMs > kPartialTimeoutMs) {
                // Stale partial: discard it; this fragment now has no partial.
                p->active = false;
                p->size = 0;
                return FeedResult::kIgnored;
            }
            if (p->overflowed) return FeedResult::kOverflow;             // ignore the rest
            if (fragIndex < p->nextIndex) return FeedResult::kIgnored;   // duplicate (lower)
            if (fragIndex > p->nextIndex) {
                // Gap: discard the partial; later fragments are ignored until a
                // fresh fragment 0 arrives.
                p->active = false;
                p->size = 0;
                return FeedResult::kIgnored;
            }
            // fragIndex == nextIndex: fall through to append.
        }

        if (p->size + payloadLen > kMaxMessageBytes) {
            p->overflowed = true;
            p->size = 0;  // discard what we have; ignore the rest
            p->lastMs = nowMs;
            return FeedResult::kOverflow;
        }

        if (payloadLen > 0 && payload != nullptr) {
            memcpy(buf(*p) + p->size, payload, payloadLen);
        }
        p->size += payloadLen;
        p->nextIndex = uint8_t(fragIndex + 1);  // wraps only past a 256-frag message
        p->lastMs = nowMs;

        if (last) {
            p->complete = true;
            return FeedResult::kComplete;
        }
        return FeedResult::kPartial;
    }

    // Accessors describe the most recently fed partial (the one a kComplete
    // feed returned, until the next feed or release()).
    const uint8_t *data() const { return buf(lastIdx_); }
    size_t size() const { return lastIdx_ >= 0 ? parts_[lastIdx_].size : 0; }
    uint8_t msgId() const { return lastIdx_ >= 0 ? parts_[lastIdx_].msgId : 0; }
    bool complete() const { return lastIdx_ >= 0 && parts_[lastIdx_].complete; }

    // Free the slot holding msgId's message. Called by the transport after it
    // copies a completed response out, so the slot is reusable.
    void release(uint8_t msgId) {
        Partial *p = find(msgId);
        if (p == nullptr) return;
        const int idx = int(p - parts_);
        p->active = false;
        p->complete = false;
        p->size = 0;
        if (lastIdx_ == idx) lastIdx_ = -1;
    }

    void reset() {
        for (size_t i = 0; i < kMaxPartials; i++) {
            parts_[i] = Partial();
        }
        lastIdx_ = -1;
    }

private:
    Partial *find(uint8_t msgId) {
        for (size_t i = 0; i < kMaxPartials; i++) {
            if (parts_[i].active && parts_[i].msgId == msgId) return &parts_[i];
        }
        return nullptr;
    }

    // Claim a slot for a new fragment-0 message. Prefer an idle slot; else
    // evict the oldest (largest lastMs gap) so a stuck partial cannot wedge us.
    Partial *allocate(unsigned long nowMs) {
        for (size_t i = 0; i < kMaxPartials; i++) {
            if (!parts_[i].active) {
                parts_[i] = Partial();
                parts_[i].active = true;
                parts_[i].lastMs = nowMs;
                return &parts_[i];
            }
        }
        size_t victim = 0;
        for (size_t i = 1; i < kMaxPartials; i++) {
            if (parts_[i].lastMs < parts_[victim].lastMs) victim = i;
        }
        parts_[victim] = Partial();
        parts_[victim].active = true;
        parts_[victim].lastMs = nowMs;
        return &parts_[victim];
    }

    const uint8_t *buf(const Partial &p) const { return bufs_[&p - parts_]; }
    uint8_t *buf(const Partial &p) { return bufs_[&p - parts_]; }
    const uint8_t *buf(int idx) const { return idx >= 0 ? bufs_[idx] : bufs_[0]; }

    Partial parts_[kMaxPartials];
    uint8_t bufs_[kMaxPartials][kMaxMessageBytes];
    int lastIdx_ = -1;  // slot of the most recently fed partial
};

}  // namespace frame
