#pragma once

// Pure relay timing and retry/deferred state machine. No Arduino headers, so
// native unit tests can drive it with a synthetic clock. relay_client.h owns
// the side effects (re-notify, drop, parse) and asks the machine what to do.
//
// Phases:
//   Sending  - the request is queued/notified; waiting for a response.
//              Deadline = send + kResponseTimeoutMs (timeoutMs + 3000).
//   BackOff  - waiting retryBackoffMs(retriesUsed) before re-notifying the
//              same id with a FRESH msgId.
//   Deferred - the phone answered err "deferred" and is working in the
//              background. Re-send the same id every kDeferredResendMs until a
//              final result, or kDeferredMaxMs elapses.
//
// Retries are budgeted at ble::kRetries. Only err "timeout"/"network" and the
// Sending deadline trigger a retry; the other terminal errs end the request.

#include <stdint.h>

#include "ble_protocol.h"

namespace relaypolicy {

enum class Phase : uint8_t {
    Idle = 0,
    Sending = 1,
    BackOff = 2,
    Deferred = 3,
};

enum class Action : uint8_t {
    None,             // keep waiting
    Retry,            // re-send the same id with a fresh msgId (machine is
                      //   already back in Sending with a fresh deadline)
    ResendDeferred,   // re-send the same id while deferred (nextResend advanced)
    GiveUp,           // retry budget or deferred window exhausted
};

constexpr uint8_t kBackoffCount =
    uint8_t(sizeof(ble::kRetryBackoffMs) / sizeof(ble::kRetryBackoffMs[0]));

// Backoff before the retry that would be attempt #(n+1), n 0-based. Clamped to
// the last entry.
inline unsigned long retryBackoffMs(uint8_t n) {
    if (n >= kBackoffCount) n = kBackoffCount - 1;
    return ble::kRetryBackoffMs[n];
}

inline bool hasMoreRetries(uint8_t retriesUsed) {
    return retriesUsed < ble::kRetries;
}

// ESP32 per-attempt deadline offset past the request's timeoutMs.
inline unsigned long responseDeadlineMs(unsigned long timeoutMs) {
    return timeoutMs + 3000;
}

// Clock target from the phone's t (Unix ms) and the measured round-trip time.
// The phone stamped t when it SENT the response; the response then took about
// rtt/2 to arrive, so the phone's clock right now is about t + rtt/2.
inline int64_t clockFromPhoneMs(int64_t epochMs, int64_t rttMs) {
    if (rttMs < 0) rttMs = 0;
    return epochMs + rttMs / 2;
}

struct Machine {
    Phase phase = Phase::Idle;
    uint8_t retriesUsed = 0;
    unsigned long deadlineMs = 0;
    unsigned long backoffUntilMs = 0;
    unsigned long nextResendMs = 0;
    unsigned long deferredDeadlineMs = 0;

    // Start a brand-new request: reset the retry budget and begin Sending.
    void begin(unsigned long nowMs) {
        retriesUsed = 0;
        phase = Phase::Sending;
        deadlineMs = nowMs + ble::kResponseTimeoutMs;
    }

    // The phone answered err "deferred": hold the request open and resend the
    // same id every kDeferredResendMs until kDeferredMaxMs elapses.
    void beginDeferred(unsigned long nowMs) {
        phase = Phase::Deferred;
        nextResendMs = nowMs + ble::kDeferredResendMs;
        deferredDeadlineMs = nowMs + ble::kDeferredMaxMs;
    }

    // The phone answered a retryable err ("timeout"/"network") or the deadline
    // passed: retry after backoff if budget remains, else give up.
    Action retryNow(unsigned long nowMs) {
        if (hasMoreRetries(retriesUsed)) {
            phase = Phase::BackOff;
            backoffUntilMs = nowMs + retryBackoffMs(retriesUsed);
            return Action::None;
        }
        phase = Phase::Idle;
        return Action::GiveUp;
    }

    void finish() {
        phase = Phase::Idle;
        retriesUsed = 0;
    }

    // Drive the timers. Call once per poll while the request is active.
    Action poll(unsigned long nowMs) {
        if (phase == Phase::Sending) {
            if (nowMs < deadlineMs) return Action::None;
            return retryNow(nowMs);
        }
        if (phase == Phase::BackOff) {
            if (nowMs < backoffUntilMs) return Action::None;
            retriesUsed++;
            phase = Phase::Sending;
            deadlineMs = nowMs + ble::kResponseTimeoutMs;
            return Action::Retry;
        }
        if (phase == Phase::Deferred) {
            if (nowMs >= deferredDeadlineMs) {
                phase = Phase::Idle;
                return Action::GiveUp;
            }
            if (nowMs >= nextResendMs) {
                nextResendMs = nowMs + ble::kDeferredResendMs;
                return Action::ResendDeferred;
            }
            return Action::None;
        }
        return Action::None;  // Idle
    }
};

}  // namespace relaypolicy
