#!/usr/bin/env python3
"""
Deploy Gadget3000 to M5Stack Tab5 running rGnng/Tab5Launcher (tab5-ui).

Default serial flow (100% software reset, zero esptool hard-resets -> avoids SD card latching):
  1. Cleanly reboot into Tab5Launcher (`launcher` command) and pause auto-boot
  2. Upload `build/gadget3000.bin` to SD card `/tab5app/gadget3000.bin` (`tab5app put`)
  3. Inspect partitions and delete any old `gadget3000` / `gadgets3000` partition
  4. Flash from SD & auto-launch (`tab5app install gadget3000.bin`)

Usage:
  python3 tools/deploy_tab5.py -p /dev/cu.usbmodem2201
  python3 tools/deploy_tab5.py --ip 10.0.0.181
  python3 tools/deploy_tab5.py -p /dev/cu.usbmodem2201 --esptool   # recovery fallback
"""

import argparse
import binascii
import glob
import os
import re
import struct
import subprocess
import sys
import tempfile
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


def enter_launcher(port, baud, no_reset=False, allow_esptool_reset=False):
    ser = open_serial(port, baud)
    reader = LineReader(ser, port, baud)

    def is_launcher_status(l):
        return l.startswith("OK ") and ("countdown=" in l or "boot paused" in l)

    def is_launcher_ready(l):
        return (
            BOOT_BANNER in l
            or "Tab5Launcher home ready" in l
            or "Tab5Launcher auto-boot" in l
            or "Tab5Launcher HTTP :80 ready" in l
            or is_launcher_status(l)
        )

    def send_pause_and_confirm():
        reader.send_cmd("pause")
        p_hit, _ = reader.wait_for_line(
            lambda l: l == "OK boot paused" or l.startswith("OK boot paused"),
            timeout=2.5,
            echo=True,
        )
        return p_hit is not None

    # 1. Check if already in Tab5Launcher console (or if Gadget3000 is mid-boot)
    reader.send_cmd("status")
    hit, lines = reader.wait_for_line(
        lambda l: is_launcher_status(l) or "Starting Gadget3000" in l or "ESP-ROM:" in l,
        timeout=1.5,
        echo=True,
    )
    if hit and is_launcher_status(hit):
        send_pause_and_confirm()
        return reader

    if not no_reset:
        # If opening the port caused a boot, wait for Gadget3000 to finish init (so stdin listener is up)
        if hit and ("Starting Gadget3000" in hit or "ESP-ROM:" in hit):
            print("[*] Waiting for Gadget3000 console to become ready...")
            boot_line, _ = reader.wait_for_line(
                lambda l: "Gadget3000 ready" in l or "hal_usb: TinyUSB Host initialized" in l or is_launcher_ready(l),
                timeout=12.0,
                echo=True,
            )
            if boot_line and is_launcher_ready(boot_line):
                if send_pause_and_confirm():
                    return reader

        # 2. Clean software handover from Gadget3000 -> Tab5Launcher (unmounts SD cleanly before restart).
        handed_over = False
        for _ in range(5):
            reader.send_cmd("launcher")
            hit, _ = reader.wait_for_line(
                lambda l: (
                    "returning to Tab5Launcher" in l
                    or "Returning to Tab5Launcher" in l
                    or is_launcher_ready(l)
                ),
                timeout=2.2,
                echo=True,
            )
            if hit:
                handed_over = True
                if is_launcher_ready(hit):
                    if send_pause_and_confirm():
                        return reader
                break
            reader.send_cmd("status")
            st_hit, _ = reader.wait_for_line(is_launcher_status, timeout=0.8, echo=True)
            if st_hit:
                if send_pause_and_confirm():
                    return reader

        if not handed_over:
            if allow_esptool_reset:
                reader.ser.close()
                reset_board(port)
                reader = LineReader(open_serial(port, baud), port, baud)
            else:
                reader.ser.close()
                sys.exit(
                    "Device did not respond to clean 'launcher' handover. "
                    "Re-run with --esptool if recovering from a crash/hang."
                )

    print("[*] Waiting for Tab5Launcher...")
    deadline = time.time() + 25.0
    in_launcher = False
    saw_usb_ready = False
    while time.time() < deadline:
        hit, collected = reader.wait_for_line(is_launcher_ready, timeout=2.0, echo=True)
        if any("USB keyboard ready" in l for l in collected):
            saw_usb_ready = True
        if hit:
            if BOOT_BANNER in hit:
                reader.send_cmd("nav SelPress")
                time.sleep(0.3)
            if send_pause_and_confirm():
                in_launcher = True
                break
        else:
            if send_pause_and_confirm():
                in_launcher = True
                break

    if not in_launcher:
        sys.exit("Could not enter Tab5Launcher console.")

    # Let Tab5Launcher finish printing startup logs ("Tab5Launcher USB keyboard ready")
    # so background console prints never interleave with binary upload ACK lines.
    if not saw_usb_ready:
        reader.wait_for_line(lambda l: "USB keyboard ready" in l, timeout=2.0, echo=True)
        time.sleep(0.25)
    return reader


