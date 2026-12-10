#pragma once

// Chunked full-resolution photo sender (the PHOTO message path).
//
// The snap-solve request carries a budget-sized image: the relay request cap
// is MTU-aware (32 KB on a healthy link), so the model sees a downscaled
// capture. The phone copy is different - main.cpp captures at the photo
// preset after the answer is on the calculator screen, base64-encodes it,
// and hands it to start(). poll() then streams it through the existing
// transport queue as PHOTO envelope messages:
//
//   {"v":1,"id":"<id>","method":"PHOTO","url":"","body":"<chunk>",
//    "b64":true,"chunk":i,"chunks":N,"timeoutMs":7000}
//
// Each chunk is its own frame message (msgId, reassembly, and the request
// cap all apply per chunk; chunks stay at 3900 B regardless of the cap).
// The phone accumulates chunks by id, saves the JPEG to the photo library
// when the last chunk lands, and answers once with that id. The ESP32
// ignores that answer (unknown id, relay idle). Chunks are fire-and-forget:
// the queue plus notify back-pressure paces the stream, and a lost chunk
// means the phone answers bad_request instead of saving.
//
// Queue etiquette: at most kQueueLimit-1 photo entries are ever queued, so
// a relay request always has a free slot. BleTransport::pump() drops
// completed photo heads (RelayClient drops request heads), so the queue
// keeps advancing. headSent() is photo-aware, so a request queued behind
// photo chunks starts its deadline only when its own frames went out.
//
// Loop task only.

#include <Arduino.h>

#include "ble_protocol.h"
#include "photo_chunk.h"
#include "relay_client.h"

namespace PhotoSender {

namespace {

bool g_sending = false;
String g_id;
String g_b64;    // full base64 text; chunks are substrings of it
size_t g_total = 0;
size_t g_next = 0;

}  // namespace

// Begin streaming a photo. Replaces any photo in progress; chunks of the
// previous photo already queued still drain and save under their own id.
void start(const String &base64) {
    if (base64.length() == 0) return;
    g_id = RelayClient::newId();
    g_b64 = base64;
    g_total = photochunk::chunkCount(base64.length());
    g_next = 0;
    g_sending = true;
    Serial.printf("[photo] id=%s %u b64 chars in %u chunks\n",
                  g_id.c_str(), (unsigned)base64.length(),
                  (unsigned)g_total);
}

bool active() { return g_sending; }

void poll() {
    if (!g_sending) return;

    // Completed photo heads are dropped by BleTransport::pump() (the old
    // headIsPhoto() && headSent() check here could never fire: headSent()
    // excludes photo entries). Request heads belong to RelayClient.

    // Keep chunks flowing while a slot is free (one slot stays reserved
    // for relay requests).
    while (g_next < g_total &&
           BleTransport::queueCount() < ble::kQueueLimit - 1) {
        const size_t off = g_next * photochunk::kChunkBytes;
        // chunkLen takes the total CHARACTER count, not the chunk count
        // (passing g_total here gave chunk 0 a 34-char body and every
        // later chunk an empty one).
        const size_t len = photochunk::chunkLen(g_next, g_b64.length());

        String env;
        env.reserve(len + 200);
        env += "{\"v\":1,\"id\":\"";
        env += g_id;
        env += "\",\"method\":\"PHOTO\",\"url\":\"\",\"body\":\"";
        env += g_b64.substring(off, off + len);
        env += "\",\"b64\":true,\"chunk\":";
        env += String((unsigned)g_next);
        env += ",\"chunks\":";
        env += String((unsigned)g_total);
        env += ",\"timeoutMs\":7000}";

        const uint8_t msgId = BleTransport::nextMsgId();
        if (!BleTransport::enqueue(msgId, (const uint8_t *)env.c_str(),
                                   env.length(), true)) {
            break;  // queue full; retry on the next poll
        }
        g_next++;
    }

    // Done when every chunk is queued and no photo entry remains.
    if (g_next >= g_total && !BleTransport::anyPhoto()) {
        g_sending = false;
        Serial.printf("[photo] sent id=%s (%u chunks)\n",
                      g_id.c_str(), (unsigned)g_total);
        return;
    }

    BleTransport::pump();
}

}  // namespace PhotoSender