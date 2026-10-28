#!/usr/bin/env python3
"""Flash NC_PAd firmware from the Raspberry Pi through the UART bootloader.

Usage (on the Pi, from the project folder):
    .venv/bin/python tools/pi/pi_flash.py Debug/NC_PAd.elf
    .venv/bin/python tools/pi/pi_flash.py NC_PAd.bin
    .venv/bin/python tools/pi/pi_flash.py NC_PAd.bin --recover   # app dead: power-cycle when asked

The image must be linked for 0x08008000 (the app slot behind the bootloader).
Needs ncbl_image.py from the same folder. The dashboard service is stopped
while flashing, because it holds the serial port, and started again afterwards.
"""

from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
import time
import zlib
from typing import Callable

try:
    import serial
except ImportError as exc:  # pragma: no cover - depends on deployment setup
    raise SystemExit("pyserial is required; install requirements.txt") from exc

from ncbl_image import APP_START, ImageError, load_app

SERVICE = "nc-pad-dashboard.service"
BAUD_RATE = 115200

FRAME_REQ, FRAME_RSP = 0xA5, 0x5A
CMD_HELLO, CMD_ERASE, CMD_WRITE, CMD_VERIFY, CMD_COMMIT, CMD_RUN = range(1, 7)
STATUS_TEXT = {
    0: "OK", 1: "bad frame CRC", 2: "unknown command", 3: "bad argument",
    4: "flash error", 5: "verify failed", 6: "flash is in single-bank mode (DBANK=0)",
}
ENTRY_TEXT = {1: "app request", 2: "no valid app", 3: "recovery sync"}


class FlashError(Exception):
    pass


# ---------------------------------------------------------------------------
# Bootloader protocol
# ---------------------------------------------------------------------------

class Bootloader:
    def __init__(self, port: serial.Serial) -> None:
        self.port = port

    def _read_exact(self, n: int, deadline: float) -> bytes:
        buf = b""
        while len(buf) < n:
            if time.monotonic() > deadline:
                raise TimeoutError
            buf += self.port.read(n - len(buf))
        return buf

    def request(self, cmd: int, payload: bytes = b"", timeout: float = 2.0) -> tuple[int, bytes]:
        body = bytes([cmd]) + struct.pack("<H", len(payload)) + payload
        self.port.reset_input_buffer()
        self.port.write(bytes([FRAME_REQ]) + body + struct.pack("<I", zlib.crc32(body)))
        deadline = time.monotonic() + timeout
        while self._read_exact(1, deadline)[0] != FRAME_RSP:
            pass                                         # skip text printed by the bootloader
        hdr = self._read_exact(3, deadline)
        status, length = hdr[0], struct.unpack_from("<H", hdr, 1)[0]
        if length > 64:
            raise ValueError("implausible response length")
        rest = self._read_exact(length + 4, deadline)
        data, crc = rest[:length], struct.unpack("<I", rest[length:])[0]
        if zlib.crc32(hdr + data) != crc:
            raise ValueError("response CRC mismatch")
        return status, data

    def call(self, cmd: int, payload: bytes = b"", timeout: float = 2.0, retries: int = 5) -> bytes:
        last = "no response"
        for _ in range(retries):
            try:
                status, data = self.request(cmd, payload, timeout)
            except (TimeoutError, ValueError) as exc:
                last = str(exc) or "timeout"
                continue
            if status == 1:                              # frame damaged on the way in
                last = STATUS_TEXT[1]
                continue
            if status != 0:
                raise FlashError(f"command {cmd} failed: {STATUS_TEXT.get(status, status)}")
            return data
        raise FlashError(f"command {cmd} failed after {retries} tries: {last}")

    def hello(self, timeout: float = 0.3) -> dict | None:
        try:
            status, data = self.request(CMD_HELLO, timeout=timeout)
        except (TimeoutError, ValueError):
            return None
        if status != 0 or len(data) < 19:
            return None
        version, max_chunk, app_start, app_max, idcode = struct.unpack_from("<HHIII", data, 0)
        return {"version": version, "max_chunk": max_chunk, "app_start": app_start,
                "app_max": app_max, "idcode": idcode, "dual_bank": bool(data[16]),
                "app_ok": bool(data[17]), "entry": data[18]}


# ---------------------------------------------------------------------------
# Entering the bootloader
# ---------------------------------------------------------------------------

def read_text(port: serial.Serial, seconds: float) -> str:
    end = time.monotonic() + seconds
    out = b""
    while time.monotonic() < end:
        out += port.read(256)
    return out.decode("ascii", "replace")


