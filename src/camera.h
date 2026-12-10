#pragma once

#include <Arduino.h>
#include "esp_camera.h"
#include "mbedtls/base64.h"
#include "camera_pins.h"
#include "config.h"

namespace Camera {

static bool initialized = false;
static unsigned long lastCaptureMs = 0;
static framesize_t configuredFrameSize = CAM_FRAMESIZE;
static int configuredJpegQuality = CAM_JPEG_QUALITY;
static uint8_t configuredProfile = CAM_PROFILE_DEFAULT;

// Deinit the camera after this much idle. PWDN is not wired on the XIAO
// Sense, so sleep means a full deinit. The next capture re-inits (about
// 0.5 s) and re-applies the configured preset.
constexpr unsigned long kCameraSleepMs = 60000;

static uint8_t *allocBuffer(size_t len) {
    uint8_t *buffer = static_cast<uint8_t *>(ps_malloc(len));
    return buffer ? buffer : static_cast<uint8_t *>(malloc(len));
}

static uint8_t resolveQualityProfile(uint8_t profile, framesize_t *frameSize, int *jpegQuality) {
    switch (normalizeCameraProfileValue(profile)) {
        case CAM_PROFILE_LOW:
            *frameSize = FRAMESIZE_VGA;
            *jpegQuality = 10;
            return CAM_PROFILE_LOW;
        case CAM_PROFILE_HIGH:
            *frameSize = FRAMESIZE_UXGA;
            *jpegQuality = 6;
            return CAM_PROFILE_HIGH;
        case CAM_PROFILE_BALANCED:
        default:
            *frameSize = CAM_FRAMESIZE;
            *jpegQuality = CAM_JPEG_QUALITY;
            return CAM_PROFILE_BALANCED;
    }
}

// Sensor name by product ID. Tells us which module is mounted. Note:
// pid 0x5640 covers BOTH the fixed-focus camera that ships with the Sense
// board and the AF module; the pid does not reveal the VCM motor.
inline const char *sensorName(uint32_t pid) {
    switch (pid) {
        case 0x5640: return "OV5640";
        case 0x3660: return "OV3660";
        case 0x2640: return "OV2640";
        case 0x3640: return "OV3640";
        case 0x7670: return "OV7670";
        case 0x9281: return "OV9281";
        case 0x5645: return "OV5645";
        default: return "unknown";
    }
}

bool init() {
    if (initialized) return true;

    camera_config_t config;
    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer   = LEDC_TIMER_0;
    config.pin_d0       = Y2_GPIO_NUM;
    config.pin_d1       = Y3_GPIO_NUM;
    config.pin_d2       = Y4_GPIO_NUM;
    config.pin_d3       = Y5_GPIO_NUM;
    config.pin_d4       = Y6_GPIO_NUM;
    config.pin_d5       = Y7_GPIO_NUM;
    config.pin_d6       = Y8_GPIO_NUM;
    config.pin_d7       = Y9_GPIO_NUM;
    config.pin_xclk     = XCLK_GPIO_NUM;
    config.pin_pclk     = PCLK_GPIO_NUM;
    config.pin_vsync    = VSYNC_GPIO_NUM;
    config.pin_href     = HREF_GPIO_NUM;
    config.pin_sccb_sda = SIOD_GPIO_NUM;
    config.pin_sccb_scl = SIOC_GPIO_NUM;
    config.pin_pwdn     = PWDN_GPIO_NUM;
    config.pin_reset    = RESET_GPIO_NUM;
    config.xclk_freq_hz = CAM_XCLK_FREQ;
    config.pixel_format = PIXFORMAT_JPEG;
    config.grab_mode    = CAMERA_GRAB_LATEST;

    if (psramFound()) {
        config.frame_size   = configuredFrameSize;
        config.jpeg_quality = configuredJpegQuality;
        config.fb_count     = 2;
        config.fb_location  = CAMERA_FB_IN_PSRAM;
    } else {
        config.frame_size   = FRAMESIZE_QVGA;
        config.jpeg_quality = 15;
        config.fb_count     = 1;
        config.fb_location  = CAMERA_FB_IN_DRAM;
    }

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        Serial.printf("Camera init failed: 0x%x\n", err);
        return false;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        Serial.printf("Camera sensor: %s pid=0x%04x\n",
                      sensorName(s->id.PID), (unsigned)s->id.PID);
        s->set_vflip(s, 1);
        s->set_hmirror(s, 0);

        s->set_brightness(s, 1);
        s->set_contrast(s, 1);
        s->set_saturation(s, 0);
        s->set_whitebal(s, 1);
        s->set_awb_gain(s, 1);
        s->set_wb_mode(s, 0);
        s->set_exposure_ctrl(s, 1);
        s->set_aec2(s, 1);
        s->set_ae_level(s, 1);
        s->set_gain_ctrl(s, 1);
        s->set_agc_gain(s, 0);
        s->set_gainceiling(s, (gainceiling_t)6);
        s->set_bpc(s, 1);
        s->set_wpc(s, 1);
        s->set_lenc(s, 1);
        s->set_raw_gma(s, 1);
    }

    initialized = true;
    Serial.println("Camera initialized (vflip enabled, hmirror disabled)");
    return true;
}

