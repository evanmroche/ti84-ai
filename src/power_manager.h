#pragma once

// Power policy for the BLE relay (Mode A: stay connected).
//
// The transport owns the NimBLE objects; this module only decides *when*
// each policy applies, so it stays testable and free of NimBLE headers.
//
//   - Connection parameters: tight while a request is in flight, idle
//     (long interval + slave latency) once the link has been quiet for
//     kActiveIdleMs.
//   - Advertising: 20 ms for the first kAdvFastWindowMs after boot or
//     disconnect (so the phone finds us fast), then 417.5 ms.
//
// No light sleep yet: measure first, add later (per the BLE plan).

#include <Arduino.h>
#include <esp_sleep.h>
#include "ble_protocol.h"

namespace PowerManager {

struct ConnParams {
    uint16_t min;
    uint16_t max;
    uint16_t latency;
    uint16_t timeout;
};

// Time the link must stay quiet before dropping to idle params.
constexpr unsigned long kActiveIdleMs = 5000;

static unsigned long g_activityMs = 0;   // last notify/write/response time
static unsigned long g_bootMs = 0;       // start of the fast advertising window

void begin() {
    g_bootMs = millis();
    g_activityMs = g_bootMs;
}

// Called by the transport on every notify, write, and connect.
void noteActivity() {
    g_activityMs = millis();
}

// Called by the transport when the phone disconnects; restarts the fast
// advertising window so a reconnect is quick.
void onDisconnect() {
    g_bootMs = millis();
    g_activityMs = g_bootMs;
}

// True while the fast advertising window is open.
bool fastWindowOpen() {
    return (millis() - g_bootMs) < ble::kAdvFastWindowMs;
}

// True when the link has been quiet long enough to use idle params.
bool idleAllowed() {
    return (millis() - g_activityMs) >= kActiveIdleMs;
}

ConnParams idleParams() {
    return {ble::kConnIdleMin, ble::kConnIdleMax, ble::kConnIdleLatency, ble::kConnIdleTimeout};
}

ConnParams activeParams() {
    return {ble::kConnActiveMin, ble::kConnActiveMax, ble::kConnActiveLatency, ble::kConnActiveTimeout};
}

// Advertising interval in 0.625 ms units for the current window.
uint16_t advInterval() {
    return fastWindowOpen() ? ble::kAdvIntervalFast : ble::kAdvIntervalSlow;
}

// --- battery power policy ----------------------------------------------------
//
// The XIAO ESP32S3 Sense draws roughly 5 mA in light sleep (the camera LDOs
// stay powered and set the floor) versus roughly 30-40 mA awake at 240 MHz.
// These knobs trade responsiveness for current. Flip kLightSleepEnabled off
// if the board misbehaves asleep; the rest stands.

// CPU frequency in MHz. 80 MHz cuts active current. BLE, CBL2, and the
// camera XCLK (LEDC-driven) do not depend on the CPU clock.
constexpr uint32_t kCpuMhz = 80;

// Light-sleep between loop polls. The timer wake keeps the loop and the BLE
// stack responsive. Verified on the board: the heartbeat must stay ble=2
// for 30+ minutes of idle link.
//
// TEMPORARILY OFF: with it on, the board reset within ~8 s of boot (before
// the first heartbeat), twice in a row. Bisecting against kCpuMhz next.
constexpr bool kLightSleepEnabled = false;
constexpr unsigned long kLightSleepWakeMs = 20;

// True when the caller reports nothing in flight and the loop may sleep.
inline bool sleepAllowed(bool idle) {
    return kLightSleepEnabled && idle;
}

// Sleep until the next wake, then return. Falls back to delay() when light
// sleep is disabled. Loop task only.
inline void microSleep() {
    if (!kLightSleepEnabled) {
        delay(5);
        return;
    }
    esp_sleep_enable_timer_wakeup((uint64_t)kLightSleepWakeMs * 1000ULL);
    esp_light_sleep_start();
}

} // namespace PowerManager