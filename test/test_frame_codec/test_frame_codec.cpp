#include <unity.h>

#include <string.h>
#include <string>
#include <vector>

#include "ble_protocol.h"
#include "frame_codec.h"
#include "relay_id.h"
#include "relay_policy.h"

using namespace frame;
using namespace relaypolicy;

static std::vector<uint8_t> makePayload(size_t len) {
    std::vector<uint8_t> v(len);
    for (size_t i = 0; i < len; i++) v[i] = uint8_t(i * 31 + 7);
    return v;
}

// --- A1-A3: golden vectors from the app guide -------------------------------

void test_golden_hello_world_4byte_fragments() {
    const std::string text = "hello world";
    std::vector<uint8_t> out(64);
    const size_t written = encodeFrames(out.data(), out.size(), 0x2A,
                                        (const uint8_t *)text.data(), text.size(), 4);
    // 3 frames: "hell" / "o wo" / "rld"
    static const uint8_t expect[] = {
        0x2A, 0x00, 0x00, 'h', 'e', 'l', 'l',
        0x2A, 0x01, 0x00, 'o', ' ', 'w', 'o',
        0x2A, 0x02, 0x01, 'r', 'l', 'd',
    };
    TEST_ASSERT_EQUAL(sizeof(expect), written);
    TEST_ASSERT_EQUAL_MEMORY(expect, out.data(), written);
}