bool applyQualityProfile(uint8_t profile) {
    framesize_t frameSize = CAM_FRAMESIZE;
    int jpegQuality = CAM_JPEG_QUALITY;
    const uint8_t resolvedProfile = resolveQualityProfile(profile, &frameSize, &jpegQuality);

    if (!psramFound()) {
        configuredFrameSize = FRAMESIZE_QVGA;
        configuredJpegQuality = 15;
        configuredProfile = CAM_PROFILE_LOW;
        Serial.println("Camera quality preset limited by missing PSRAM");
        return true;
    }

    configuredProfile = resolvedProfile;
    configuredFrameSize = frameSize;
    configuredJpegQuality = jpegQuality;

    if (!initialized) {
        Serial.printf("Queued camera preset %u (%d, q=%d)\n",
                      configuredProfile,
                      static_cast<int>(configuredFrameSize),
                      configuredJpegQuality);
        return true;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (!s) {
        Serial.println("Camera sensor unavailable for preset apply");
        return false;
    }

    if (s->set_framesize(s, configuredFrameSize) != 0) {
        Serial.println("Camera set_framesize failed");
        return false;
    }
    if (s->set_quality(s, configuredJpegQuality) != 0) {
        Serial.println("Camera set_quality failed");
        return false;
    }

    Serial.printf("Applied camera preset %u (%d, q=%d)\n",
                  configuredProfile,
                  static_cast<int>(configuredFrameSize),
                  configuredJpegQuality);
    return true;
}

camera_fb_t* capture() {
    if (!initialized && !init()) return nullptr;

    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) esp_camera_fb_return(fb);

    fb = esp_camera_fb_get();
    if (!fb) {
        Serial.println("Camera capture failed");
        return nullptr;
    }
    lastCaptureMs = millis();
    Serial.printf("Captured %u bytes JPEG (%dx%d)\n", fb->len, fb->width, fb->height);
    return fb;
}

String captureBase64() {
    camera_fb_t *fb = capture();
    if (!fb) return "";

    size_t olen = 0;
    mbedtls_base64_encode(NULL, 0, &olen, fb->buf, fb->len);

    uint8_t *b64buf = allocBuffer(olen + 1);
    if (!b64buf) {
        Serial.println("Base64 malloc failed");
        esp_camera_fb_return(fb);
        return "";
    }

    mbedtls_base64_encode(b64buf, olen + 1, &olen, fb->buf, fb->len);
    b64buf[olen] = '\0';
    esp_camera_fb_return(fb);

    String result((char *)b64buf);
    free(b64buf);

    Serial.printf("Base64 encoded: %u bytes\n", result.length());
    return result;
}

// Capture until the base64 fits maxB64Bytes. The request cap is MTU-aware
// (frame::maxRequestBytesForMtu): 32 KB on a healthy link, ~4 KB forced to
// MTU 23. Walk the sensor down (configured preset -> SVGA -> VGA -> QVGA ->
// QQVGA -> 96x96, compressing harder at each step) and return the largest
// capture that fits. Returns "" when every step fails or none fits. The
// sensor is restored to the configured preset afterwards so later debug
// previews keep full quality.
String captureBase64Fit(size_t maxB64Bytes) {
    if (!initialized && !init()) return "";

    struct Step {
        framesize_t size;
        int quality;
    };
    // Text-first ladder: the first capture that fits the budget wins.
    // Typical document sizes at these qualities (content-dependent, from
    // ESP32-CAM benchmarks): SVGA q10 ~20 KB, VGA q10 ~10 KB, QVGA q12
    // ~4-5 KB, QQVGA q10 ~2.5-3 KB. With the 32 KB request cap, documents
    // usually land on SVGA (800x600); a forced MTU-23 link shrinks the
    // budget to ~4 KB and lands on QQVGA as before.
    static const Step kSteps[] = {
        {configuredFrameSize, configuredJpegQuality},  // best when it fits
        {FRAMESIZE_SVGA, 10},    // 800x600 - the usual landing spot
        {FRAMESIZE_VGA, 10},     // 640x480
        {FRAMESIZE_QVGA, 12},    // 320x240
        {FRAMESIZE_QQVGA, 10},   // 160x120 - the old floor
        {FRAMESIZE_QQVGA, 20},
        {FRAMESIZE_96X96, 20},
    };
    constexpr size_t kStepCount = sizeof(kSteps) / sizeof(kSteps[0]);

    sensor_t *s = esp_camera_sensor_get();
    String result;
    for (size_t i = 0; i < kStepCount; i++) {
        if (s) {
            s->set_framesize(s, kSteps[i].size);
            s->set_quality(s, kSteps[i].quality);
        }
        String b64 = captureBase64();
        Serial.printf("Vision step %u: %u b64 chars (budget %u)\n",
                      (unsigned)i, (unsigned)b64.length(), (unsigned)maxB64Bytes);
        if (b64.length() > 0 && b64.length() <= maxB64Bytes) {
            result = b64;
            break;
        }
    }

    if (s) {
        s->set_framesize(s, configuredFrameSize);
        s->set_quality(s, configuredJpegQuality);
    }
    return result;
}

// One capture at an explicit sensor size and quality, base64-encoded, then
// the configured preset is restored. Used for the phone's full-resolution
// photo copy, which does not follow the model's downscaled budget. Returns
// "" on failure. The capture counts as camera activity for the idle sleep.
String captureBase64At(framesize_t size, int quality) {
    if (!initialized && !init()) return "";

    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        s->set_framesize(s, size);
        s->set_quality(s, quality);
    }
    String b64 = captureBase64();
    if (s) {
        s->set_framesize(s, configuredFrameSize);
        s->set_quality(s, configuredJpegQuality);
    }
    return b64;
}

// Sleep the camera: full deinit. Frees the frame buffers and stops XCLK.
// Loop task only.
void sleep() {
    if (!initialized) return;
    if (esp_camera_deinit() == ESP_OK) {
        initialized = false;
        Serial.println("Camera deinit (idle sleep)");
    }
}

// Deinit after kCameraSleepMs without a capture. Loop task only.
void sleepIfIdle(unsigned long nowMs) {
    if (!initialized) return;
    if (nowMs - lastCaptureMs > kCameraSleepMs) sleep();
}

}  // namespace Camera
