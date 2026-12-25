#!/usr/bin/env python3
"""
Deploy Gadget3000 to M5Stack Tab5 running rGnng/Tab5Launcher (tab5-ui).

Every update:
  1. Enters Tab5Launcher (pauses countdown or hard-resets via esptool to enter Launcher)
  2. Lists partitions and deletes any existing `gadget3000` / `gadgets3000` partition
  3. Flashes `build/gadget3000.bin` via `flash firmware gadget3000 <size>` (or `--ip` HTTP :80)

Usage:
  python3 tools/deploy_tab5.py -p /dev/cu.usbmodem21101
  python3 tools/deploy_tab5.py --ip 192.168.1.50
"""

import argparse
import glob
import os
import re
import subprocess
import sys
import time
import urllib.request

DEFAULT_BIN = os.path.join(os.path.dirname(__file__), "..", "build", "gadget3000.bin")
APP_NAME = "gadget3000"
OLD_LABELS = {"gadget3000", "gadgets3000", "gadget_3000", "gadgets_3000"}
BOOT_BANNER = "Press the button to enter the Launcher!"
CHUNK_SIZE = 2048


def find_serial_port():
    for pattern in ("/dev/cu.usbmodem*", "/dev/cu.usbserial*", "/dev/ttyACM*", "/dev/ttyUSB*"):
        matches = sorted(glob.glob(pattern))
        if matches:
            return matches[0]
    return None


def reset_board(port):
    """Boot back into Tab5Launcher (factory) by clearing only otadata (verified from 0x8000)."""
    print(f"[*] Handing over {port} to Tab5Launcher (clearing otadata -> factory)...")
    pt_tmp = "/tmp/tab5_live_pt.bin"
    cmd_read = [sys.executable, "-m", "esptool", "--port", port, "--after", "no_reset",
                "read_flash", "0x8000", "0x1000", pt_tmp]
    otadata_off, otadata_sz = None, None
    for _ in range(10):
        r = subprocess.run(cmd_read, capture_output=True, text=True)
        if r.returncode == 0:
            break
        time.sleep(0.4)
    if os.path.isfile(pt_tmp):
        with open(pt_tmp, "rb") as fh:
            pt = fh.read()
        for off in range(0, len(pt), 32):
            ent = pt[off : off + 32]
            if len(ent) < 32 or ent[0:2] != b"\xAA\x50":
                break
            ptype, subtype = ent[2], ent[3]
            if ptype == 0x01 and subtype == 0x00:  # data / ota (otadata)
                otadata_off = int.from_bytes(ent[4:8], "little")
                otadata_sz = int.from_bytes(ent[8:12], "little")
                break

    if otadata_off is not None and otadata_sz:
        cmd = [sys.executable, "-m", "esptool", "--port", port, "--before", "no_reset",
               "--after", "hard_reset", "erase_region", hex(otadata_off), hex(otadata_sz)]
    else:
        cmd = [sys.executable, "-m", "esptool", "--port", port, "--after", "hard_reset", "run"]

    last = None
    for _ in range(15):
        try:
            subprocess.run(cmd, check=True, capture_output=True, text=True)
            return
        except subprocess.CalledProcessError as exc:
            last = exc
            time.sleep(0.5)
    if last:
        print(last.stdout)
        print(last.stderr)
    sys.exit(f"esptool failed to hand over to Tab5Launcher: {last}")


def open_serial(port, baud, attempts=40, delay=0.25):
    import serial
    last = None
    for _ in range(attempts):
        try:
            s = serial.Serial()
            s.port = port
            s.baudrate = baud
            s.timeout = 0.2
            s.dtr = False
            s.rts = False
            s.open()
            return s
        except serial.SerialException as exc:
            last = exc
            time.sleep(delay)
    sys.exit(f"Could not open {port}: {last}")


