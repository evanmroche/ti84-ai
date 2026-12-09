#pragma once

// RTC sync from phone-supplied epoch seconds (replaces NTP in BLE mode).
//
// Any relay response carrying a "t" field greater than ble::kTimeMinEpoch
// updates the ESP32 RTC via settimeofday. The phone is the time source.

#include <Arduino.h>
#include <sys/time.h>

#include "ble_protocol.h"

namespace TimeSync {

// Apply epoch seconds to the RTC. Returns false when the value looks stale
// (below kTimeMinEpoch, i.e. before 11 Nov 2023).
bool applyEpoch(int64_t epochSeconds) {
    if (epochSeconds < ble::kTimeMinEpoch) {
        return false;
    }
    struct timeval tv;
    tv.tv_sec = (time_t)epochSeconds;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
    Serial.printf("[time] RTC set to epoch %lld\n", (long long)epochSeconds);
    return true;
}

// Current epoch seconds. Returns a 1970-based value until the first phone
// sync, so callers can detect an unsynced clock.
int64_t nowEpoch() {
    return (int64_t)time(nullptr);
}

} // namespace TimeSync
