#!/usr/bin/env python3
"""
Flash or Wi-Fi OTA update Gadget3000 on M5Stack Tab5 (Scheme B: 1.5MB factory OTA stub + 14.3MB ota_0 app).

Usage:
  # One-time USB flash of bootloader + partition table + ota_stub (factory) + gadget3000 (ota_0):
  python3 tools/ota_flash.py --usb /dev/cu.usbmodem2201

  # Wi-Fi OTA update (after entering Settings -> About -> Wi-Fi OTA Update on Tab5):
  python3 tools/ota_flash.py --host 10.0.0.181
  python3 tools/ota_flash.py --host gadget3000.local
"""

import argparse
import os
import struct
import subprocess
import sys
import tempfile
import urllib.request
import urllib.error
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
APP_BIN = os.path.join(ROOT, "build", "gadget3000.bin")
STUB_BIN = os.path.join(ROOT, "ota_stub", "build", "ota_stub.bin")
BOOT_BIN = os.path.join(ROOT, "build", "bootloader", "bootloader.bin")
PT_BIN = os.path.join(ROOT, "build", "partition_table", "partition-table.bin")


def make_otadata_for_ota0():
    """Create an 8KB otadata image selecting ota_0 (seq=1, state=VALID)."""
    sector = bytearray(b"\xff" * 4096)
    seq = 1
    # esp_ota_select_entry_t: uint32 ota_seq, uint8 ota_label[20], uint32 ota_state, uint32 crc
    # ESP-IDF otadata CRC32 uses initial value 0xFFFFFFFF (equivalent to ~zlib.crc32(b, 0) & 0xFFFFFFFF)
    crc = zlib.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF
    # ESP_OTA_IMG_VALID = 0x00000002 (or 0xFFFFFFFF = NEW/UNDEFINED; 0x02 marks directly valid)
    entry = struct.pack("<I20sII", seq, b"\xff" * 20, 0x00000002, crc)
    sector[0:32] = entry
    return bytes(sector) + (b"\xff" * 4096)


def flash_usb(port, app_bin, stub_bin, app_only):
    for p, label in ((app_bin, "gadget3000.bin"), (BOOT_BIN, "bootloader.bin"), (PT_BIN, "partition-table.bin")):
        if not os.path.isfile(p):
            sys.exit(f"Missing {label}: {p} (run `idf.py build` first)")
    if not app_only and not os.path.isfile(stub_bin):
        sys.exit(f"Missing ota_stub.bin: {stub_bin} (build ota_stub first)")

    otadata_path = None
    try:
        cmd = [
            sys.executable, "-m", "esptool",
            "--chip", "esp32p4",
            "-p", port,
            "-b", "460800",
            "--before", "default_reset",
            "--after", "hard_reset",
            "write_flash",
            "--flash_mode", "dio",
            "--flash_size", "16MB",
            "--flash_freq", "80m",
        ]
        if not app_only:
            fd, otadata_path = tempfile.mkstemp(prefix="g3k_otadata_", suffix=".bin")
            os.write(fd, make_otadata_for_ota0())
            os.close(fd)
            cmd += [
                "0x2000", BOOT_BIN,
                "0x8000", PT_BIN,
                "0x29000", otadata_path,
                "0x30000", stub_bin,
                "0x1b0000", app_bin,
            ]
        else:
            cmd += ["0x1b0000", app_bin]

        print("[*] Running:", " ".join(cmd))
        r = subprocess.run(cmd)
        sys.exit(r.returncode)
    finally:
        if otadata_path and os.path.exists(otadata_path):
            os.unlink(otadata_path)


def flash_wifi(host, app_bin):
    if not os.path.isfile(app_bin):
        sys.exit(f"Missing firmware: {app_bin}")
    size = os.path.getsize(app_bin)
    url = f"http://{host}/ota"
    print(f"[*] Uploading {os.path.basename(app_bin)} ({size / 1048576:.2f} MB) -> {url}")

    with open(app_bin, "rb") as f:
        data = f.read()

    req = urllib.request.Request(
        url,
        data=data,
        method="POST",
        headers={
            "Content-Type": "application/octet-stream",
            "Content-Length": str(len(data)),
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=180) as resp:
            body = resp.read().decode("utf-8", errors="replace").strip()
            print(f"[+] HTTP {resp.status}: {body}")
    except urllib.error.HTTPError as e:
        body = e.read().decode("utf-8", errors="replace").strip()
        sys.exit(f"[!] HTTP {e.code}: {body}")
    except Exception as e:
        sys.exit(f"[!] Upload failed: {e}")


def main():
    ap = argparse.ArgumentParser(description="Gadget3000 USB & Wi-Fi OTA Flasher")
    ap.add_argument("--usb", help="USB serial port for initial/full flash (e.g. /dev/cu.usbmodem2201)")
    ap.add_argument("--app-only", action="store_true", help="With --usb, flash only ota_0 (gadget3000.bin)")
    ap.add_argument("--host", help="Tab5 IP or mDNS hostname for Wi-Fi OTA (e.g. 10.0.0.181 or gadget3000.local)")
    ap.add_argument("--bin", default=APP_BIN, help="Path to gadget3000.bin")
    ap.add_argument("--stub", default=STUB_BIN, help="Path to ota_stub.bin")
    args = ap.parse_args()

    if args.usb:
        flash_usb(args.usb, args.bin, args.stub, args.app_only)
    elif args.host:
        flash_wifi(args.host, args.bin)
    else:
        ap.print_help()
        sys.exit(1)


if __name__ == "__main__":
    main()