void test_golden_empty_message() {
    uint8_t out[8];
    const size_t written = encodeFrames(out, sizeof(out), 0x07, nullptr, 0, 240);
    TEST_ASSERT_EQUAL(3, written);
    TEST_ASSERT_EQUAL_HEX8(0x07, out[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, out[1]);
    TEST_ASSERT_EQUAL_HEX8(0x01, out[2]);
}

void test_golden_exact_boundary_8byte() {
    const auto payload = makePayload(8);  // 07 26 45 64 83 A2 C1 E0
    std::vector<uint8_t> out(32);
    const size_t written = encodeFrames(out.data(), out.size(), 0xFF,
                                        payload.data(), payload.size(), 8);
    // Exactly one fragment: header + 8 payload bytes.
    TEST_ASSERT_EQUAL(11, written);
    TEST_ASSERT_EQUAL_HEX8(0xFF, out[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, out[1]);
    TEST_ASSERT_EQUAL_HEX8(0x01, out[2]);
    TEST_ASSERT_EQUAL_MEMORY(payload.data(), out.data() + 3, 8);
}

// --- A4-A8: codec primitives -------------------------------------------------

void test_header_roundtrip() {
    uint8_t buf[8];
    TEST_ASSERT_EQUAL(3, encodeHeader(buf, sizeof(buf), 0x2A, 200, true));
    TEST_ASSERT_EQUAL_HEX8(0x2A, buf[0]);
    TEST_ASSERT_EQUAL_HEX8(200, buf[1]);
    TEST_ASSERT_EQUAL_HEX8(kFlagLast, buf[2]);

    uint8_t msgId = 0;
    uint8_t frag = 0;
    bool last = false;
    TEST_ASSERT_TRUE(decodeHeader(buf, 3, msgId, frag, last));
    TEST_ASSERT_EQUAL_HEX8(0x2A, msgId);
    TEST_ASSERT_EQUAL(200, frag);
    TEST_ASSERT_TRUE(last);

    // Truncated header must fail.
    TEST_ASSERT_FALSE(decodeHeader(buf, 2, msgId, frag, last));
}

void test_max_chunk_for_mtu() {
    TEST_ASSERT_EQUAL(0, maxChunkForMtu(0));
    TEST_ASSERT_EQUAL(0, maxChunkForMtu(6));   // header + ATT overhead only
    TEST_ASSERT_EQUAL(1, maxChunkForMtu(7));
    TEST_ASSERT_EQUAL(17, maxChunkForMtu(23));  // default MTU
    TEST_ASSERT_EQUAL(179, maxChunkForMtu(185));
    TEST_ASSERT_EQUAL(241, maxChunkForMtu(247));
    TEST_ASSERT_EQUAL(511, maxChunkForMtu(517));
}

void test_frame_count_boundaries() {
    TEST_ASSERT_EQUAL(0, frameCount(100, 0));
    TEST_ASSERT_EQUAL(1, frameCount(0, 240));
    TEST_ASSERT_EQUAL(1, frameCount(240, 240));
    TEST_ASSERT_EQUAL(2, frameCount(241, 240));
    // A full 4096-byte message at the default MTU stays under 256 fragments.
    TEST_ASSERT_EQUAL(241, frameCount(kMaxMessageBytes, 17));
    TEST_ASSERT_EQUAL(23, frameCount(kMaxMessageBytes, 179));
    TEST_ASSERT_EQUAL(9, frameCount(kMaxMessageBytes, 511));
}

void test_encode_frames_rejects_oversized_buffer() {
    const auto payload = makePayload(100);
    // One frame needs 3 header bytes + 100 payload bytes = 103.
    uint8_t small[50];
    TEST_ASSERT_EQUAL(0, encodeFrames(small, sizeof(small), 1, payload.data(),
                                      payload.size(), 200));
    uint8_t exact[103];
    TEST_ASSERT_EQUAL(103, encodeFrames(exact, sizeof(exact), 1, payload.data(),
                                        payload.size(), 200));
}

void test_encode_frames_layout() {
    const auto payload = makePayload(1000);
    const size_t chunk = 240;
    const size_t count = frameCount(payload.size(), chunk);  // 5 frames
    std::vector<uint8_t> out(count * (kHeaderLen + chunk));
    const size_t written = encodeFrames(out.data(), out.size(), 42, payload.data(),
                                        payload.size(), chunk);
    TEST_ASSERT_EQUAL(count * kHeaderLen + payload.size(), written);

    // Walk the frames: order, LAST only on the last, payloads concatenate.
    std::vector<uint8_t> reassembled;
    size_t pos = 0;
    for (size_t i = 0; i < count; i++) {
        uint8_t msgId = 0;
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

// --- A9-A14: reassembly rules -------------------------------------------------

void test_reassembler_complete_and_release() {
    const auto payload = makePayload(600);
    Reassembler r;
    // Feed in 200-byte fragments across three feed calls plus a final one.
    for (size_t off = 0; off < payload.size(); off += 200) {
        const size_t len = payload.size() - off < 200 ? payload.size() - off : 200;
        const bool last = (off + len >= payload.size());
        const FeedResult res = r.feed(99, uint8_t(off / 200), last,
                                      payload.data() + off, len, 1000);
        TEST_ASSERT_TRUE(res == (last ? FeedResult::kComplete : FeedResult::kPartial));
    }
    TEST_ASSERT_TRUE(r.complete());
    TEST_ASSERT_EQUAL(99, r.msgId());
    TEST_ASSERT_EQUAL(payload.size(), r.size());
    TEST_ASSERT_EQUAL_MEMORY(payload.data(), r.data(), payload.size());

    // Release frees the slot; the message reads empty afterwards.
    r.release(99);
    TEST_ASSERT_FALSE(r.complete());
    TEST_ASSERT_EQUAL(0, r.size());

    // A fresh message reassembles cleanly.
    TEST_ASSERT_EQUAL((int)FeedResult::kComplete,
                      (int)r.feed(7, 0, true, payload.data(), 10, 2000));
    TEST_ASSERT_TRUE(r.complete());
    TEST_ASSERT_EQUAL(10, r.size());
}

void test_reassembler_gap_discards_partial() {
    Reassembler r;
    const auto a = makePayload(25);
    // Fragment 0, then a gap: fragment 2 arrives with no fragment 1.
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial,
                      (int)r.feed(5, 0, false, a.data(), 25, 0));
    TEST_ASSERT_EQUAL((int)FeedResult::kIgnored, (int)r.feed(5, 2, false, a.data(), 25, 1));
    TEST_ASSERT_FALSE(r.complete());
    // Later fragments are ignored until a new fragment 0.
    TEST_ASSERT_EQUAL((int)FeedResult::kIgnored, (int)r.feed(5, 3, false, a.data(), 25, 2));
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial,
                      (int)r.feed(5, 0, false, a.data(), 25, 3));
    TEST_ASSERT_EQUAL(25, r.size());
}

void test_reassembler_duplicate_lower_index_ignored() {
    Reassembler r;
    const auto a = makePayload(25);
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 0, false, a.data(), 25, 0));
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 1, false, a.data(), 25, 1));
    TEST_ASSERT_EQUAL(50, r.size());
    // A re-delivered lower fragment is a duplicate: ignored, size unchanged.
    TEST_ASSERT_EQUAL((int)FeedResult::kIgnored, (int)r.feed(1, 1, false, a.data(), 25, 2));
    TEST_ASSERT_EQUAL(50, r.size());
    // A fresh fragment 0 restarts the message.
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 0, false, a.data(), 25, 2));
    TEST_ASSERT_EQUAL(25, r.size());
}

