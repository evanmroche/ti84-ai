#include <unity.h>

#include <string>
#include <vector>

#include "frame_codec.h"

using namespace frame;

static std::vector<uint8_t> makePayload(size_t len) {
    std::vector<uint8_t> v(len);
    for (size_t i = 0; i < len; i++) v[i] = uint8_t(i * 31 + 7);
    return v;
}

void test_header_roundtrip() {
    uint8_t buf[8];
    TEST_ASSERT_EQUAL(4, encodeHeader(buf, sizeof(buf), 0xBEEF, 3, true));
    TEST_ASSERT_EQUAL_HEX8(0xEF, buf[0]);
    TEST_ASSERT_EQUAL_HEX8(0xBE, buf[1]);
    TEST_ASSERT_EQUAL_HEX8(3, buf[2]);
    TEST_ASSERT_EQUAL_HEX8(kFlagLast, buf[3]);

    uint16_t msgId = 0;
    uint8_t frag = 0;
    bool last = false;
    TEST_ASSERT_TRUE(decodeHeader(buf, 4, msgId, frag, last));
    TEST_ASSERT_EQUAL(0xBEEF, msgId);
    TEST_ASSERT_EQUAL(3, frag);
    TEST_ASSERT_TRUE(last);

    // Truncated header must fail.
    TEST_ASSERT_FALSE(decodeHeader(buf, 3, msgId, frag, last));
}

void test_encode_frame_rejects_oversized() {
    uint8_t buf[14];
    auto payload = makePayload(14);
    // Full payload needs 18 bytes; the buffer holds 14, so the frame is rejected.
    TEST_ASSERT_EQUAL(0, encodeFrame(buf, sizeof(buf), 1, 0, true, payload.data(), payload.size()));
    // A 10-byte chunk needs exactly 14 bytes and fits.
    TEST_ASSERT_EQUAL(14, encodeFrame(buf, sizeof(buf), 1, 0, true, payload.data(), payload.size() - 4));
}

void test_frame_count() {
    TEST_ASSERT_EQUAL(0, frameCount(100, 0));
    TEST_ASSERT_EQUAL(1, frameCount(0, 240));
    TEST_ASSERT_EQUAL(1, frameCount(240, 240));
    TEST_ASSERT_EQUAL(2, frameCount(241, 240));
    TEST_ASSERT_EQUAL(18, frameCount(kMaxResponseBytes, 240));
}

void test_encode_frames_layout() {
    const auto payload = makePayload(1000);
    const size_t chunk = 240;
    const size_t count = frameCount(payload.size(), chunk);  // 5 frames
    std::vector<uint8_t> out(count * (kHeaderLen + chunk));
    const size_t written = encodeFrames(out.data(), out.size(), 42, payload.data(), payload.size(), chunk);
    TEST_ASSERT_EQUAL(count * kHeaderLen + payload.size(), written);

    // Walk the frames: order, LAST only on the last, payloads concatenate.
    std::vector<uint8_t> reassembled;
    size_t pos = 0;
    for (size_t i = 0; i < count; i++) {
        uint16_t msgId = 0;
        uint8_t frag = 0;
        bool last = false;
        TEST_ASSERT_TRUE(decodeHeader(out.data() + pos, written - pos, msgId, frag, last));
        TEST_ASSERT_EQUAL(42, msgId);
        TEST_ASSERT_EQUAL(i, frag);
        TEST_ASSERT_EQUAL(i == count - 1, last);
        const size_t chunkLen = (i == count - 1) ? (payload.size() - i * chunk) : chunk;
        reassembled.insert(reassembled.end(), out.data() + pos + kHeaderLen,
                           out.data() + pos + kHeaderLen + chunkLen);
        pos += kHeaderLen + chunkLen;
    }
    TEST_ASSERT_EQUAL(payload.size(), reassembled.size());
    TEST_ASSERT_EQUAL_MEMORY(payload.data(), reassembled.data(), payload.size());
    TEST_ASSERT_EQUAL(written, pos);
}

