#!/usr/bin/env python3
"""Firmware image checks shared by pi_flash.py and Bootloader/flash_stlink.sh.

Command line (used by flash_stlink.sh):
    python tools/pi/ncbl_image.py app  Debug/NC_PAd.elf --bin app.bin --record record.bin
    python tools/pi/ncbl_image.py boot Bootloader/build/ncbl.elf

`app` checks that the image is linked at the app slot (0x08008000) with a
plausible vector table, writes it padded to 8 bytes, and writes the 16-byte
app record the bootloader checks on every boot. `boot` checks that the
bootloader is linked at 0x08000000 and fits in its 32 KB.
Addresses must match Bootloader/ncbl_layout.h.
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib

FLASH_BASE = 0x08000000
BOOT_SIZE = 32 * 1024
APP_START = FLASH_BASE + BOOT_SIZE
STATE_ADDR = FLASH_BASE + 512 * 1024 - 4 * 1024
APP_MAX_SIZE = STATE_ADDR - APP_START
RECORD_MAGIC = 0x4B4F434E                            # "NCOK"


class ImageError(Exception):
    pass


def load_elf(data: bytes) -> tuple[int, bytes]:
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise ImageError("not a 32-bit little-endian ELF file")
    phoff, = struct.unpack_from("<I", data, 28)
    phentsize, phnum = struct.unpack_from("<HH", data, 42)
    segments = []
    for i in range(phnum):
        p_type, p_offset, _vaddr, p_paddr, p_filesz = struct.unpack_from("<IIIII", data, phoff + i * phentsize)
        if p_type == 1 and p_filesz > 0:              # PT_LOAD with file contents
            segments.append((p_paddr, data[p_offset:p_offset + p_filesz]))
    if not segments:
        raise ImageError("ELF file has no loadable segments")
    base = min(addr for addr, _ in segments)
    end = max(addr + len(seg) for addr, seg in segments)
    image = bytearray(b"\xff" * (end - base))
    for addr, seg in segments:
        image[addr - base:addr - base + len(seg)] = seg
    return base, bytes(image)


def load_app(path: str) -> bytes:
    """Returns the app image padded to a multiple of 8 bytes."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] == b"\x7fELF":
        base, image = load_elf(data)
        if base != APP_START:
            raise ImageError(f"{path} is linked for 0x{base:08X}, expected 0x{APP_START:08X}. "
                             "Rebuild with the bootloader linker script.")
    else:
        image = data

    if len(image) < 8:
        raise ImageError("image is too small")
    image += b"\xff" * (-len(image) % 8)            # flash is written in 8-byte units
    if len(image) > APP_MAX_SIZE:
        raise ImageError(f"image is {len(image)} bytes, app slot holds {APP_MAX_SIZE}")

    sp, reset = struct.unpack_from("<II", image, 0)
    if not (0x20000000 < sp <= 0x20020000) or not (reset & 1) or \
            not (APP_START < reset < APP_START + len(image)):
        raise ImageError(f"vector table does not look like an app at 0x{APP_START:08X} "
                         f"(SP=0x{sp:08X}, Reset=0x{reset:08X}). Is this an old build linked for 0x08000000?")
    return image


def app_record(image: bytes) -> bytes:
    crc = zlib.crc32(image)
    return struct.pack("<IIII", RECORD_MAGIC, len(image), crc, crc ^ 0xFFFFFFFF)


def check_bootloader(path: str) -> None:
    with open(path, "rb") as f:
        base, image = load_elf(f.read())
    if base != FLASH_BASE:
        raise ImageError(f"{path} is linked for 0x{base:08X}, expected 0x{FLASH_BASE:08X}")
    if len(image) > BOOT_SIZE:
        raise ImageError(f"{path} is {len(image)} bytes, bootloader slot holds {BOOT_SIZE}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="kind", required=True)
    app = sub.add_parser("app", help="check an app image and write .bin + app record")
    app.add_argument("image")
    app.add_argument("--bin", required=True, help="output: padded app binary for 0x08008000")
    app.add_argument("--record", required=True, help="output: 16-byte app record for 0x0807F000")
    boot = sub.add_parser("boot", help="check the bootloader ELF")
    boot.add_argument("elf")
    args = parser.parse_args()

    try:
        if args.kind == "boot":
            check_bootloader(args.elf)
            print(f"bootloader OK: linked at 0x{FLASH_BASE:08X}")
        else:
            image = load_app(args.image)
            with open(args.bin, "wb") as f:
                f.write(image)
            with open(args.record, "wb") as f:
                f.write(app_record(image))
            print(f"app OK: linked at 0x{APP_START:08X}, {len(image)} bytes, CRC-32 0x{zlib.crc32(image):08X}")
    except (OSError, ImageError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
