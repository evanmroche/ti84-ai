#include <unity.h>

#include "frame_codec.h"
#include "photo_chunk.h"

// A chunk plus its envelope wrapper (v, id, method, flags, chunk counters,
// timeoutMs) must fit the 4096-byte frame-message cap.
static_assert(photochunk::kChunkBytes + 196 <= frame::kMaxMessageBytes,
              "chunk envelope budget");

void test_chunk_count_boundaries() {
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)photochunk::chunkCount(0));
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)photochunk::chunkCount(1));
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)photochunk::chunkCount(photochunk::kChunkBytes));
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)photochunk::chunkCount(photochunk::kChunkBytes + 1));
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)photochunk::chunkCount(2 * photochunk::kChunkBytes));
    TEST_ASSERT_EQUAL_UINT(3u, (unsigned)photochunk::chunkCount(2 * photochunk::kChunkBytes + 1));
}

void test_chunk_lengths_cover_the_input() {
    const size_t totals[] = {1, 3899, 3900, 3901, 8000, 123456};
    for (const size_t total : totals) {
        const size_t count = photochunk::chunkCount(total);
        size_t sum = 0;
        for (size_t i = 0; i < count; i++) {
            const size_t len = photochunk::chunkLen(i, total);
            TEST_ASSERT_TRUE_MESSAGE(len > 0, "every chunk carries data");
            TEST_ASSERT_TRUE_MESSAGE(len <= photochunk::kChunkBytes, "chunk fits the budget");
            sum += len;
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)total, (unsigned)sum, "lossless cover");
        // Past the end: no phantom chunk.
        TEST_ASSERT_EQUAL_UINT(0u, (unsigned)photochunk::chunkLen(count, total));
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_chunk_count_boundaries);
    RUN_TEST(test_chunk_lengths_cover_the_input);
    return UNITY_END();
}