void test_reassembler_keys_partials_by_msgid() {
    Reassembler r;
    const auto a = makePayload(25);
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 0, false, a.data(), 25, 0));
    // Fragment 1 of a DIFFERENT message: no partial for msgId 2, ignored.
    TEST_ASSERT_EQUAL((int)FeedResult::kIgnored, (int)r.feed(2, 1, false, a.data(), 25, 1));
    // Message 1's partial is intact.
    TEST_ASSERT_EQUAL(25, r.size());
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 1, false, a.data(), 25, 2));
    TEST_ASSERT_EQUAL(50, r.size());
}

void test_reassembler_frag_zero_replaces() {
    Reassembler r;
    const auto a = makePayload(30);
    const auto b = makePayload(10);
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 0, false, a.data(), 30, 0));
    TEST_ASSERT_EQUAL(30, r.size());
    // A new fragment 0 for the same msgId restarts the message.
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 0, false, b.data(), 10, 1));
    TEST_ASSERT_EQUAL(10, r.size());
    // And for a different msgId it claims its own slot.
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(2, 0, false, b.data(), 10, 2));
    TEST_ASSERT_EQUAL(10, r.size());
    TEST_ASSERT_EQUAL(2, r.msgId());
}

void test_reassembler_stale_partial_timeout() {
    Reassembler r;
    const auto a = makePayload(25);
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 0, false, a.data(), 25, 0));
    // Exactly 5000 ms later is still fresh.
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 1, false, a.data(), 25, 5000));
    // 5001 ms after the last fragment: the partial is stale and discarded.
    TEST_ASSERT_EQUAL((int)FeedResult::kIgnored, (int)r.feed(1, 2, false, a.data(), 25, 10001));
    TEST_ASSERT_FALSE(r.complete());
    TEST_ASSERT_EQUAL(0, r.size());
    // A fresh fragment 0 recovers.
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial, (int)r.feed(1, 0, false, a.data(), 25, 10002));
    TEST_ASSERT_EQUAL(25, r.size());
}

void test_reassembler_overflow_and_boundary() {
    Reassembler r;
    std::vector<uint8_t> big(kMaxMessageBytes + 100, 0xAB);
    TEST_ASSERT_EQUAL((int)FeedResult::kPartial,
                      (int)r.feed(3, 0, false, big.data(), 4000, 0));
    // 4000 + 200 > 4096: overflow discards and the rest is ignored.
    TEST_ASSERT_EQUAL((int)FeedResult::kOverflow,
                      (int)r.feed(3, 1, true, big.data() + 4000, 200, 1));
    TEST_ASSERT_FALSE(r.complete());
    TEST_ASSERT_EQUAL((int)FeedResult::kOverflow, (int)r.feed(3, 2, true, big.data(), 10, 2));
    // A fresh message clears the overflow state.
    TEST_ASSERT_EQUAL((int)FeedResult::kComplete,
                      (int)r.feed(4, 0, true, big.data(), 100, 3));
    TEST_ASSERT_TRUE(r.complete());
    // Exact 4096 boundary fits.
    TEST_ASSERT_EQUAL((int)FeedResult::kComplete,
                      (int)r.feed(5, 0, true, big.data(), kMaxMessageBytes, 4));
    TEST_ASSERT_EQUAL(kMaxMessageBytes, r.size());
}

// --- A15: id generator ---------------------------------------------------------

void test_format_id() {
    char out[17];
    relayid::formatId(0, out);
    TEST_ASSERT_EQUAL_STRING("0000000000000000", out);
    TEST_ASSERT_EQUAL(16, strlen(out));

    relayid::formatId(1, out);
    TEST_ASSERT_EQUAL_STRING("0000000000000001", out);

    relayid::formatId(0xdeadbeefcafebabeULL, out);
    TEST_ASSERT_EQUAL_STRING("deadbeefcafebabe", out);

    relayid::formatId(0xffffffffffffffffULL, out);
    TEST_ASSERT_EQUAL_STRING("ffffffffffffffff", out);

    // Every char is lowercase hex; NUL-terminated.
    relayid::formatId(0x0123456789abcdefULL, out);
    TEST_ASSERT_EQUAL_STRING("0123456789abcdef", out);
    TEST_ASSERT_EQUAL_CHAR('\0', out[16]);
}

