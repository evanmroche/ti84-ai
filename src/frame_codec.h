#pragma once

// Wire codec for the BLE relay frames shared with the iOS app.
// Pure C++17, no Arduino headers, so native unit tests can compile it.
//
// Frame layout (little-endian), each frame sent inside one ATT payload
// of at most MTU - 3 bytes:
//
//   byte 0..1  msgId      uint16, identifies one request/response exchange
//   byte 2     fragIndex  uint8,  0-based fragment counter within the message
//   byte 3     flags      bit0 = LAST fragment of this message
//   byte 4..   payload    chunk bytes; header + chunk <= MTU - 3
//
// Retries reuse the same msgId. The response side reassembles at most
// kMaxResponseBytes (4096) bytes per message.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace frame {

constexpr size_t kHeaderLen = 4;
constexpr uint8_t kFlagLast = 0x01;
constexpr size_t kMaxResponseBytes = 4096;

// Largest payload chunk that fits in one ATT payload alongside the header.
// inline (not constexpr): the xiao env compiles src/ with the framework's
// -std=gnu++11, which rejects multi-statement constexpr bodies.
inline size_t maxChunkForMtu(size_t mtu) {
    if (mtu <= kHeaderLen + 3) return 0;
    return mtu - 3 - kHeaderLen;
}

inline size_t encodeHeader(uint8_t *out, size_t outCap, uint16_t msgId, uint8_t fragIndex, bool last) {
    if (outCap < kHeaderLen) return 0;
    out[0] = uint8_t(msgId & 0xFF);
    out[1] = uint8_t(msgId >> 8);
    out[2] = fragIndex;
    out[3] = last ? kFlagLast : 0;
    return kHeaderLen;
}

inline bool decodeHeader(const uint8_t *data, size_t len, uint16_t &msgId, uint8_t &fragIndex, bool &last) {
    if (len < kHeaderLen) return false;
    msgId = uint16_t(data[0]) | (uint16_t(data[1]) << 8);
    fragIndex = data[2];
    last = (data[3] & kFlagLast) != 0;
    return true;
}

// Encode one frame. Returns bytes written, or 0 when the chunk does not fit.
inline size_t encodeFrame(uint8_t *out, size_t outCap, uint16_t msgId, uint8_t fragIndex, bool last,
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
inline size_t encodeFrames(uint8_t *out, size_t outCap, uint16_t msgId, const uint8_t *payload,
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
    kIgnored,   // stale or out-of-order fragment; buffer unchanged
    kOverflow,  // message exceeds kMaxResponseBytes; buffer unchanged
};

class Reassembler {
public:
    FeedResult feed(uint16_t msgId, uint8_t fragIndex, bool last, const uint8_t *payload, size_t payloadLen) {
        if (fragIndex == 0) {
            msgId_ = msgId;
            size_ = 0;
            nextIndex_ = 1;
            overflowed_ = false;
            complete_ = false;
        } else {
            if (overflowed_) return FeedResult::kOverflow;
            if (msgId_ != msgId || uint16_t(fragIndex) != nextIndex_) return FeedResult::kIgnored;
            nextIndex_++;
        }

        if (size_ + payloadLen > kMaxResponseBytes) {
            overflowed_ = true;
            return FeedResult::kOverflow;
        }

        if (payloadLen > 0 && payload != nullptr) {
            memcpy(buf_ + size_, payload, payloadLen);
        }
        size_ += payloadLen;

        if (last) {
            complete_ = true;
            return FeedResult::kComplete;
        }
        return FeedResult::kPartial;
    }

    const uint8_t *data() const { return buf_; }
    size_t size() const { return size_; }
    uint16_t msgId() const { return msgId_; }
    bool complete() const { return complete_; }

    void reset() {
        msgId_ = 0;
        size_ = 0;
        nextIndex_ = 0;
        overflowed_ = false;
        complete_ = false;
    }

private:
    uint8_t buf_[kMaxResponseBytes];
    uint16_t msgId_ = 0;
    uint16_t nextIndex_ = 0;
    size_t size_ = 0;
    bool overflowed_ = false;
    bool complete_ = false;
};

}  // namespace frame