def enter_via_app(port: serial.Serial, bl: Bootloader, log: Callable[[str], None]) -> dict:
    log("Asking the app to restart into the bootloader (pad must be empty, state IDLE)...")
    # Send the single key before any multi-byte bootloader probe: a burst can
    # overrun the app's one-byte-at-a-time UART polling (and, in firmware
    # before the Menu_Poll overrun fix, leave its receiver deaf until reset).
    # The bootloader ignores the 'U'.
    port.reset_input_buffer()
    port.write(b"U")
    text = ""
    end = time.monotonic() + 3.0
    while "[UPDATE] Type PDATE" not in text:
        if time.monotonic() > end:
            info = bl.hello()
            if info:
                return info                              # already in the bootloader
            raise FlashError("the controller did not answer the UPDATE command. Press RESET on the Nucleo "
                             "(or power-cycle it), wait for status to return and try again, or use recovery "
                             "mode. A board without the bootloader needs the one-time ST-LINK setup "
                             "(Bootloader/flash_stlink.sh).")
        text += read_text(port, 0.1)

    # The app polls its UART one byte at a time, so type slowly.
    for ch in b"PDATE\r":
        port.write(bytes([ch]))
        time.sleep(0.02)

    # The app confirms the charger is off over CAN (up to a few seconds) before resetting.
    end = time.monotonic() + 12.0
    while time.monotonic() < end:
        text += read_text(port, 0.5)
        if "[UPDATE] Cancelled" in text:
            line = text[text.index("[UPDATE] Cancelled"):].splitlines()[0]
            raise FlashError(f"app refused the update: {line}")
        if "[NCBL]" in text or "Restarting into bootloader" in text:
            break
    else:
        raise FlashError("app did not answer the UPDATE command. Is the pad empty and the state IDLE? "
                         "If the app is not running, use --recover.")

    for _ in range(20):
        info = bl.hello()
        if info:
            return info
    raise FlashError("app restarted but the bootloader did not answer. Is the bootloader flashed?")


def enter_via_recovery(port: serial.Serial, bl: Bootloader, log: Callable[[str], None]) -> dict:
    log("Recovery: power-cycle (or press RESET on) the Nucleo now. Waiting 60 s...")
    end = time.monotonic() + 60.0
    while time.monotonic() < end:
        for _ in range(10):
            port.write(b"NCBL")
            time.sleep(0.02)
        info = bl.hello(timeout=0.1)
        if info:
            return info
    raise FlashError("bootloader did not answer within 60 s")


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def service_active() -> bool:
    return subprocess.run(["systemctl", "is-active", "--quiet", SERVICE]).returncode == 0


def print_progress(done: int, size: int) -> None:
    print(f"\rWriting {done * 100 // size:3d}% ({done}/{size})", end="\n" if done == size else "", flush=True)


def flash(port_name: str, image: bytes, recover: bool,
          log: Callable[[str], None] = print,
          progress: Callable[[int, int], None] = print_progress) -> None:
    """Puts the board into the bootloader, writes and verifies `image`, and starts it.
    Raises FlashError (or serial.SerialException) on failure. `log` gets status lines,
    `progress` gets (bytes written, total) after each chunk."""
    with serial.Serial(port_name, BAUD_RATE, timeout=0.05, write_timeout=2) as port:
        bl = Bootloader(port)
        info = enter_via_recovery(port, bl, log) if recover else enter_via_app(port, bl, log)

        log(f"Bootloader v{info['version'] >> 8}.{info['version'] & 0xFF}, "
            f"chip ID 0x{info['idcode']:08X}, entered by {ENTRY_TEXT.get(info['entry'], info['entry'])}")
        if info["app_start"] != APP_START or len(image) > info["app_max"]:
            raise FlashError(f"bootloader app slot 0x{info['app_start']:08X}/{info['app_max']} bytes "
                             "does not match this image")
        if not info["dual_bank"]:
            raise FlashError(STATUS_TEXT[6])

        crc = zlib.crc32(image)
        size = len(image)
        log(f"Erasing {size} bytes...")
        bl.call(CMD_ERASE, struct.pack("<I", size), timeout=30.0)

        chunk = info["max_chunk"]
        for offset in range(0, size, chunk):
            bl.call(CMD_WRITE, struct.pack("<I", offset) + image[offset:offset + chunk], timeout=3.0)
            progress(min(offset + chunk, size), size)

        bl.call(CMD_VERIFY, struct.pack("<II", size, crc), timeout=5.0)
        bl.call(CMD_COMMIT, struct.pack("<II", size, crc), timeout=5.0)
        log(f"Verified (CRC-32 0x{crc:08X}). Starting the app...")
        bl.call(CMD_RUN)

        text = read_text(port, 8.0)
        if "ADC raw:" not in text:
            raise FlashError("flashed and verified, but no status lines from the app within 8 s:\n" + text[-500:])
        log("App is running.")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", help="NC_PAd.elf or NC_PAd.bin linked for 0x08008000")
    parser.add_argument("--port", default=os.environ.get("NC_PAD_SERIAL_PORT", "/dev/serial0"))
    parser.add_argument("--recover", action="store_true",
                        help="app is not running: catch the bootloader after a power-cycle")
    parser.add_argument("--keep-service", action="store_true",
                        help=f"do not stop/start {SERVICE}")
    args = parser.parse_args()

    try:
        image = load_app(args.image)
    except (OSError, ImageError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    restart = False
    if not args.keep_service and service_active():
        print(f"Stopping {SERVICE} (it holds the serial port)...")
        subprocess.run(["sudo", "systemctl", "stop", SERVICE], check=True)
        restart = True
    try:
        flash(args.port, image, args.recover)
        return 0
    except (FlashError, serial.SerialException) as exc:
        print(f"\nerror: {exc}", file=sys.stderr)
        return 1
    finally:
        if restart:
            print(f"Starting {SERVICE}...")
            subprocess.run(["sudo", "systemctl", "start", SERVICE])


if __name__ == "__main__":
    sys.exit(main())