def _delete_old_partitions(reader, extra_deletes=None):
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


def _stream_chunks(reader, data, expect_ok_prefix=None):
    """Stream binary payload using strict 1-chunk (2048B) in-flight window.

    Keeps in-flight data <= 2048B (well inside Tab5Launcher's 8192B RX ring buffer)
    so zero RX bytes are ever dropped, while tolerating ESP32-P4 HWCDC non-blocking
    TX occasionally truncating an ACK line (nudges next chunk before the 5s timeout).
    Returns the final OK line if received during streaming, else None.
    """
    size = len(data)
    print(f"[*] Streaming {size} bytes (2048B ACK window)...")
    old_timeout = reader.ser.timeout
    reader.ser.timeout = 0.05
    try:
        sent = 0
        acked = 0
        t0 = time.time()
        last_rx = t0
        last_log = t0
        ok_line = None
        nudges = 0

        def drain_rx():
            nonlocal acked, last_rx, ok_line
            chunk = reader.ser.read(reader.ser.in_waiting or 1)
            if not chunk:
                return
            reader.buf += chunk
            while b"\n" in reader.buf:
                raw, reader.buf = reader.buf.split(b"\n", 1)
                l = raw.decode(errors="replace").strip()
                if not l:
                    continue
                if "ERR " in l or l.startswith("ERR"):
                    sys.exit(f"Transfer error at acked={acked} sent={sent}/{size}: {l}")
                if expect_ok_prefix:
                    m_ok = re.search(rf"OK\s+{re.escape(expect_ok_prefix)}\S*\s+(\d+)", l)
                    if m_ok:
                        ok_line = l
                        acked = int(m_ok.group(1))
                        last_rx = time.time()
                        continue
                elif l.startswith("OK"):
                    ok_line = l
                    last_rx = time.time()
                    continue
                m = re.search(r"ACK (\d+)/(\d+)", l)
                if m:
                    val = int(m.group(1))
                    if val > acked:
                        acked = val
                    last_rx = time.time()

        while ok_line is None and acked < size:
            if sent < size and (sent - acked) < CHUNK_SIZE:
                chunk = data[sent : sent + CHUNK_SIZE]
                reader.ser.write(chunk)
                sent += len(chunk)
                last_rx = time.time()

            drain_rx()
            if ok_line is not None:
                break

            now = time.time()
            # If Tab5 HWCDC TX truncated an ACK line (partial 'A...' in buf, or silent > 1.5s),
            # nudge next chunk well before Tab5Launcher's 5s Serial.readBytes timeout.
            wait_thresh = 0.15 if reader.buf.strip().startswith(b"A") else 1.5
            if sent < size and (now - last_rx) >= wait_thresh:
                nudges += 1
                acked = sent
                last_rx = now
            elif sent >= size and (now - last_rx) >= 15.0:
                sys.exit(
                    f"Timed out waiting for final ACK/OK at sent={sent} acked={acked}/{size} "
                    f"(tail={reader.buf!r})"
                )

            if now - last_log >= 2.0 or acked >= size:
                pct = min(100, (acked * 100) // size)
                kbps = (acked / 1024.0) / max(0.1, now - t0)
                print(f"    {acked}/{size} bytes ({pct}%, {kbps:.1f} KB/s)")
                last_log = now

        if ok_line is None:
            res, _ = reader.wait_for_line(
                lambda l: (
                    (expect_ok_prefix and re.search(rf"OK\s+{re.escape(expect_ok_prefix)}\S*\s+(\d+)", l))
                    or l.startswith("OK")
                    or "ERR " in l
                    or l.startswith("ERR")
                ),
                timeout=30.0,
                echo=True,
            )
            if not res or "ERR" in res:
                sys.exit(f"Upload/flash did not finish cleanly: {res}")
            ok_line = res
        else:
            print(f"    < {ok_line}")

        dt = time.time() - t0
        kbps = (size / 1024.0) / max(0.1, dt)
        print(f"    Done in {dt:.1f}s ({kbps:.1f} KB/s, ack-nudges={nudges})")
        return ok_line
    finally:
        reader.ser.timeout = old_timeout


def deploy_serial(port, baud, bin_path, no_reset=False, via_sd=True, delete_only=False,
                  extra_deletes=None, use_stream=False, use_esptool=False):
    with open(bin_path, "rb") as f:
        data = f.read()
    size = len(data)
    if not delete_only and (size < 256 or data[0] != 0xE9):
        sys.exit(f"Invalid ESP32 app image: {bin_path} (size={size})")

    reader = enter_launcher(port, baud, no_reset=no_reset, allow_esptool_reset=use_esptool)
    created_offset = None
    try:
        if delete_only:
            _delete_old_partitions(reader, extra_deletes=extra_deletes)
            return

        if via_sd and not use_esptool and not use_stream:
            # 1. Upload firmware to SD card FIRST (safe: old flash partition remains intact if transfer fails)
            fname = f"{APP_NAME}.bin"
            print(f"[*] Uploading {fname} ({size} bytes) to SD /tab5app...")
            reader.send_cmd(f"tab5app put {fname} {size}")
            ready, _ = reader.wait_for_line(
                lambda l: l.startswith("READY") or l.startswith("ERR"), timeout=15.0, echo=True
            )
            if not ready or ready.startswith("ERR"):
                sys.exit(f"Device rejected SD upload: {ready}")

            _stream_chunks(reader, data, expect_ok_prefix="/tab5app/")

            # 2. Delete old gadget3000 / gadgets3000 partition(s)
            _delete_old_partitions(reader, extra_deletes=extra_deletes)

            # 3. Flash from SD & auto-launch (Tab5Launcher writes partition, sets boot, reboots into app)
            print(f"[*] Installing /tab5app/{fname} to flash and launching...")
            reader.send_cmd(f"tab5app install {fname}")
            res, _ = reader.wait_for_line(
                lambda l: l.startswith("OK") or l.startswith("ERR"), timeout=15.0, echo=True
            )
            if not res or res.startswith("ERR"):
                sys.exit(f"Install failed: {res}")

            # 4. Wait for Tab5Launcher to finish flashing from SD and launch Gadget3000
            print("[*] Waiting for flash & reboot into Gadget3000...")
            boot_hit, _ = reader.wait_for_line(
                lambda l: "Starting Gadget3000" in l or "Gadget3000 ready" in l,
                timeout=60.0,
                echo=True,
            )
            if boot_hit:
                # Watch a few more seconds to confirm SD card mounted cleanly
                reader.wait_for_line(
                    lambda l: "SD card mounted" in l or "SD card mount failed" in l or "Gadget3000 ready" in l,
                    timeout=10.0,
                    echo=True,
                )
                print("[+] Gadget3000 deployed via SD and launched cleanly!")
            else:
                print("[+] Install triggered; check device display for boot completion.")
            return

        # Legacy / recovery modes: delete old partition first
        _delete_old_partitions(reader, extra_deletes=extra_deletes)

        if use_esptool:
            # Recovery fallback: have Tab5Launcher allocate OTA slot, then esptool write_flash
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
            # Direct serial stream to flash (no SD card)
            reader.send_cmd(f"flash firmware {APP_NAME} {size}")
            ready, _ = reader.wait_for_line(
                lambda l: l.startswith("READY") or l.startswith("ERR"), timeout=15.0, echo=True
            )
            if not ready or ready.startswith("ERR"):
                sys.exit(f"Device rejected flash request: {ready}")

            _stream_chunks(reader, data)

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

        # Switch otadata while staying in ROM bootloader (--before no_reset):
        # avoids otatool.py's 4 separate esptool runs that repeatedly hard-reset
        # Tab5 mid-boot while Gadget3000 is streaming 2.66 MB of SD card fonts.
        print(f"[*] Selecting '{APP_NAME}' as active boot partition (single bootloader session)...")
        pt_fd, pt_tmp = tempfile.mkstemp(prefix="tab5_pt_", suffix=".bin")
        os.close(pt_fd)
        ota_fd, ota_tmp = tempfile.mkstemp(prefix="tab5_ota_", suffix=".bin")
        os.close(ota_fd)
        try:
            subprocess.run(
                [
                    sys.executable, "-m", "esptool",
                    "--chip", "esp32p4",
                    "--port", port,
                    "-b", "460800",
                    "--before", "no_reset",
                    "--after", "no_reset",
                    "read_flash", "0x8000", "0x1000", pt_tmp,
                ],
                check=True,
            )
            with open(pt_tmp, "rb") as fh:
                pt = fh.read()

            otadata_off, otadata_sz = None, None
            target_subtype = None
            for off in range(0, len(pt), 32):
                ent = pt[off : off + 32]
                if len(ent) < 32 or ent[0:2] != b"\xAA\x50":
                    break
                ptype, subtype = ent[2], ent[3]
                poff = int.from_bytes(ent[4:8], "little")
                psz  = int.from_bytes(ent[8:12], "little")
                label = ent[12:28].split(b"\x00", 1)[0].decode("ascii", errors="ignore")
                if ptype == 0x01 and subtype == 0x00:
                    otadata_off, otadata_sz = poff, psz
                elif ptype == 0x00 and 0x10 <= subtype < 0x20 and label == APP_NAME:
                    target_subtype = subtype

            if otadata_off is None or not otadata_sz or target_subtype is None:
                sys.exit(f"Could not find otadata or '{APP_NAME}' OTA slot in partition table")

            target_seq = (target_subtype & 0x0F) + 1
            seq_bytes = struct.pack("<I", target_seq)
            crc_bytes = struct.pack("<I", binascii.crc32(seq_bytes, 0xFFFFFFFF) & 0xFFFFFFFF)

            otadata = bytearray(b"\xFF" * otadata_sz)
            otadata[0:4]   = seq_bytes
            otadata[28:32] = crc_bytes
            with open(ota_tmp, "wb") as fh:
                fh.write(otadata)

            subprocess.run(
                [
                    sys.executable, "-m", "esptool",
                    "--chip", "esp32p4",
                    "--port", port,
                    "-b", "460800",
                    "--before", "no_reset",
                    "--after", "hard_reset",
                    "write_flash",
                    "--flash_mode", "dio",
                    "--flash_freq", "80m",
                    "--flash_size", "16MB",
                    hex(otadata_off),
                    ota_tmp,
                ],
                check=True,
            )
        finally:
            for p_tmp in (pt_tmp, ota_tmp):
                try:
                    os.unlink(p_tmp)
                except OSError:
                    pass
        print(f"[+] Gadget3000 deployed to 0x{created_offset:06X} and booting!")


def main():
    p = argparse.ArgumentParser(description="Deploy Gadget3000 to M5Stack Tab5 via Tab5Launcher")
    p.add_argument("-f", "--file", default=DEFAULT_BIN, help="Path to build/gadget3000.bin")
    p.add_argument("-p", "--port", default=None, help="Serial port (auto-detected if omitted)")
    p.add_argument("-b", "--baud", type=int, default=115200, help="Serial baud rate")
    p.add_argument("--ip", default=None, help="Tab5Launcher IP address (HTTP :80 deploy)")
    p.add_argument("--no-reset", action="store_true", help="Assume device is already in Tab5Launcher")
    p.add_argument("--via-sd", action="store_true", default=True,
                   help="Upload to /tab5app on SD then delete old partition & install (default)")
    p.add_argument("--stream", action="store_true",
                   help="Stream directly to flash via Tab5Launcher without SD card")
    p.add_argument("--esptool", action="store_true",
                   help="Recovery fallback: flash directly via ROM bootloader esptool")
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
        deploy_serial(port, args.baud, bin_path, no_reset=args.no_reset,
                      via_sd=(not args.stream and not args.esptool),
                      delete_only=args.delete_only, extra_deletes=args.delete,
                      use_stream=args.stream, use_esptool=args.esptool)


if __name__ == "__main__":
    main()
