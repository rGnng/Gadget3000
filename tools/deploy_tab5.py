#!/usr/bin/env python3
"""
Deploy Gadget3000 to M5Stack Tab5 running rGnng/Tab5Launcher (tab5-ui).

Default flow (fast direct esptool, ~10-15s, no Tab5Launcher serial SD bottleneck):
  1. Single ROM bootloader session reads live partition table at 0x8000
  2. Reuses existing `gadget` OTA slot if large enough, or allocates an 8 MB `gadget`
     slot in free flash while preserving Tab5Launcher (`app0`), `nvs`, and `storage`
  3. Flashes `build/gadget3000.bin` (+ updated PT/otadata) in one compressed esptool write
     and hard-resets directly into Gadget3000

Usage:
  python3 tools/deploy_tab5.py -p /dev/cu.usbmodem2201
  python3 tools/deploy_tab5.py -p /dev/cu.usbmodem2201 --via-sd   # legacy Tab5Launcher SD flow
  python3 tools/deploy_tab5.py --ip 10.0.0.181
"""

import argparse
import binascii
import glob
import hashlib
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
            if label.lower() in OLD_LABELS or label.lower().startswith("gadge") or label.lower() in extra_set:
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


FLASH_TOTAL_SIZE = 0x1000000  # 16 MB flash on M5Stack Tab5
MIN_GADGET_SLOT_SIZE = 0x800000  # 8 MB reusable OTA slot


def _parse_partition_table(pt_bytes):
    """Parse ESP-IDF 0x8000 partition table. Returns (entries, has_md5)."""
    entries = []
    has_md5 = False
    raw_entries = bytearray()
    for off in range(0, len(pt_bytes), 32):
        ent = pt_bytes[off : off + 32]
        if len(ent) < 32:
            break
        if ent[0:2] == b"\xAA\x50":
            raw_entries.extend(ent)
            ptype, subtype = ent[2], ent[3]
            poff = int.from_bytes(ent[4:8], "little")
            psz = int.from_bytes(ent[8:12], "little")
            label = ent[12:28].split(b"\x00", 1)[0].decode("ascii", errors="ignore")
            flags = int.from_bytes(ent[28:32], "little")
            entries.append(
                {
                    "type": ptype,
                    "subtype": subtype,
                    "offset": poff,
                    "size": psz,
                    "label": label,
                    "flags": flags,
                }
            )
        elif ent[0:2] == b"\xEB\xEB":
            has_md5 = True
            expected = hashlib.md5(raw_entries).digest()
            if ent[16:32] != expected:
                sys.exit("Live partition table MD5 mismatch; refusing to modify 0x8000.")
            break
        else:
            break
    return entries, has_md5


def _build_partition_table(entries, include_md5=True):
    buf = bytearray()
    for e in entries:
        lbl = e["label"].encode("ascii")[:15].ljust(16, b"\x00")
        buf.extend(
            struct.pack(
                "<2sBBII16sI",
                b"\xAA\x50",
                e["type"],
                e["subtype"],
                e["offset"],
                e["size"],
                lbl,
                e["flags"],
            )
        )
    if include_md5:
        digest = hashlib.md5(buf).digest()
        buf.extend(b"\xEB\xEB" + b"\xFF" * 14 + digest)
    if len(buf) > 0x1000:
        sys.exit("Partition table exceeds 4096 bytes")
    buf.extend(b"\xFF" * (0x1000 - len(buf)))
    return bytes(buf)


def _find_free_app_offset(entries, need_size):
    """Find lowest 64KB-aligned contiguous free gap >= need_size in 16MB flash."""
    used = sorted((e["offset"], e["offset"] + e["size"]) for e in entries)
    cursor = 0x10000
    for start, end in used:
        aligned = (cursor + 0xFFFF) & ~0xFFFF
        if aligned + need_size <= start:
            return aligned
        if end > cursor:
            cursor = end
    aligned = (cursor + 0xFFFF) & ~0xFFFF
    if aligned + need_size <= FLASH_TOTAL_SIZE:
        return aligned
    return None