// --- A16: err strings -----------------------------------------------------------

void test_err_parse_and_name() {
    ble::ErrCode e;
    TEST_ASSERT_TRUE(ble::errParse("deferred", e) && e == ble::ErrCode::kDeferred);
    TEST_ASSERT_TRUE(ble::errParse("too_large", e) && e == ble::ErrCode::kTooLarge);
    TEST_ASSERT_TRUE(ble::errParse("timeout", e) && e == ble::ErrCode::kTimeout);
    TEST_ASSERT_TRUE(ble::errParse("network", e) && e == ble::ErrCode::kNetwork);
    TEST_ASSERT_TRUE(ble::errParse("not_allowed", e) && e == ble::ErrCode::kNotAllowed);
    TEST_ASSERT_TRUE(ble::errParse("bad_request", e) && e == ble::ErrCode::kBadRequest);

    // JSON null arrives as nullptr or "" after ArduinoJson's `| ""` coercion.
    ble::errParse(nullptr, e);
    TEST_ASSERT_EQUAL(ble::ErrCode::kNone, e);
    ble::errParse("", e);
    TEST_ASSERT_EQUAL(ble::ErrCode::kNone, e);
    // Unknown strings degrade to kNone.
    ble::errParse("bogus", e);
    TEST_ASSERT_EQUAL(ble::ErrCode::kNone, e);

    // errName round-trips every recognised value.
    TEST_ASSERT_EQUAL_STRING("null", ble::errName(ble::ErrCode::kNone));
    TEST_ASSERT_EQUAL_STRING("deferred", ble::errName(ble::ErrCode::kDeferred));
    TEST_ASSERT_EQUAL_STRING("too_large", ble::errName(ble::ErrCode::kTooLarge));
    TEST_ASSERT_EQUAL_STRING("timeout", ble::errName(ble::ErrCode::kTimeout));
    TEST_ASSERT_EQUAL_STRING("network", ble::errName(ble::ErrCode::kNetwork));
    TEST_ASSERT_EQUAL_STRING("not_allowed", ble::errName(ble::ErrCode::kNotAllowed));
    TEST_ASSERT_EQUAL_STRING("bad_request", ble::errName(ble::ErrCode::kBadRequest));

    // Only timeout and network are retryable.
    TEST_ASSERT_TRUE(ble::errRetryable(ble::ErrCode::kTimeout));
    TEST_ASSERT_TRUE(ble::errRetryable(ble::ErrCode::kNetwork));
    TEST_ASSERT_FALSE(ble::errRetryable(ble::ErrCode::kNone));
    TEST_ASSERT_FALSE(ble::errRetryable(ble::ErrCode::kDeferred));
    TEST_ASSERT_FALSE(ble::errRetryable(ble::ErrCode::kTooLarge));
    TEST_ASSERT_FALSE(ble::errRetryable(ble::ErrCode::kNotAllowed));
    TEST_ASSERT_FALSE(ble::errRetryable(ble::ErrCode::kBadRequest));
}

// --- A17-A20: policy machine and clock ------------------------------------------

void test_clock_from_phone_ms() {
    // t + RTT/2: the phone stamped t when it sent; add half the round trip.
    TEST_ASSERT_EQUAL_INT64(1765200000100, relaypolicy::clockFromPhoneMs(1765200000000, 200));
    TEST_ASSERT_EQUAL_INT64(1765200000000, relaypolicy::clockFromPhoneMs(1765200000000, 0));
    TEST_ASSERT_EQUAL_INT64(1765200000000, relaypolicy::clockFromPhoneMs(1765200000000, -5));
    TEST_ASSERT_EQUAL_INT64(1765200000100, relaypolicy::clockFromPhoneMs(1765200000000, 201));
}

