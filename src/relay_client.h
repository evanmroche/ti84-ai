#pragma once

// Relay request client.
//
// Owns the single in-flight request: retries with backoff (same msgId),
// the deferred-response wait, the timeout + grace path, response parsing,
// and RTC sync from the phone's epoch. The request queue lives in
// BleTransport; this module drives it from poll().
//
// States:
//   Sending  - the request is queued and being notified; waiting for a
//              response. Deadline = send + kRelayTimeoutMs (kTimeWaitMs for
//              time requests). One kRelayGraceMs extension is allowed after
//              the deadline, then a retry.
//   BackOff  - waiting kRetryBackoffMs[n] before re-notifying (same id).
//
// Terminal phone error codes (bad frame, http, internal) fail without retry.
// kRelayDeferred resets the deadline without using a retry. An exhausted
// retry budget, or a response over the 4 KB reassembly cap, ends the request.

#include <Arduino.h>
#include <ArduinoJson.h>

#include "ble_protocol.h"
#include "ble_transport.h"
#include "time_sync.h"

namespace RelayClient {

enum class State : uint8_t {
    Idle = 0,
    Sending = 1,
    BackOff = 2,
};

struct Result {
    bool received = false;   // a terminal response arrived (ok or err)
    bool tooLong = false;    // response exceeded the 4 KB reassembly cap
    uint16_t msgId = 0;
    ble::RelayErr err = ble::kRelayOk;
    int status = 0;          // HTTP status from the phone
    String body;             // response body (unescaped by ArduinoJson)
};

namespace {

constexpr uint16_t kMsgIdStart = 1;  // 0 is never used as an id

State g_state = State::Idle;
uint16_t g_msgId = 0;
uint16_t g_nextMsgId = kMsgIdStart;
uint8_t g_retry = 0;            // retries used on the current request
bool g_graceUsed = false;       // one grace extension per attempt
bool g_timeRequest = false;     // current request is a time sync
unsigned long g_deadline = 0;
unsigned long g_backoffUntil = 0;

// Reassembled responses are copied here before parsing. Loop task only, so
// no lock is needed; keeps the 4 KB buffer off the task stack.
uint8_t g_respBuf[frame::kMaxResponseBytes];

uint16_t nextMsgId() {
    const uint16_t id = g_nextMsgId;
    g_nextMsgId = uint16_t((uint32_t(g_nextMsgId) + 1) & 0xFFFF);
    return id;
}

struct Envelope {
    bool valid = false;
    ble::RelayErr err = ble::kRelayOk;
    int status = 0;
    String body;
    int64_t t = -1;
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
    env.err = ble::RelayErr(doc["err"] | (int)ble::kRelayOk);
    env.status = doc["status"] | 0;
    env.body = doc["body"] | "";
    if (!doc["t"].isNull()) env.t = doc["t"].as<int64_t>();
    return env;
}

void startSend() {
    g_state = State::Sending;
    const unsigned long timeout =
        g_timeRequest ? ble::kTimeWaitMs : ble::kRelayTimeoutMs;
    g_deadline = millis() + timeout;
    BleTransport::pump();
}

void startBackoff() {
    g_state = State::BackOff;
    // g_retry counts retries already used (1-based here): retry #1 waits
    // kRetryBackoffMs[0], retry #2 waits [1], and so on.
    uint8_t n = g_retry == 0 ? 0 : uint8_t(g_retry - 1);
    if (n >= ble::kRetries) n = uint8_t(ble::kRetries - 1);
    const unsigned long delayMs = ble::kRetryBackoffMs[n];
    g_backoffUntil = millis() + delayMs;
    Serial.printf("[relay] id=%u retry %u/%u in %lums\n",
                  (unsigned)g_msgId, (unsigned)g_retry,
                  (unsigned)ble::kRetries, (unsigned long)delayMs);
}

// Retry the current request: re-notify the same id from fragment 0.
void retry() {
    g_retry++;
    g_graceUsed = false;
    if (!BleTransport::retryHead(g_msgId)) {
        g_state = State::Idle;  // queue entry vanished; abandon silently
        return;
    }
    startBackoff();
}

// Consume the head queue entry once a terminal result is decided.
void finish() {
    BleTransport::dropHead();
    g_state = State::Idle;
    g_retry = 0;
    g_graceUsed = false;
    g_timeRequest = false;
}

Result terminal(uint16_t msgId, ble::RelayErr err, int status, const String &body) {
    Result r;
    r.received = true;
    r.msgId = msgId;
    r.err = err;
    r.status = status;
    r.body = body;
    return r;
}

}  // namespace

// --- request submission -----------------------------------------------------

// The next message id, for callers building their own envelope. Ids wrap at
// 65536; 0 is skipped.
uint16_t reserveId() { return nextMsgId(); }

// Queue a request payload and start the send/retry state machine. The
// transport copies the payload. Returns false when a request is already in
// flight or the queue is full.
bool send(uint16_t msgId, const uint8_t *payload, size_t len) {
    if (g_state != State::Idle) return false;
    if (!BleTransport::enqueue(msgId, payload, len)) return false;
    g_msgId = msgId;
    g_timeRequest = false;
    g_retry = 0;
    g_graceUsed = false;
    startSend();
    return true;
}

// Queue a time-sync request. The response carries the phone's epoch seconds.
bool requestTime() {
    if (g_state != State::Idle) return false;
    const uint16_t id = nextMsgId();
    char json[48];
    const int n = snprintf(json, sizeof(json), "{\"id\":%u,\"type\":\"time\"}",
                           (unsigned)id);
    if (n <= 0) return false;
    if (!BleTransport::enqueue(id, (const uint8_t *)json, (size_t)n)) return false;
    g_msgId = id;
    g_timeRequest = true;
    g_retry = 0;
    g_graceUsed = false;
    startSend();
    return true;
}

// --- polling ----------------------------------------------------------------

// Drive the state machine. Call from loop() (or from the blocking wait in
// OpenAI::runRequest). Returns a Result with received=true when the request
// reaches a terminal state; received=false means keep polling.
Result poll() {
    Result r;
    if (g_state == State::Idle) return r;

    const unsigned long now = millis();

    if (g_state == State::BackOff) {
        if (now < g_backoffUntil) return r;
        startSend();
    }

    // Response over the reassembly cap: terminal.
    uint16_t overflowId = 0;
    if (BleTransport::takeOverflow(&overflowId) && overflowId == g_msgId) {
        Serial.printf("[relay] id=%u response over %u bytes\n",
                      (unsigned)g_msgId, (unsigned)frame::kMaxResponseBytes);
        finish();
        r.received = true;
        r.tooLong = true;
        r.msgId = g_msgId;
        return r;
    }

    // Completed response frame(s).
    uint16_t msgId = 0;
    size_t len = 0;
    if (BleTransport::takeResponse(&msgId, g_respBuf, sizeof(g_respBuf), &len)) {
        PowerManager::noteActivity();
        if (msgId == g_msgId) {
            const Envelope env = decodeEnvelope(g_respBuf, len);

            // Any valid response carrying a fresh epoch updates the RTC.
            if (env.valid && env.t > ble::kTimeMinEpoch) {
                TimeSync::applyEpoch(env.t);
            }

            if (env.valid && env.err == ble::kRelayDeferred) {
                // Phone accepted the request and is still working.
                // Keep waiting; no retry consumed.
                g_deadline = now + ble::kDeferredWaitMs;
                return r;
            }
            if (env.valid && env.err == ble::kRelayOk) {
                finish();
                return terminal(msgId, ble::kRelayOk, env.status, env.body);
            }
            if (env.valid) {
                // Terminal phone-side error (bad frame / http / internal).
                finish();
                return terminal(msgId, env.err, env.status, env.body);
            }

            Serial.printf("[relay] id=%u bad response frame\n", (unsigned)msgId);
            finish();
            return terminal(msgId, ble::kRelayBadFrame, 0, String(""));
        }
        // Stale response from an earlier request: ignore.
    }

    // Deadline check.
    if (now >= g_deadline) {
        if (!g_graceUsed) {
            g_graceUsed = true;
            g_deadline = now + ble::kRelayGraceMs;
            Serial.printf("[relay] id=%u deadline; grace %lums\n",
                          (unsigned)g_msgId, (unsigned long)ble::kRelayGraceMs);
        } else if (g_retry < ble::kRetries) {
            retry();
        } else {
            Serial.printf("[relay] id=%u gave up after %u retries\n",
                          (unsigned)g_msgId, (unsigned)ble::kRetries);
            finish();
            return terminal(g_msgId, ble::kRelayTimeout, 0, String("relay timeout"));
        }
    }

    BleTransport::pump();  // keep notifying in case frames were dropped
    return r;
}

// True while a request is in flight (Sending or BackOff).
bool busy() { return g_state != State::Idle; }

State state() { return g_state; }

}  // namespace RelayClient
