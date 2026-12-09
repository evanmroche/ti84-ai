#pragma once

// RTC sync from the phone-supplied epoch (replaces NTP in BLE mode).
//
// Every relay response carries "t" = Unix time in MILLISECONDS, fresh on each
// send. Any response whose t is above ble::kTimeMinEpochMs updates the ESP32
// RTC via settimeofday. The phone is the time source.
//
// The t value is stamped when the phone SENDS the response, which is about
// rtt/2 before it arrives. relay_policy::clockFromPhoneMs folds half the
// measured round-trip time back in so the RTC tracks the phone's clock rather
// than a one-way-delay-ago snapshot of it.

#include <Arduino.h>
#include <sys/time.h>

#include "ble_protocol.h"
#include "relay_policy.h"

namespace TimeSync {

static bool g_synced = false;

// Apply the phone's epoch (ms) to the RTC. rttMs is the measured round-trip
// time of the request that carried this t. Returns false when the value looks
// stale (below kTimeMinEpochMs, i.e. before 11 Nov 2023).
bool applyEpochMs(int64_t epochMs, int64_t rttMs) {
    if (epochMs < ble::kTimeMinEpochMs) {
        return false;
    }
    const int64_t targetMs = relaypolicy::clockFromPhoneMs(epochMs, rttMs);
    struct timeval tv;
    tv.tv_sec = (time_t)(targetMs / 1000);
    tv.tv_usec = (suseconds_t)((targetMs % 1000) * 1000);
    settimeofday(&tv, nullptr);
    g_synced = true;
    Serial.printf("[time] RTC set to epoch %lld ms (rtt %lld ms)\n",
                  (long long)targetMs, (long long)rttMs);
    return true;
}

bool applyEpochMs(int64_t epochMs) {
    return applyEpochMs(epochMs, 0);
}

// Current epoch milliseconds. Returns a 1970-based value until the first phone
// sync, so callers can detect an unsynced clock via synced().
int64_t nowEpochMs() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (int64_t)tv.tv_sec * 1000 + (int64_t)tv.tv_usec / 1000;
}

bool synced() {
    return g_synced;
}

}  // namespace TimeSync