def deploy_direct_esptool(port, bin_path, flash_baud=921600):
    """Fast direct esptool deploy (~10-15s): preserves Tab5Launcher and avoids slow serial SD upload."""
    with open(bin_path, "rb") as f:
        data = f.read()
    size = len(data)
    if size < 256 or data[0] != 0xE9:
        sys.exit(f"Invalid ESP32 app image: {bin_path} (size={size})")

    t0 = time.time()
    pt_fd, pt_tmp = tempfile.mkstemp(prefix="tab5_pt_", suffix=".bin")
    os.close(pt_fd)
    pt_new_fd, pt_new_tmp = tempfile.mkstemp(prefix="tab5_pt_new_", suffix=".bin")
    os.close(pt_new_fd)
    ota_fd, ota_tmp = tempfile.mkstemp(prefix="tab5_ota_", suffix=".bin")
    os.close(ota_fd)

    try:
        print(f"[*] Reading live partition table from {port} (direct esptool)...")
        subprocess.run(
            [
                sys.executable, "-m", "esptool",
                "--chip", "esp32p4",
                "--port", port,
                "-b", str(flash_baud),
                "--after", "no_reset",
                "read_flash", "0x8000", "0x1000", pt_tmp,
            ],
            check=True,
        )

        with open(pt_tmp, "rb") as fh:
            pt_bytes = fh.read()
        entries, has_md5 = _parse_partition_table(pt_bytes)

        otadata = next((e for e in entries if e["type"] == 0x01 and e["subtype"] == 0x00), None)
        if not otadata:
            sys.exit("No otadata partition found at 0x8000; cannot select Gadget3000 boot slot.")

        def is_gadget_ota(e):
            lbl = e["label"].lower()
            return (
                e["type"] == 0x00
                and 0x10 <= e["subtype"] < 0x20
                and (lbl in OLD_LABELS or lbl.startswith("gadge"))
            )

        gadget_ents = [e for e in entries if is_gadget_ota(e)]
        gadget_ent = gadget_ents[0] if len(gadget_ents) == 1 else None

        aligned_min = ((size + 0xFFFF) // 0x10000) * 0x10000
        need_pt_write = False

        if gadget_ent and gadget_ent["size"] >= size:
            target_off = gadget_ent["offset"]
            target_subtype = gadget_ent["subtype"]
            target_label = gadget_ent["label"]
            print(
                f"[*] Reusing existing partition '{target_label}' @ 0x{target_off:06X} "
                f"({gadget_ent['size'] // 1024} KB >= {size // 1024} KB)"
            )
        else:
            # Remove any undersized or duplicate old gadget partitions and allocate one 8 MB slot
            kept = [e for e in entries if not is_gadget_ota(e)]
            want_size = max(MIN_GADGET_SLOT_SIZE, aligned_min)
            target_off = _find_free_app_offset(kept, want_size)
            alloc_size = want_size
            if target_off is None:
                target_off = _find_free_app_offset(kept, aligned_min)
                alloc_size = aligned_min
            if target_off is None:
                sys.exit(
                    f"Not enough contiguous free flash for {aligned_min // 1024} KB app. "
                    "Free space by deleting unused partitions first."
                )

            used_subtypes = {e["subtype"] for e in kept if e["type"] == 0x00 and 0x10 <= e["subtype"] < 0x20}
            target_subtype = next(s for s in range(0x10, 0x20) if s not in used_subtypes)
            target_label = "gadget"
            kept.append(
                {
                    "type": 0x00,
                    "subtype": target_subtype,
                    "offset": target_off,
                    "size": alloc_size,
                    "label": target_label,
                    "flags": 0,
                }
            )
            with open(pt_new_tmp, "wb") as fh:
                fh.write(_build_partition_table(kept, include_md5=has_md5 or True))
            need_pt_write = True
            print(
                f"[*] Allocating '{target_label}' (ota_{target_subtype - 0x10}) @ 0x{target_off:06X} "
                f"size=0x{alloc_size:X} ({alloc_size // 1024} KB)"
            )

        # Build otadata selecting target_subtype (matches ESP-IDF esp_ota_ops.c)
        target_seq = (target_subtype & 0x0F) + 1
        seq_bytes = struct.pack("<I", target_seq)
        crc_bytes = struct.pack("<I", binascii.crc32(seq_bytes, 0xFFFFFFFF) & 0xFFFFFFFF)
        otadata_img = bytearray(b"\xFF" * otadata["size"])
        otadata_img[0:4] = seq_bytes
        otadata_img[28:32] = crc_bytes
        with open(ota_tmp, "wb") as fh:
            fh.write(otadata_img)

        write_args = []
        if need_pt_write:
            write_args.extend(["0x8000", pt_new_tmp])
        write_args.extend([hex(target_off), bin_path, hex(otadata["offset"]), ota_tmp])

        print(f"[*] Flashing {os.path.basename(bin_path)} ({size} bytes) to 0x{target_off:06X} via esptool...")
        subprocess.run(
            [
                sys.executable, "-m", "esptool",
                "--chip", "esp32p4",
                "--port", port,
                "-b", str(flash_baud),
                "--before", "no_reset",
                "--after", "hard_reset",
                "write_flash",
                "--flash_mode", "dio",
                "--flash_freq", "80m",
                "--flash_size", "16MB",
                *write_args,
            ],
            check=True,
        )
    finally:
        for p_tmp in (pt_tmp, pt_new_tmp, ota_tmp):
            try:
                os.unlink(p_tmp)
            except OSError:
                pass

    dt = time.time() - t0
    print(f"[*] Flash complete in {dt:.1f}s; waiting for Gadget3000 boot...")
    try:
        ser = open_serial(port, 115200, attempts=20, delay=0.2)
        reader = LineReader(ser, port, 115200)
        try:
            boot_hit, _ = reader.wait_for_line(
                lambda l: "Starting Gadget3000" in l or "Gadget3000 ready" in l,
                timeout=12.0,
                echo=True,
            )
            if boot_hit:
                reader.wait_for_line(
                    lambda l: "SD card mounted" in l or "SD card mount failed" in l or "Gadget3000 ready" in l,
                    timeout=8.0,
                    echo=True,
                )
        finally:
            try:
                reader.ser.close()
            except Exception:
                pass
    except SystemExit:
        pass
    print(f"[+] Gadget3000 deployed directly via esptool in {dt:.1f}s!")


def main():
    p = argparse.ArgumentParser(description="Deploy Gadget3000 to M5Stack Tab5")
    p.add_argument("-f", "--file", default=DEFAULT_BIN, help="Path to build/gadget3000.bin")
    p.add_argument("-p", "--port", default=None, help="Serial port (auto-detected if omitted)")
    p.add_argument("-b", "--baud", type=int, default=115200, help="Launcher serial baud rate")
    p.add_argument("--flash-baud", type=int, default=921600, help="esptool baud rate (default 921600)")
    p.add_argument("--ip", default=None, help="Tab5Launcher IP address (HTTP :80 deploy)")
    p.add_argument("--no-reset", action="store_true", help="Assume device is already in Tab5Launcher")
    p.add_argument("--via-sd", action="store_true", default=False,
                   help="Legacy Tab5Launcher flow: upload to /tab5app on SD then install")
    p.add_argument("--stream", action="store_true",
                   help="Legacy Tab5Launcher flow: stream directly to flash over serial")
    p.add_argument("--esptool", action="store_true",
                   help="Direct ROM bootloader esptool deploy (default)")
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
        if not args.via_sd and not args.stream and not args.delete_only and not args.delete:
            deploy_direct_esptool(port, bin_path, flash_baud=args.flash_baud)
        else:
            deploy_serial(port, args.baud, bin_path, no_reset=args.no_reset,
                          via_sd=args.via_sd,
                          delete_only=args.delete_only, extra_deletes=args.delete,
                          use_stream=args.stream, use_esptool=args.esptool)


if __name__ == "__main__":
    main()
