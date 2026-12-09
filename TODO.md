# Next Steps

Working notes. Status: conformance pass cd61a21, then the battery pass on
top of it. All three build environments pass. Native tests: 21 of 21.

## C tests with the real app

The phone app is installed and holds the BLE link. Finish the run:

1. Set the OpenRouter API key. The board NVS is empty: `nvs_open` reports
   NOT_FOUND and `apikey_len=0`. Open the S9 Hotspot portal
   (http://192.168.4.1) and save the key, or use CONFIG on the
   calculator. Until then, prompts answer "No API key configured" and
   the WiFi AP stays up, which costs battery.
2. Add `openrouter.ai` to the phone allowlist. The list starts empty.
   Add `httpbin.org` too, for the guide's C tests.
3. Read the INFO characteristic. Confirm `proto` = 1 and `fw` = "1.1.0".
   Note the negotiated MTU. It reached 517 on the last connect.
4. On the calculator, run `prgmTIAI`. Unlock with 69420. Run `Send({1})`.
   Expect "CONNECTED".
5. Send a text prompt. Expect an answer. The serial log shows
   `[relay] sending`, `[time] RTC set`, and `[relay] done err=null`.
6. If OpenRouter is slow, watch the deferred path. The ESP32 resends the
   same id every 30 s with a fresh msgId.
7. Run snap-solve. Watch the `Vision step` lines. The envelope stays
   at or below 4096 bytes.
8. Disconnect the phone mid-test. Reconnect it. Confirm the fast
   advertising window and a clean reconnect.

## B tests with a test central

Use nRF Connect or a Python `bleak` script on the Mac:

1. Confirm the INFO handshake and the negotiated MTU.
2. Force MTU 23 if the central allows it. Confirm frames still reassemble.
3. Confirm advertising restarts at once after a disconnect.
4. Compare over-the-air bytes with the golden vectors in BLE_RELAY.md.

## Battery validation

The battery pass does four things. The CPU runs at 80 MHz. Light sleep is
implemented but disabled (the board resets ~6 s in; likely the ESP32-S3
light-sleep entry hang, esp-idf#19355). The camera deinits after 60 s
idle. Advertising stops 5 min after an unlink. The boot portal now starts
only when the API key is missing. Verify on the board:

1. Measure idle current with a power analyzer. Target with light sleep
   off: well under the ~30-40 mA awake figure, since the CPU is at
   80 MHz and the WiFi AP stays down once the key is set.
2. Read the boot line "Reset reason". With light sleep on it should say
   4 or 5 (WDT), which confirms the entry-hang diagnosis.
3. Leave the link idle 30+ minutes. The heartbeat must stay `ble=2`.
4. Run a text prompt and snap-solve. Confirm both finish inside the
   relay deadline at 80 MHz.
5. Fill the power and latency table in BLE_RELAY.md.
6. Optional: solder a 2x 200k divider from BAT+ to A0. Then add battery
   voltage to the heartbeat. The board has no battery ADC pin.

## Open questions

- Board variant. This boot detects PSRAM and queues the SXGA camera
  preset. An earlier build logged "missing PSRAM". Two boards exist, so
  the logs may come from different boards. Confirm which board is the
  keeper. It changes camera quality and heap headroom.
- Device name. Keep "TI84-AI" or rename to "ESP32 Relay"? The picker
  matches on the service UUID. The name is cosmetic.
- Heartbeat drift. About one heartbeat in ten prints 11 s late instead of
  10 s. Likely the app's INFO polling. Harmless, but confirm.
- Relay speed at 80 MHz. Measure a 4 KB request round trip. Compare
  against 240 MHz if it feels slow.

## Later candidates

- Retry light sleep on a newer arduino core. The S3 entry/exit hang is
  tracked in esp-idf#19355. The reset-reason boot line confirms it.
- Tune `kLightSleepWakeMs` (20 ms) once light sleep works. Longer wakes
  save more current but slow the calculator poll loop.
- Deep sleep for long calculator-off stretches. It needs a wake source.
  D0-D5 are RTC GPIOs.
- Raise the idle connection slave latency if iOS accepts it. That cuts
  radio wakes while the link idles.
- Revisit camera profiles if PSRAM is confirmed present.
- `Send({1})` to reinstall `prgmTIAI` is optional. program_data.h did not
  change.
