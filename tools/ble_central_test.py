#!/usr/bin/env python3
"""B-suite: BLE test central for the TI-84 AI relay (TODO.md B tests).

Connects to the ESP32 as a test central (quit the phone app first, or use
--reset: the board stops advertising once a central links, and the phone
relinks ~0.1 s after every boot), verifies the INFO handshake, the
negotiated MTU, and the REQ notify subscription, then disconnects and
confirms advertising restarts.

Usage: uv run --with bleak python tools/ble_central_test.py [--reset]
       [--notify-secs N] [--rescan-secs N] [--expect-fw 1.1.0]
"""

import argparse
import asyncio
import json
import sys
import time

from bleak import BleakClient, BleakScanner


SERVICE = "cf6cfb03-e882-4440-b6ea-a5a58b3d6363"
REQ = "e05f9ea2-da51-4e06-91df-bd829e3cd62b"
RESP = "6b4821ba-0660-4685-8754-58209aa8b0d5"
INFO = "7d0f0cca-ef5c-4c18-b88e-14da94063abb"

results = {}


def check(name, ok, detail=""):
    results[name] = (ok, detail)
    print(f"  [{'PASS' if ok else 'FAIL'}] {name}" + (f" -- {detail}" if detail else ""))


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--notify-secs", type=float, default=10.0,
                    help="seconds to listen for REQ notifications after subscribing")
    ap.add_argument("--rescan-secs", type=float, default=12.0,
                    help="seconds to rescan after disconnect to see advertising restart")
    ap.add_argument("--reset", action="store_true",
                    help="reset the board over USB CDC first for a fresh "
                         "30 s fast-advertising window")
    ap.add_argument("--expect-fw", default="1.4.0",
                    help="firmware version the INFO characteristic should report")
    args = ap.parse_args()

    if args.reset:
        import glob

        import serial
        ports = sorted(glob.glob("/dev/cu.usbmodem*"))
        if ports:
            print(f"Resetting board via {ports[0]} (DTR/RTS) ...")
            s = serial.Serial(ports[0], 115200, timeout=0.5)
            s.dtr = False
            s.rts = True
            time.sleep(0.2)
            s.rts = False
            time.sleep(0.2)
            s.dtr = True
            s.close()
            time.sleep(6.0)  # boot + portal-free advertising start
        else:
            print("No /dev/cu.usbmodem* port; skipping reset.")

    print(f"Scanning for service {SERVICE} ...")
    dev = await BleakScanner.find_device_by_filter(
        lambda d, ad: SERVICE in [s.lower() for s in (ad.service_uuids or [])],
        timeout=25.0,
    )
    if dev is None:
        print("No device advertising the relay service. Is the phone app "
              "quit? Try --reset for a fresh advertising window.")
        return 1
    print(f"Found {dev.name or '(unnamed)'} at {dev.address} "
          f"(rssi={getattr(dev, 'rssi', '?')})")
    check("scan-finds-service-uuid", True, dev.name or "(unnamed)")

    client = BleakClient(dev)
    print("Connecting ...")
    await client.connect()
    mtu = getattr(client, "mtu_size", None)
    check("connect", True, f"mtu={mtu}")
    if mtu:
        # MTU 23 must work (chunk 17 B); larger is the happy path.
        check("mtu-reasonable", mtu >= 23, f"negotiated ATT MTU {mtu}")

    # B.1: INFO handshake.
    raw = await client.read_gatt_char(INFO)
    info = json.loads(raw.decode())
    print(f"  INFO = {info}")
    check("info-proto-eq-1", info.get("proto") == 1, f"proto={info.get('proto')}")
    check(f"info-fw-{args.expect_fw}", info.get("fw") == args.expect_fw,
          f"fw={info.get('fw')}")
    check("info-maxmsg-4096", info.get("maxMsg") == 4096, f"maxMsg={info.get('maxMsg')}")
    check("info-maxreq-32768", info.get("maxReq") == 32768,
          f"maxReq={info.get('maxReq')}")
    check("info-st-connected", info.get("st") in (1, 2), f"st={info.get('st')}")
    print(f"  heap={info.get('heap')} q={info.get('q')} sub={info.get('sub')}")

    # RESP characteristic must exist for the phone's writes.
    resp_ok = any(c.uuid.lower() == RESP
                  for s in client.services for c in s.characteristics)
    check("resp-char-present", resp_ok, RESP)

    # Subscribe to REQ notifications.
    notified = []

    def on_notify(_, data: bytearray):
        notified.append(bytes(data))
        print(f"  REQ notify ({len(data)} B): {data[:24].hex(' ')}")

    await client.start_notify(REQ, on_notify)
    info2 = json.loads((await client.read_gatt_char(INFO)).decode())
    check("sub-flag-after-enable", info2.get("sub") == 1, f"sub={info2.get('sub')}")
    check("st-2-with-notify", info2.get("st") == 2, f"st={info2.get('st')}")

    if args.notify_secs > 0:
        await asyncio.sleep(args.notify_secs)
    check("notifications-optional", True,
          f"{len(notified)} REQ frame(s) seen (0 is fine without a calculator prompt)")

    # B.3: advertising restarts at once after a disconnect.
    await client.stop_notify(REQ)
    await client.disconnect()
    print(f"Disconnected; rescanning {args.rescan_secs}s for advertising ...")
    dev2 = await BleakScanner.find_device_by_filter(
        lambda d, ad: SERVICE in [s.lower() for s in (ad.service_uuids or [])],
        timeout=args.rescan_secs,
    )
    check("adv-restarts-after-disconnect", dev2 is not None,
          (dev2.name or "(unnamed)") if dev2 else "not seen in window")

    failed = [n for n, (ok, _) in results.items() if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} checks passed"
          + (f"; failed: {', '.join(failed)}" if failed else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))