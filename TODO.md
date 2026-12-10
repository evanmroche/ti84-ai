# Next Steps

Working notes. Status: portal pass f02818b (fw 1.2.0). No WiFi AP and no
web UI. Provisioning runs over the serial console. All three build
environments pass. Native tests: 21 of 21. B tests from the Mac: 12 of
12. C tests on the real app: openrouter.ai is allowlisted, the text
prompt answered, RTC synced (rtt 141 ms), MTU 517, and the
disconnect/reconnect cycle stayed clean.

Board: the calculator's ESP32 is the keeper. It has PSRAM and queues
preset 2 (size 13, q=6). The "missing PSRAM" log came from a different
board, so the variant question is resolved. NVS carried the API key
(apikey_len=73) and camprof=2 (Sharp UXGA) from the old board.

## Done this pass

1. Serial console provisioning: key, model, camprof, recap, status,
   help. Values apply immediately, no reboot.
2. The calculator SETTINGS > CONFIGURE item is gone. program_data.h is
   regenerated. Reinstall with Send({1}).
3. B tests via tools/ble_central_test.py on the Mac: INFO handshake
   (proto=1, fw=1.2.0, maxMsg=4096), negotiated MTU 515 (the ESP32 side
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

## App-side asks (waiting on a copy of the iOS app)

1. Change provider/model and API key from the app. Two options. The app
   pushes key/model to the ESP32 over BLE, and the ESP32 keeps NVS as
   the source of truth. Or the app injects the Authorization header and
   the model per request, and the ESP32 envelope drops them. Decide
   with the app source in hand.
2. Save every photo on the phone. The relayed image is the downscaled
   snap-solve capture: at most about 2.5 KB of base64 to fit the
   4096 B request cap. Saving it gives a thumbnail. Full-resolution
   photos need a chunked photo message. The queue already streams
   multiple messages.

## Open board items

1. Confirm snap-solve end to end (TAKE PHOTO). Watch the Vision step
   lines and keep the envelope at or below 4096 B. The last capture
   window ended before the photo test. Rerun it.
2. Measure idle current with a power analyzer. Light sleep is off, the
   CPU runs at 80 MHz, and the AP is gone. The idle floor should sit
   well under the ~30-40 mA awake figure.
3. Leave the link idle 30+ minutes. The heartbeat must stay ble=2. The
   keeper board held on-time beats for ~12 min of uptime. Rerun for 30+.
4. Fill the power and latency table in BLE_RELAY.md. One data point
   exists: rtt 141 ms for a small text request.
5. Optional: solder a 2x 200k divider from BAT+ to A0. Then add battery
   voltage to the heartbeat.

## Open questions

- Device name. Keep "TI84-AI" or rename? The picker matches on the
  service UUID. The name is cosmetic.
- Relay speed at 80 MHz. Measure a 4 KB request round trip. Compare
  against 240 MHz if it feels slow.

## Later candidates

- Retry light sleep on a newer arduino core. The S3 entry/exit hang is
  tracked in esp-idf#19355. The reset-reason boot line confirms it.
- Tune kLightSleepWakeMs (20 ms) once light sleep works.
- Deep sleep for long calculator-off stretches. D0-D5 are RTC GPIOs.
- Raise the idle connection slave latency if iOS accepts it.
- Add a photo message so full-res photos reach the phone (see the
  app-side asks).