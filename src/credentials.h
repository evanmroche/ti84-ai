#pragma once

// NVS-backed settings store. The WiFi config portal and debug AP are gone:
// runtime control goes through the calculator and the iOS relay app over
// BLE, and provisioning happens over the USB serial console (main.cpp).
// The WiFi SSID/password are no longer read; old boards keep them in NVS,
// harmless.

#include <Arduino.h>
#include <Preferences.h>
#include "config.h"

namespace Credentials {

static Preferences prefs;
static String savedAPIKey;
static String savedModel;
static uint8_t savedCameraProfile = CAM_PROFILE_DEFAULT;
static bool savedPhotoRecapEnabled = DEFAULT_PHOTO_RECAP_ENABLED;

void load() {
    prefs.begin(NVS_NAMESPACE, true);
    savedAPIKey = prefs.getString(NVS_KEY_APIKEY, "");
    savedModel = prefs.getString(NVS_KEY_MODEL, DEFAULT_MODEL);
    savedCameraProfile = normalizeCameraProfileValue(
        prefs.getUChar(NVS_KEY_CAMPROF, CAM_PROFILE_DEFAULT));
    savedPhotoRecapEnabled =
        prefs.getBool(NVS_KEY_PHOTORECAP, DEFAULT_PHOTO_RECAP_ENABLED);
    prefs.end();
    Serial.printf("Credentials loaded: apikey_len=%d model='%s' camprof=%u recap=%d\n",
                  (int)savedAPIKey.length(), savedModel.c_str(),
                  (unsigned)savedCameraProfile, (int)savedPhotoRecapEnabled);
}

void setApiKey(const String &value) {
    savedAPIKey = value;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.putString(NVS_KEY_APIKEY, value);
    prefs.end();
}

void setModel(const String &value) {
    savedModel = value;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.putString(NVS_KEY_MODEL, value);
    prefs.end();
}

void setCameraProfile(uint8_t profile) {
    savedCameraProfile = normalizeCameraProfileValue(profile);
    prefs.begin(NVS_NAMESPACE, false);
    prefs.putUChar(NVS_KEY_CAMPROF, savedCameraProfile);
    prefs.end();
}

void setPhotoRecapEnabled(bool on) {
    savedPhotoRecapEnabled = on;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.putBool(NVS_KEY_PHOTORECAP, on);
    prefs.end();
}

String getAPIKey() { return savedAPIKey; }
String getModel() {
    return savedModel.length() > 0 ? savedModel : String(DEFAULT_MODEL);
}
bool hasApiKey() { return savedAPIKey.length() > 0; }
uint8_t cameraQualityProfile() { return savedCameraProfile; }
bool photoRecapEnabled() { return savedPhotoRecapEnabled; }

}  // namespace Credentials