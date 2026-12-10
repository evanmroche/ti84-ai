#pragma once

// Relay request client.
//
// Owns the single in-flight request: id/msgId allocation, the retry and
// deferred state machine (relay_policy::Machine, pure and unit-tested),
// response parsing, id-based matching, and RTC sync from the phone's
// millisecond epoch. The request queue lives in BleTransport; this module
// drives it from poll().
//
// Matching: responses are matched by their JSON "id", never by the frame
// msgId - a late deferred reply reuses the original request's msgId, and
// retries deliberately use fresh msgIds. The one exception is a message with
// an empty id (err "too_large"), which is matched by the frame msgId.
//
// Timing: the per-attempt deadline is timeoutMs + 3000 and starts when the
// last request fragment has been notified. Retryable failures (phone err
// "timeout"/"network", or the deadline) re-send the SAME id under a FRESH
// msgId after backoff. err "deferred" keeps the request open and re-sends the
// same id every ~30 s until a final result arrives.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_random.h>
#include <mbedtls/base64.h>

#include "ble_protocol.h"
#include "ble_transport.h"
#include "relay_id.h"
#include "relay_policy.h"
#include "time_sync.h"

namespace RelayClient {

enum class SendResult : uint8_t {
    kOk = 0,
    kBusy,      // a request is already in flight (or the queue is full)
    kTooLarge,  // envelope exceeds the 4096 B request cap; not sent
};

struct Result {
    bool received = false;   // a terminal outcome arrived (result or give-up)
    bool tooLong = false;    // response exceeded the 4096 B reassembly cap
    String id;               // id of the request this result belongs to
    uint8_t msgId = 0;       // frame msgId of the triggering message
    ble::ErrCode err = ble::ErrCode::kNone;
    int status = 0;          // HTTP status from the phone
    String body;             // response body (unescaped by ArduinoJson)
};

namespace {

relaypolicy::Machine g_machine;
String g_currentId;          // id of the in-flight request
uint8_t g_currentMsgId = 0;  // frame msgId of the in-flight request
bool g_rttArmed = false;     // true until the last request fragment went out
unsigned long g_sentMs = 0;  // last request fragment send time (RTT clock)

// Reassembled responses are copied here before parsing. Loop task only, so
// no lock is needed; keeps the 4 KB buffer off the task stack.
uint8_t g_respBuf[frame::kMaxMessageBytes];

struct Envelope {
    bool valid = false;
    String id;
    ble::ErrCode err = ble::ErrCode::kNone;
    int status = 0;
    String body;
    bool bodyIsB64 = false;  // the phone picks the body encoding
    int64_t t = -1;  // Unix ms, fresh on every phone send
};

Envelope decodeEnvelope(const uint8_t *buf, size_t len) {
    Envelope env;
    DynamicJsonDocument doc(len + 256);
    const DeserializationError derr = deserializeJson(doc, buf, len);
    if (derr) {
        Serial.printf("[relay] response parse failed: %s (len=%u)\n",
                      derr.c_str(), (unsigned)len);
        return env;
    }
    env.valid = true;
    env.id = doc["id"] | "";
    // err is always present: JSON null (or absent) means kNone.
    ble::errParse(doc["err"] | "", env.err);
    env.status = doc["status"] | 0;
    env.body = doc["body"] | "";
    env.bodyIsB64 = doc["b64"] | false;
    if (!doc["t"].isNull()) env.t = doc["t"].as<int64_t>();
    return env;
}

// Decode a base64 body. The phone chooses the encoding per response, so a
// b64=true body must be decoded before it is treated as text. Invalid base64
// passes through unchanged.
String decodeBase64Body(const String &in) {
    size_t outLen = 0;
    mbedtls_base64_decode(nullptr, 0, &outLen,
                          (const uint8_t *)in.c_str(), in.length());
    if (outLen == 0) return in;
    uint8_t *buf = (uint8_t *)malloc(outLen + 1);
    if (buf == nullptr) return in;
    if (mbedtls_base64_decode(buf, outLen + 1, &outLen,
                              (const uint8_t *)in.c_str(), in.length()) != 0) {
        free(buf);
        return in;
    }
    buf[outLen] = '\0';
    String out((const char *)buf);
    free(buf);
    return out;
}

Result terminal(uint8_t msgId, ble::ErrCode err, int status, const String &body) {
    Result r;
    r.received = true;
    r.id = g_currentId;
    r.msgId = msgId;
    r.err = err;
    r.status = status;
    r.body = body;
    return r;
}

// Consume the head queue entry once a terminal outcome is decided.
void finish() {
    BleTransport::dropHead();
    g_machine.finish();
    g_rttArmed = false;
}

}  // namespace

// --- request submission -----------------------------------------------------

// A fresh id: 64 random bits as 16 lowercase hex chars. Unique across reboots
// (esp_random), which matters because the phone caches the last 32 responses
// by id on disk. One id per logical request; retries reuse it.
String newId() {
    const uint32_t hi = esp_random();
    const uint32_t lo = esp_random();
    char out[17];
    relayid::formatId(((uint64_t)hi << 32) | lo, out);
    return String(out);
}

// Queue a request payload and start the send/retry state machine. The caller
// built the envelope around `id` (from newId()). The transport copies the
// payload. Envelopes the live link cannot frame are refused locally, never
// sent: one message caps at 256 x (MTU - 6) bytes (fragIndex is uint8), and
// 32768 bytes overall. While disconnected the preferred MTU is assumed; the
// link negotiates it on connect.
SendResult send(const String &id, const uint8_t *payload, size_t len) {
    if (g_machine.phase != relaypolicy::Phase::Idle) return SendResult::kBusy;
    const size_t linkMtu = BleTransport::connected()
                               ? (size_t)BleTransport::mtu()
                               : (size_t)ble::kPreferredMtu;
    const size_t cap = frame::maxRequestBytesForMtu(linkMtu);
    if (len > cap) {
        Serial.printf("[relay] id=%s request too large: %u bytes (cap %u at mtu %u)\n",
                      id.c_str(), (unsigned)len, (unsigned)cap, (unsigned)linkMtu);
        return SendResult::kTooLarge;
    }
    const uint8_t msgId = BleTransport::nextMsgId();
    if (!BleTransport::enqueue(msgId, payload, len)) return SendResult::kBusy;
    g_currentId = id;
    g_currentMsgId = msgId;
    g_rttArmed = true;
    g_machine.begin(millis());
    BleTransport::pump();
    return SendResult::kOk;
}

// --- polling ----------------------------------------------------------------

// Drive the state machine. Call from loop() (or from the blocking wait in
// OpenAI::runRequest). Returns a Result with received=true when the request
// reaches a terminal outcome; received=false means keep polling.
Result poll() {
    Result r;
    if (g_machine.phase == relaypolicy::Phase::Idle) return r;

    const unsigned long now = millis();

    if (BleTransport::queueCount() == 0) {
        // Queue entry vanished (should not happen while busy): abandon.
        g_machine.finish();
        return r;
    }

    // Response over the reassembly cap: terminal, matched by msgId because
    // the overflowing message never yields a parseable JSON id.
    uint8_t overflowId = 0;
    if (BleTransport::takeOverflow(&overflowId) && overflowId == g_currentMsgId) {
        Serial.printf("[relay] id=%s response over %u bytes\n",
                      g_currentId.c_str(), (unsigned)frame::kMaxMessageBytes);
        finish();
        r = terminal(g_currentMsgId, ble::ErrCode::kNone, 0, String(""));
        r.tooLong = true;
        return r;
    }

    // The attempt deadline starts once the last request fragment went out.
    if (!BleTransport::headSent()) {
        BleTransport::pump();
        return r;
    }
    if (g_rttArmed) {
        g_rttArmed = false;
        g_sentMs = now;
    }

    // Completed response message(s).
    uint8_t msgId = 0;
    size_t len = 0;
    if (BleTransport::takeResponse(&msgId, g_respBuf, sizeof(g_respBuf), &len)) {
        PowerManager::noteActivity();
        Envelope env = decodeEnvelope(g_respBuf, len);

        // Match by id; an empty id (too_large and friends) matches by msgId.
        const bool isCurrent = env.valid &&
            ((env.id.length() > 0 && env.id == g_currentId) ||
             (env.id.length() == 0 && msgId == g_currentMsgId));

        if (!isCurrent) {
            // Stale response or unparseable frame: ignore. The deadline retry
            // re-asks, and the phone can answer from its id cache.
            if (!env.valid) {
                Serial.printf("[relay] msgId=%u unparseable response; ignoring\n",
                              (unsigned)msgId);
            }
        } else {
            // The phone picks the body encoding; decode when it says so.
            if (env.bodyIsB64) env.body = decodeBase64Body(env.body);

            // Clock: any valid response carrying a fresh epoch updates the
            // RTC, even one that errors (not_allowed still syncs). t is ms,
            // stamped when the phone sent; add half the measured RTT.
            if (env.t >= ble::kTimeMinEpochMs) {
                const int64_t rttMs = (int64_t)now - (int64_t)g_sentMs;
                TimeSync::applyEpochMs(env.t, rttMs);
            }

            switch (env.err) {
                case ble::ErrCode::kDeferred:
                    // Phone accepted the request and is working in the
                    // background. Hold open; resend the same id periodically.
                    Serial.printf("[relay] id=%s deferred\n", g_currentId.c_str());
                    g_machine.beginDeferred(now);
                    return r;

                case ble::ErrCode::kTimeout:
                case ble::ErrCode::kNetwork: {
                    // Retryable: same id, fresh msgId, after backoff.
                    Serial.printf("[relay] id=%s err=%s; retrying\n",
                                  g_currentId.c_str(), ble::errName(env.err));
                    if (g_machine.retryNow(now) == relaypolicy::Action::GiveUp) {
                        Serial.printf("[relay] id=%s gave up after %u retries\n",
                                      g_currentId.c_str(), (unsigned)ble::kRetries);
                        finish();
                        return terminal(msgId, ble::ErrCode::kTimeout, 0,
                                        String("relay timeout"));
                    }
                    break;
                }

                case ble::ErrCode::kNone:
                    // Done. HTTP errors are NOT relay errors: a 404 arrives
                    // here with status 404 and the body holds the error JSON.
                    finish();
                    return terminal(msgId, ble::ErrCode::kNone, env.status, env.body);

                default:
                    // too_large / not_allowed / bad_request: terminal.
                    Serial.printf("[relay] id=%s err=%s status=%d\n",
                                  g_currentId.c_str(), ble::errName(env.err), env.status);
                    finish();
                    return terminal(msgId, env.err, env.status, env.body);
            }
        }
    }

    // Drive the retry/deferred timers.
    switch (g_machine.poll(now)) {
        case relaypolicy::Action::Retry:
        case relaypolicy::Action::ResendDeferred: {
            const uint8_t newMsgId = BleTransport::nextMsgId();
            if (!BleTransport::restartHead(newMsgId)) {
                g_machine.finish();  // queue entry vanished; abandon silently
                break;
            }
            g_currentMsgId = newMsgId;
            g_rttArmed = true;
            Serial.printf("[relay] id=%s resend msgId=%u\n",
                          g_currentId.c_str(), (unsigned)newMsgId);
            BleTransport::pump();
            break;
        }
        case relaypolicy::Action::GiveUp:
            Serial.printf("[relay] id=%s deadline; gave up after %u retries\n",
                          g_currentId.c_str(), (unsigned)ble::kRetries);
            finish();
            return terminal(g_currentMsgId, ble::ErrCode::kTimeout, 0,
                            String("relay timeout"));
        case relaypolicy::Action::None:
            break;
    }

    BleTransport::pump();  // keep notifying in case frames were dropped
    return r;
}

// True while a request is in flight (any non-idle phase).
bool busy() { return g_machine.phase != relaypolicy::Phase::Idle; }

relaypolicy::Phase phase() { return g_machine.phase; }

}  // namespace RelayClient
