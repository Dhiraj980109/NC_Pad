#!/bin/sh
# One-time setup: writes the bootloader, the relocated app and its app record
# over ST-LINK (Nucleo USB plugged into this PC). Only the pages being written
# are erased. Both images are checked for the right link address first, so a
# stale app built for 0x08000000 cannot overwrite the bootloader.
# Usage (Git Bash, from the project folder):  sh Bootloader/flash_stlink.sh [app.elf]
set -e
CUBEIDE="${CUBEIDE:-/c/ST/STM32CubeIDE_2.2.0/STM32CubeIDE}"
CLI=$(ls "$CUBEIDE"/plugins/*cubeprogrammer*/tools/bin/STM32_Programmer_CLI.exe | tail -1)
PYTHON="${PYTHON:-python}"
cd "$(dirname "$0")/.."

APP_ELF="${1:-Debug/NC_PAd.elf}"
[ -f Bootloader/build/ncbl.elf ] || { echo "Build the bootloader first: sh Bootloader/build.sh"; exit 1; }
[ -f "$APP_ELF" ] || { echo "Build the app in STM32CubeIDE first ($APP_ELF)"; exit 1; }

OUT=Bootloader/build
"$PYTHON" tools/pi/ncbl_image.py boot Bootloader/build/ncbl.elf
"$PYTHON" tools/pi/ncbl_image.py app "$APP_ELF" --bin "$OUT/app.bin" --record "$OUT/app_record.bin"

# The record goes last: until it is written the bootloader will not start the app.
"$CLI" -c port=SWD mode=UR \
    -w "$OUT/ncbl.bin" 0x08000000 -v \
    -w "$OUT/app.bin" 0x08008000 -v \
    -w "$OUT/app_record.bin" 0x0807F000 -v \
    -rst
