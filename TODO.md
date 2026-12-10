# Next Steps

Working notes. Status: photo pass (fw 1.3.0). The portal pass f02818b
removed the WiFi AP and web UI; provisioning runs over the serial
console. The app now overrides key/model per request and saves every
snap-solve photo to the phone. Firmware: all three build environments
pass, native tests 23 of 23. App: builds, tests 27 of 27 (iPhone 17 Pro
simulator).

Board: the calculator's ESP32 is the keeper. It has PSRAM and queues
preset 2 (size 13, q=6). The "missing PSRAM" log came from a different
board, so the variant question is resolved. NVS carried the API key
(apikey_len=73) and camprof=2 (Sharp UXGA) from the old board. The
board was unplugged at the end of this pass: reflash and rerun the C
tests.

## Done this pass

1. Serial console provisioning: key, model, camprof, recap, status,
   help. Values apply immediately, no reboot.
2. The calculator SETTINGS > CONFIGURE item is gone. program_data.h is
   regenerated. Reinstall with Send({1}).
3. B tests via tools/ble_central_test.py on the Mac: INFO handshake
   (proto=1, fw, maxMsg=4096), negotiated MTU 515 (the ESP32 side
   reports 517), RESP characteristic present, subscribe gives sub=1 and
   st=2, and advertising restarts at once after a disconnect. Forcing
   MTU 23 needs a central that can pin it. The native tests cover the
   MTU-23 codec rules.
4. C tests: Send({1}) reinstall, unlock 69420, CONNECT links at
   mtu=517, a mid-test disconnect reconnects clean, and the prompt
   relayed (env=2174 B). The first attempt answered err=not_allowed
   until openrouter.ai was allowlisted. The retry answered. [time] RTC
   set, rtt 141 ms.
5. Heartbeat drift question resolved: beats stamp on time. Late
   arrivals are USB CDC delivery batching, where two beats flush
   together. A one-off 1 s phase shift follows a blocked loop. Both
   effects are harmless.
6. PHOTO message path, both sides. The ESP32 captures at
   PHOTO_FRAMESIZE (SVGA q10) after the snap-solve answer and streams
   base64 chunks (3900 chars each) as PHOTO envelopes through the
   queue: one entry per chunk, a slot always reserved for requests,
   and photo-aware headSent() so a queued request keeps its own
   deadline. The app accumulates chunks by id (PhotoAccumulator),
   saves the JPEG to the photo library (PhotoSaver, add-only
   permission), and answers once. Tests: the test_photo_chunk native
   suite plus the app's PhotoAccumulator and RelayOverrides suites.
7. App-side OpenRouter overrides. Settings gained an "OpenRouter
   overrides" section: API key and model. When non-empty they replace
   the ESP32's stored Authorization header and body model per request
   (RelayOverrides). The ESP32's NVS values stay as the fallback and
   the serial-console path.

## Open board items

1. Reflash the keeper board (it was unplugged at the end of the pass):
   `pio run -e xiao_esp32s3 -t upload --upload-port /dev/cu.usbmodem*`.
2. Confirm snap-solve + photo end to end (TAKE PHOTO): watch the
   `Vision step` lines and the envelope at or below 4096 B, then the
   `[photo]` lines, and check the saved photo in the phone's library.
3. Measure idle current with a power analyzer. Light sleep is off, the
   CPU runs at 80 MHz, and the AP is gone. The idle floor should sit
   well under the ~30-40 mA awake figure.
4. Leave the link idle 30+ minutes. The heartbeat must stay ble=2. The
   keeper board held on-time beats for ~12 min of uptime. Rerun for 30+.
5. Fill the power and latency table in BLE_RELAY.md. One data point
   exists: rtt 141 ms for a small text request.
6. Optional: solder a 2x 200k divider from BAT+ to A0. Then add battery
   voltage to the heartbeat.

## Open questions

- Device name. Keep "TI84-AI" or rename? The picker matches on the
  service UUID. The name is cosmetic.
- Relay speed at 80 MHz. Measure a 4 KB request round trip. Compare
  against 240 MHz if it feels slow.
- Photo preset. SVGA q10 is the default (about 20-30 chunks). Raise
  PHOTO_FRAMESIZE if the phone copies look soft, or lower it if the
  BLE time hurts.

## Later candidates

- Retry light sleep on a newer arduino core. The S3 entry/exit hang is
  tracked in esp-idf#19355. The reset-reason boot line confirms it.
- Tune kLightSleepWakeMs (20 ms) once light sleep works.
- Deep sleep for long calculator-off stretches. D0-D5 are RTC GPIOs.
- Raise the idle connection slave latency if iOS accepts it.
- Push key/model from the app into ESP32 NVS (a CONF characteristic) so
  the serial console and the app share one source of truth.