class LineReader:
    def __init__(self, ser, port, baud):
        self.ser = ser
        self.port = port
        self.baud = baud
        self.buf = b""

    def _reopen(self):
        try:
            self.ser.close()
        except Exception:
            pass
        self.ser = open_serial(self.port, self.baud)

    def wait_for_line(self, predicate, timeout=10.0, echo=True):
        import serial
        deadline = time.time() + timeout
        collected = []
        while True:
            while b"\n" in self.buf:
                raw, self.buf = self.buf.split(b"\n", 1)
                text = raw.decode(errors="replace").strip()
                if not text:
                    continue
                if echo:
                    print(f"    < {text}")
                collected.append(text)
                if predicate(text):
                    return text, collected
            if time.time() >= deadline:
                return None, collected
            try:
                chunk = self.ser.read(self.ser.in_waiting or 1)
            except (serial.SerialException, OSError):
                time.sleep(0.1)
                self._reopen()
                continue
            if chunk:
                self.buf += chunk

    def send_cmd(self, cmd):
        print(f"[>] {cmd}")
        self.ser.write((cmd + "\n").encode())
        self.ser.flush()


def deploy_http(ip, bin_path):
    base = f"http://{ip}"
    with open(bin_path, "rb") as f:
        data = f.read()

    print(f"[*] Pausing Tab5Launcher at {base}...")
    urllib.request.urlopen(urllib.request.Request(f"{base}/pause", method="POST"), timeout=5).read()

    fname = f"{APP_NAME}.bin"
    print(f"[*] Uploading {fname} ({len(data)} bytes) to /tab5app...")
    req = urllib.request.Request(f"{base}/files/{fname}", data=data, method="PUT")
    resp = urllib.request.urlopen(req, timeout=120).read().decode(errors="replace")
    print(f"    {resp.strip()}")

    print(f"[*] Installing {fname} and rebooting...")
    req = urllib.request.Request(f"{base}/install?name={fname}", method="POST")
    resp = urllib.request.urlopen(req, timeout=30).read().decode(errors="replace")
    print(f"[+] {resp.strip()}")


def enter_launcher(port, baud, no_reset=False):
    ser = open_serial(port, baud)
    reader = LineReader(ser, port, baud)

    # Check if already in Tab5Launcher console
    reader.send_cmd("status")
    hit, _ = reader.wait_for_line(
        lambda l: l.startswith("OK ") and ("countdown=" in l or "boot paused" in l),
        timeout=1.5,
        echo=True,
    )
    if hit:
        reader.send_cmd("pause")
        reader.wait_for_line(lambda l: l.startswith("OK") or l.startswith("ERR"), timeout=2.0)
        return reader

    if not no_reset:
        # Try clean Gadget3000 handover first, otherwise esptool hard_reset
        reader.send_cmd("launcher")
        hit, _ = reader.wait_for_line(
            lambda l: "returning to Tab5Launcher" in l or BOOT_BANNER in l or "Tab5Launcher" in l,
            timeout=2.0,
            echo=True,
        )
        if not hit:
            reader.ser.close()
            reset_board(port)
            reader = LineReader(open_serial(port, baud), port, baud)

    print("[*] Waiting for Tab5Launcher...")
    deadline = time.time() + 18.0
    in_launcher = False
    while time.time() < deadline:
        hit, _ = reader.wait_for_line(
            lambda l: (
                BOOT_BANNER in l
                or "Tab5Launcher" in l
                or "HTTP :80 ready" in l
                or (l.startswith("OK ") and ("countdown=" in l or "boot paused" in l))
            ),
            timeout=2.0,
            echo=True,
        )
        if hit:
            if BOOT_BANNER in hit:
                reader.send_cmd("nav SelPress")
                time.sleep(0.3)
            reader.send_cmd("pause")
            p_hit, _ = reader.wait_for_line(
                lambda l: l.startswith("OK") or l.startswith("ERR"), timeout=2.0, echo=True
            )
            if p_hit and p_hit.startswith("OK"):
                in_launcher = True
                break
        else:
            reader.send_cmd("pause")

    if not in_launcher:
        sys.exit("Could not enter Tab5Launcher console.")
    return reader