void test_retry_budget_and_backoff() {
    Machine m;
    m.begin(0);  // deadline = 0 + kResponseTimeoutMs (10000)
    TEST_ASSERT_EQUAL((int)Phase::Sending, (int)m.phase);
    TEST_ASSERT_EQUAL(10000, m.deadlineMs);

    TEST_ASSERT_EQUAL((int)Action::None, (int)m.poll(9999));
    // Deadline: enter backoff with kRetryBackoffMs[0] = 1000.
    TEST_ASSERT_EQUAL((int)Action::None, (int)m.poll(10000));
    TEST_ASSERT_EQUAL((int)Phase::BackOff, (int)m.phase);
    TEST_ASSERT_EQUAL(11000, m.backoffUntilMs);

    TEST_ASSERT_EQUAL((int)Action::None, (int)m.poll(10999));
    // Backoff expired: retry #1 with a fresh deadline.
    TEST_ASSERT_EQUAL((int)Action::Retry, (int)m.poll(11000));
    TEST_ASSERT_EQUAL((int)Phase::Sending, (int)m.phase);
    TEST_ASSERT_EQUAL(1, m.retriesUsed);
    TEST_ASSERT_EQUAL(21000, m.deadlineMs);

    // Retries #2 and #3 use kRetryBackoffMs[1] = 5000 and [2] = 15000.
    TEST_ASSERT_EQUAL((int)Action::None, (int)m.poll(21000));
    TEST_ASSERT_EQUAL(26000, m.backoffUntilMs);
    TEST_ASSERT_EQUAL((int)Action::Retry, (int)m.poll(26000));
    TEST_ASSERT_EQUAL(2, m.retriesUsed);
    TEST_ASSERT_EQUAL((int)Action::None, (int)m.poll(36000));
    TEST_ASSERT_EQUAL(51000, m.backoffUntilMs);
    TEST_ASSERT_EQUAL((int)Action::Retry, (int)m.poll(51000));
    TEST_ASSERT_EQUAL(3, m.retriesUsed);

    // Budget exhausted: the fourth deadline gives up immediately.
    TEST_ASSERT_EQUAL((int)Action::GiveUp, (int)m.poll(61000));
    TEST_ASSERT_EQUAL((int)Phase::Idle, (int)m.phase);
    // Idle polls stay quiet.
    TEST_ASSERT_EQUAL((int)Action::None, (int)m.poll(62000));

    // Backoff helper clamps past the end.
    TEST_ASSERT_EQUAL(1000, retryBackoffMs(0));
    TEST_ASSERT_EQUAL(5000, retryBackoffMs(1));
    TEST_ASSERT_EQUAL(15000, retryBackoffMs(2));
    TEST_ASSERT_EQUAL(15000, retryBackoffMs(9));
    TEST_ASSERT_EQUAL(10000, responseDeadlineMs(ble::kTimeoutMs));
}

void test_retry_now_from_retryable_err() {
    Machine m;
    m.begin(0);
    // Phone answered err "timeout" at t=500: backoff 1000, then retry.
    TEST_ASSERT_EQUAL((int)Action::None, (int)m.retryNow(500));
    TEST_ASSERT_EQUAL((int)Phase::BackOff, (int)m.phase);
    TEST_ASSERT_EQUAL(1500, m.backoffUntilMs);
    TEST_ASSERT_EQUAL((int)Action::Retry, (int)m.poll(1500));
    TEST_ASSERT_EQUAL(1, m.retriesUsed);
    TEST_ASSERT_EQUAL(11500, m.deadlineMs);

    // With the budget spent, retryNow gives up immediately.
    m.retriesUsed = ble::kRetries;
    TEST_ASSERT_EQUAL((int)Action::GiveUp, (int)m.retryNow(12000));
    TEST_ASSERT_EQUAL((int)Phase::Idle, (int)m.phase);
}

void test_deferred_resend_schedule() {
    Machine m;
    m.begin(0);
    m.beginDeferred(1000);  // phone answered err "deferred" at t=1000
    TEST_ASSERT_EQUAL((int)Phase::Deferred, (int)m.phase);
    TEST_ASSERT_EQUAL(31000, m.nextResendMs);
    TEST_ASSERT_EQUAL(121000, m.deferredDeadlineMs);

    // No resend before 30 s; then one every 30 s.
    TEST_ASSERT_EQUAL((int)Action::None, (int)m.poll(30999));
    TEST_ASSERT_EQUAL((int)Action::ResendDeferred, (int)m.poll(31000));
    TEST_ASSERT_EQUAL(61000, m.nextResendMs);
    TEST_ASSERT_EQUAL((int)Action::ResendDeferred, (int)m.poll(61000));
    TEST_ASSERT_EQUAL((int)Action::ResendDeferred, (int)m.poll(91000));

    // The deferred window caps the wait.
    TEST_ASSERT_EQUAL((int)Action::None, (int)m.poll(120999));
    TEST_ASSERT_EQUAL((int)Action::GiveUp, (int)m.poll(121000));
    TEST_ASSERT_EQUAL((int)Phase::Idle, (int)m.phase);
}

