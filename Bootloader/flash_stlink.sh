#!/bin/sh
# One-time setup: writes the bootloader and the relocated app over ST-LINK
# (Nucleo USB plugged into this PC). Only the pages being written are erased.
# Usage (Git Bash, from the project folder):  sh Bootloader/flash_stlink.sh
set -e
CUBEIDE="${CUBEIDE:-/c/ST/STM32CubeIDE_2.2.0/STM32CubeIDE}"
CLI=$(ls "$CUBEIDE"/plugins/*cubeprogrammer*/tools/bin/STM32_Programmer_CLI.exe | tail -1)
cd "$(dirname "$0")/.."

[ -f Bootloader/build/ncbl.bin ] || { echo "Build the bootloader first: sh Bootloader/build.sh"; exit 1; }
[ -f Debug/NC_PAd.elf ] || { echo "Build the app in STM32CubeIDE first (Debug/NC_PAd.elf)"; exit 1; }

"$CLI" -c port=SWD mode=UR \
    -w Bootloader/build/ncbl.bin 0x08000000 -v \
    -w Debug/NC_PAd.elf -v \
    -rst
