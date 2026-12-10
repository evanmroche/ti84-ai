# Next Steps

Working notes. Status: bench-validated end to end (fw 1.4.3). The
cap-split pass raised the request cap to 32 KB (MTU-aware) and hardened
framing. fw 1.4.2 fixes the photo-queue bug (`pump()` drops completed
photo heads). fw 1.4.3 fixes the chunk-length bug: `chunkLen` was called
with the chunk count instead of the character count, so every chunk
after the first shipped an empty body. The full bench run now shows
`err=null status=200`, `[photo] sent (34 chunks)`, and on the phone
`complete: 99241B saved=true` - the photo lands in the library. All
three firmware environments build, and native tests pass 25 of 25.

Bench results (board on USB, phone linked, no calculator attached):
the camera is an OV3660 (pid 0x3660), not the OV5640 the README assumes.
The ladder adapts per scene: text pages walk UXGA -> SVGA (129 KB,
compresses poorly) -> VGA and land on VGA 640x480; other scenes fit
SVGA (20.8 KB b64) directly. Either way the model sees 16-25x the
pixels of the old QQVGA floor, and the phone saves the full SVGA copy.
The model's verdict on the bench scene: "no readable text, too dark,
blurry" - bytes are solved, optics (focus, light, distance) is the
next lever (phase D below).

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

## Photo sharpness plan (small text)

Diagnosis. The model never sees more than ~2.5 KB of base64 today: the
4096 B request cap forces the capture ladder down to QQVGA (160x120) or
96x96. Small text dies at that size. Two suspects: resolution (bytes)
and focus. The board has the fixed-focus camera module (no AF motor,
confirmed). A fixed-focus M12 lens is typically glued near 1 m to
infinity, so paper held at 20-40 cm can be soft regardless of bytes.

Methods compared:

| Method | Gain | Cost | Verdict |
|---|---|---|---|
| A. Split caps: request 32 KB, response 4 KB | 160x120 -> SVGA/VGA (4-5x linear) | Codec constant + budget math + ladder + tests, both repos | **Do first** |
| B. Chunked image reference (PHOTO-style stream + request references the id) | Unlimited; one capture serves model + phone save | New protocol flow, pairing, retry semantics | Stretch; only if A still binds |
| C. Ladder/quality tuning inside 4096 B | <= 1 step (~160x120) | Minutes | Superseded by A |
| D. Optics: AF OV5640 module swap, focus-distance test, exposure tuning | Fixes blur if focus is the culprit | ~$10 module + AF trigger code, or free (discipline) | Measure first |
| E. Model swap (OCR strength) via the app's model override | Real accuracy delta on the same pixels | Zero code (override shipped) | A/B test |
| F. Crop/ROI zoom | Doubles effective res on dense text | Detection or phone UI | Stretch |

Key facts behind A: the 256-fragment ceiling (uint8 fragIndex) caps a
message at 256 x (MTU-6) bytes; at MTU 517 that is ~130 KB, at 185 ~45
KB, at 23 ~4.3 KB. So the request cap rises to 32 KB and the send
budget becomes min(cap, 256 x chunk(MTU)) - overhead; MTU 23 degrades
gracefully to today's behavior. The ESP32's fixed buffers all serve the
RESPONSE direction (4 KB), so splitting the caps costs zero BSS: the
phone's reassembler is Data-based and the request queue copies into
heap vectors. Only transient heap churn rises (~3 x 32 KB during
snap-solve against ~258 KB free).

Phases:

1. A (the cap split + ladder) - CODE DONE, needs the board. frame_codec
   kMaxRequestBytes 32768 + maxRequestBytesForMtu() (256-fragment
   ceiling), MTU-aware vision budget, ladder configured preset -> SVGA
   q10 -> VGA q10 -> QVGA q12 -> QQVGA q10 -> QQVGA q20 -> 96x96 q20,
   INFO maxReq field, B-test check, native + app tests, docs. fw 1.4.0.
   The PHOTO path and its knobs stay as they are. On the board, expect
   the `Vision step` log to land on SVGA (~20 KB) at MTU >= 134.
2. D (measure, and likely the real culprit): log the sensor PID at
   camera init (OV2640/OV3660/OV5640 tells us the module), capture test
   pages at 20/40/60/100 cm, and check sharpness in the phone's saved
   copies (the PHOTO path already saves every capture). Fixed focus has
   one sweet spot. If the page sits outside it, the options in order of
   cost: hold at the sweet spot, a +diopter macro lens on the M12
   barrel (~$5), or the AF OV5640 module (~$10, same ribbon connector)
   plus a one-shot AF trigger before capture.
3. E (free): A/B the same photo across models via Settings > Model
   (deepseek-v4.1-flash is the default; OpenRouter's Nov 2026 OCR scan
   ranks claude-sonnet-5.5, gemini-3.8-flash and mistral-ocr above it).
   Tune AE for bright paper if pages come out dark.
4. B/F (stretch): chunked image reference for unlimited size, and a
   phone-side crop if dense text still fails at SVGA.

## Open board items

1. Reflash the keeper board (it was unplugged at the end of the pass):
   `pio run -e xiao_esp32s3 -t upload --upload-port /dev/cu.usbmodem*`.
2. Confirm snap-solve + photo end to end on the KEEPER board (in the
   calculator) with TAKE PHOTO. The bench board already ran it via the
   console `photo` command: PID logged (OV3660), ladder landed on VGA
   (SVGA q10 does NOT fit a text page: 129 KB b64), envelope 14 KB,
   photo streamed. On the keeper, expect the same, plus the calculator
   screen answer. Then check the saved photo in the phone's library and
   rerun the B tests (they now check INFO maxReq=32768).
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