void test_empty_payload_single_frame() {
    uint8_t out[16];
    const size_t written = encodeFrames(out, sizeof(out), 7, nullptr, 0, 240);
    TEST_ASSERT_EQUAL(kHeaderLen, written);
    uint16_t msgId = 0;
    uint8_t frag = 0;
    bool last = false;
    TEST_ASSERT_TRUE(decodeHeader(out, written, msgId, frag, last));
    TEST_ASSERT_EQUAL(7, msgId);
    TEST_ASSERT_EQUAL(0, frag);
    TEST_ASSERT_TRUE(last);
}

void test_reassembler_complete() {
    const auto payload = makePayload(600);
    std::vector<uint8_t> wire(frameCount(payload.size(), 200) * (kHeaderLen + 200));
    const size_t written = encodeFrames(wire.data(), wire.size(), 99, payload.data(), payload.size(), 200);

    Reassembler r;
    FeedResult result = FeedResult::kPartial;
    size_t pos = 0;
    while (pos < written) {
        uint16_t msgId = 0;
        uint8_t frag = 0;
        bool last = false;
        TEST_ASSERT_TRUE(decodeHeader(wire.data() + pos, written - pos, msgId, frag, last));
        const size_t chunkLen = (last || pos + kHeaderLen + 200 > written)
                                    ? written - pos - kHeaderLen : 200;
        result = r.feed(msgId, frag, last, wire.data() + pos + kHeaderLen, chunkLen);
        TEST_ASSERT_EQUAL(last ? FeedResult::kComplete : FeedResult::kPartial, result);
        pos += kHeaderLen + chunkLen;
    }
    TEST_ASSERT_TRUE(r.complete());
    TEST_ASSERT_EQUAL(99, r.msgId());
    TEST_ASSERT_EQUAL(payload.size(), r.size());
    TEST_ASSERT_EQUAL_MEMORY(payload.data(), r.data(), payload.size());
}

void test_reassembler_ignores_gap() {
    const auto payload = makePayload(50);
    std::vector<uint8_t> wire(frameCount(payload.size(), 25) * (kHeaderLen + 25));
    encodeFrames(wire.data(), wire.size(), 5, payload.data(), payload.size(), 25);

    Reassembler r;
    // Feed fragment 0, then skip fragment 1 and feed fragment 2.
    TEST_ASSERT_EQUAL(FeedResult::kPartial, r.feed(5, 0, false, wire.data() + kHeaderLen, 25));
    TEST_ASSERT_EQUAL(FeedResult::kIgnored, r.feed(5, 2, false, wire.data() + 2 * (kHeaderLen + 25) + kHeaderLen, 25));
    TEST_ASSERT_FALSE(r.complete());
    TEST_ASSERT_EQUAL(25, r.size());
}

void test_reassembler_new_message_resets() {
    Reassembler r;
    auto a = makePayload(30);
    auto b = makePayload(10);
    TEST_ASSERT_EQUAL(FeedResult::kPartial, r.feed(1, 0, false, a.data(), 30));
    TEST_ASSERT_EQUAL(30, r.size());
    TEST_ASSERT_EQUAL(FeedResult::kPartial, r.feed(2, 0, false, b.data(), 10));
    TEST_ASSERT_EQUAL(10, r.size());
    TEST_ASSERT_EQUAL(2, r.msgId());
}

void test_reassembler_overflow() {
    Reassembler r;
    std::vector<uint8_t> big(kMaxResponseBytes + 100, 0xAB);
    TEST_ASSERT_EQUAL(FeedResult::kPartial, r.feed(3, 0, false, big.data(), 4000));
    TEST_ASSERT_EQUAL(FeedResult::kOverflow, r.feed(3, 1, true, big.data() + 4000, 200));
    TEST_ASSERT_FALSE(r.complete());
    // A fresh message clears the overflow state. One fragment with LAST is complete.
    TEST_ASSERT_EQUAL(FeedResult::kComplete, r.feed(4, 0, true, big.data(), 100));
    TEST_ASSERT_TRUE(r.complete());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_header_roundtrip);
    RUN_TEST(test_encode_frame_rejects_oversized);
    RUN_TEST(test_frame_count);
    RUN_TEST(test_encode_frames_layout);
    RUN_TEST(test_empty_payload_single_frame);
    RUN_TEST(test_reassembler_complete);
    RUN_TEST(test_reassembler_ignores_gap);
    RUN_TEST(test_reassembler_new_message_resets);
    RUN_TEST(test_reassembler_overflow);
    return UNITY_END();
}