def deploy_serial(port, baud, bin_path, no_reset=False, via_sd=False, delete_only=False, extra_deletes=None, use_stream=False):
    with open(bin_path, "rb") as f:
        data = f.read()
    size = len(data)
    if not delete_only and (size < 256 or data[0] != 0xE9):
        sys.exit(f"Invalid ESP32 app image: {bin_path} (size={size})")

    reader = enter_launcher(port, baud, no_reset=no_reset)
    created_offset = None
    try:
        # 1. Inspect partitions and delete any old gadget3000 / gadgets3000 partitions
        reader.send_cmd("partitions")
        _, lines = reader.wait_for_line(lambda l: l.startswith("Flash size:"), timeout=5.0, echo=True)

        extra_set = {x.lower() for x in (extra_deletes or [])}
        to_delete = []
        for l in lines:
            m = re.match(r"^(\S+)\s+type=app\s+subtype=ota_", l)
            if m:
                label = m.group(1)
                if label.lower() in OLD_LABELS or "gadget" in label.lower() or label.lower() in extra_set:
                    to_delete.append(label)

        if to_delete:
            for label in to_delete:
                print(f"[*] Deleting old partition '{label}'...")
                reader.send_cmd(f"partition delete {label}")
                res, _ = reader.wait_for_line(
                    lambda l: l.startswith("OK") or l.startswith("ERR"), timeout=6.0, echo=True
                )
                if not res or res.startswith("ERR"):
                    sys.exit(f"Failed to delete partition '{label}': {res}")
        else:
            # Guard against dropped serial line during 'partitions' dump: always attempt delete
            print(f"[*] Ensuring any existing '{APP_NAME}' partition is removed...")
            reader.send_cmd(f"partition delete {APP_NAME}")
            reader.wait_for_line(
                lambda l: l.startswith("OK") or l.startswith("ERR"), timeout=4.0, echo=True
            )

        if delete_only:
            return

        if not use_stream and not via_sd:
            # Fast & 100% lossless: have Tab5Launcher allocate the OTA slot, then esptool write_flash
            aligned_size = ((size + 0xFFFF) // 0x10000) * 0x10000
            reader.send_cmd(f"partition create app ota {APP_NAME} 0x{aligned_size:X}")
            res, _ = reader.wait_for_line(
                lambda l: l.startswith("OK") or l.startswith("ERR"), timeout=6.0, echo=True
            )
            if not res or res.startswith("ERR"):
                sys.exit(f"Failed to create partition: {res}")
            m = re.search(r"offset=(0x[0-9A-Fa-f]+)", res)
            if not m:
                sys.exit(f"Could not parse offset from: {res}")
            created_offset = int(m.group(1), 16)
        else:
            # 2. Stream fresh Gadget3000 app image over serial
            if via_sd:
                fname = f"{APP_NAME}.bin"
                reader.send_cmd(f"tab5app put {fname} {size}")
            else:
                reader.send_cmd(f"flash firmware {APP_NAME} {size}")

            ready, _ = reader.wait_for_line(
                lambda l: l.startswith("READY") or l.startswith("ERR"), timeout=15.0, echo=True
            )
            if not ready or ready.startswith("ERR"):
                sys.exit(f"Device rejected flash request: {ready}")

            print(f"[*] Streaming {size} bytes (2048B ACK, 256B paced sub-writes)...")
            sent = 0
            acked = 0
            last_log = time.time()
            while acked < size:
                if sent == acked:
                    chunk = data[sent : sent + CHUNK_SIZE]
                    for off in range(0, len(chunk), 256):
                        reader.ser.write(chunk[off : off + 256])
                        reader.ser.flush()
                        time.sleep(0.002)
                    sent += len(chunk)

                ack, _ = reader.wait_for_line(
                    lambda l: l.startswith("ACK") or l.startswith("ERR"), timeout=15.0, echo=False
                )
                if not ack or ack.startswith("ERR"):
                    sys.exit(f"Transfer error at acked={acked} sent={sent}/{size}: {ack}")
                try:
                    acked = int(ack.split(None, 1)[1].split("/", 1)[0])
                except (IndexError, ValueError):
                    sys.exit(f"Malformed ACK from device: {ack}")

                if time.time() - last_log >= 2.0 or acked >= size:
                    pct = (acked * 100) // size
                    print(f"    {acked}/{size} bytes ({pct}%)")
                    last_log = time.time()

            res, _ = reader.wait_for_line(
                lambda l: l.startswith("OK") or l.startswith("ERR"), timeout=60.0, echo=True
            )
            if not res or res.startswith("ERR"):
                sys.exit(f"Flash failed: {res}")

            if via_sd:
                reader.send_cmd(f"tab5app install {APP_NAME}.bin")
                res, _ = reader.wait_for_line(
                    lambda l: l.startswith("OK") or l.startswith("ERR"), timeout=15.0, echo=True
                )
                if not res or res.startswith("ERR"):
                    sys.exit(f"Install failed: {res}")

            print("[+] Gadget3000 deployed! Device is rebooting into Gadget3000.")
            return
    finally:
        try:
            reader.ser.close()
        except Exception:
            pass

    if created_offset is not None:
        print(f"[*] Flashing {bin_path} ({size} bytes) to 0x{created_offset:06X} via esptool...")
        cmd = [
            sys.executable, "-m", "esptool",
            "--chip", "esp32p4",
            "--port", port,
            "-b", "460800",
            "--after", "no_reset",
            "write_flash",
            "--flash_mode", "dio",
            "--flash_freq", "80m",
            "--flash_size", "16MB",
            hex(created_offset),
            bin_path,
        ]
        subprocess.run(cmd, check=True)

        # Switch otadata to boot our newly created OTA slot immediately
        idf_path = os.environ.get("IDF_PATH", os.path.expanduser("~/esp/esp-idf-5.5.6"))
        otatool = os.path.join(idf_path, "components", "app_update", "otatool.py")
        if os.path.isfile(otatool):
            print(f"[*] Selecting '{APP_NAME}' as active boot partition...")
            env = os.environ.copy()
            env["IDF_PATH"] = idf_path
            pt_dir = os.path.join(idf_path, "components", "partition_table")
            env["PYTHONPATH"] = pt_dir + (":" + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")
            subprocess.run(
                [sys.executable, otatool, "--port", port, "switch_ota_partition", "--name", APP_NAME],
                check=True,
                env=env,
            )
            subprocess.run(
                [sys.executable, "-m", "esptool", "--port", port, "--after", "hard_reset", "run"],
                check=True,
            )
        else:
            subprocess.run(
                [sys.executable, "-m", "esptool", "--port", port, "--after", "hard_reset", "run"],
                check=True,
            )
        print(f"[+] Gadget3000 deployed to 0x{created_offset:06X} and booting!")


def main():
    p = argparse.ArgumentParser(description="Deploy Gadget3000 to M5Stack Tab5 via Tab5Launcher")
    p.add_argument("-f", "--file", default=DEFAULT_BIN, help="Path to build/gadget3000.bin")
    p.add_argument("-p", "--port", default=None, help="Serial port (auto-detected if omitted)")
    p.add_argument("-b", "--baud", type=int, default=115200, help="Serial baud rate")
    p.add_argument("--ip", default=None, help="Tab5Launcher IP address (HTTP :80 deploy)")
    p.add_argument("--no-reset", action="store_true", help="Do not reset board via esptool")
    p.add_argument("--via-sd", action="store_true", help="Upload to /tab5app on SD then install")
    p.add_argument("--delete-only", action="store_true", help="Only delete matching partitions")
    p.add_argument("--delete", action="append", default=[], help="Additional partition label(s) to delete")
    args = p.parse_args()

    bin_path = os.path.abspath(args.file)
    if not args.delete_only and not os.path.isfile(bin_path):
        sys.exit(f"Binary not found: {bin_path}")

    if args.ip:
        deploy_http(args.ip, bin_path)
    else:
        port = args.port or find_serial_port()
        if not port:
            sys.exit("No USB serial port found.")
        deploy_serial(port, args.baud, bin_path, no_reset=args.no_reset, via_sd=args.via_sd,
                      delete_only=args.delete_only, extra_deletes=args.delete)


if __name__ == "__main__":
    main()