// --- request-cap split (32 KB requests, 4 KB responses) --------------------

void test_max_request_bytes_for_mtu() {
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)frame::maxRequestBytesForMtu(6));     // no room
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)frame::maxRequestBytesForMtu(3));     // below header
    TEST_ASSERT_EQUAL_UINT(4352u, (unsigned)frame::maxRequestBytesForMtu(23)); // 256 x 17
    TEST_ASSERT_EQUAL_UINT(32768u, (unsigned)frame::maxRequestBytesForMtu(185)); // cap binds
    TEST_ASSERT_EQUAL_UINT(32768u, (unsigned)frame::maxRequestBytesForMtu(517));
    TEST_ASSERT_EQUAL_UINT(32768u, (unsigned)frame::maxRequestBytesForMtu(1024));
}

void test_large_request_frame_layout() {
    // A 32 KB request at MTU 517 frames into 65 fragments, under the
    // 256-fragment ceiling, with only the last fragment flagged.
    const size_t total = frame::kMaxRequestBytes;
    const size_t chunk = frame::maxChunkForMtu(517);  // 511
    const size_t count = frame::frameCount(total, chunk);
    TEST_ASSERT_EQUAL_UINT(65u, (unsigned)count);
    TEST_ASSERT_TRUE(count <= frame::kMaxFragments);

    std::vector<uint8_t> payload(total);
    for (size_t i = 0; i < total; i++) payload[i] = uint8_t(i * 7 + 3);

    std::vector<uint8_t> out(count * (frame::kHeaderLen + chunk));
    const size_t written = frame::encodeFrames(out.data(), out.size(), 0x33,
                                               payload.data(), total, chunk);
    // 64 full frames (3 + 511) plus one short frame (3 + 64).
    TEST_ASSERT_EQUAL_UINT(64 * (frame::kHeaderLen + chunk) + frame::kHeaderLen + 64,
                           (unsigned)written);

    size_t off = 0;
    unsigned lastSeen = 0;
    for (size_t i = 0; i < count; i++) {
        TEST_ASSERT_EQUAL_UINT8(0x33, out[off]);
        TEST_ASSERT_EQUAL_UINT8(uint8_t(i), out[off + 1]);
        if (out[off + 2] & frame::kFlagLast) lastSeen++;
        const size_t len = (i + 1 == count) ? total - i * chunk : chunk;
        TEST_ASSERT_EQUAL_UINT8(payload[i * chunk], out[off + frame::kHeaderLen]);
        off += frame::kHeaderLen + len;
    }
    TEST_ASSERT_EQUAL_UINT(1u, lastSeen);
    TEST_ASSERT_EQUAL_UINT((unsigned)off, (unsigned)written);
}

int main() {
    UNITY_BEGIN();
    // Golden vectors (guide section 3).
    RUN_TEST(test_golden_hello_world_4byte_fragments);
    RUN_TEST(test_golden_empty_message);
    RUN_TEST(test_golden_exact_boundary_8byte);
    // Codec primitives.
    RUN_TEST(test_header_roundtrip);
    RUN_TEST(test_max_chunk_for_mtu);
    RUN_TEST(test_frame_count_boundaries);
    RUN_TEST(test_encode_frames_rejects_oversized_buffer);
    RUN_TEST(test_encode_frames_layout);
    // Reassembly rules.
    RUN_TEST(test_reassembler_complete_and_release);
    RUN_TEST(test_reassembler_gap_discards_partial);
    RUN_TEST(test_reassembler_duplicate_lower_index_ignored);
    RUN_TEST(test_reassembler_keys_partials_by_msgid);
    RUN_TEST(test_reassembler_frag_zero_replaces);
    RUN_TEST(test_reassembler_stale_partial_timeout);
    RUN_TEST(test_reassembler_overflow_and_boundary);
    // Id, err strings, policy.
    RUN_TEST(test_format_id);
    RUN_TEST(test_err_parse_and_name);
    RUN_TEST(test_clock_from_phone_ms);
    RUN_TEST(test_retry_budget_and_backoff);
    RUN_TEST(test_retry_now_from_retryable_err);
    RUN_TEST(test_deferred_resend_schedule);
    // Request-cap split (32 KB requests, 4 KB responses).
    RUN_TEST(test_max_request_bytes_for_mtu);
    RUN_TEST(test_large_request_frame_layout);
    return UNITY_END();
}
