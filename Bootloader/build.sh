#!/bin/sh
# Builds the bootloader with the toolchain bundled in STM32CubeIDE.
# Usage (Git Bash):  sh Bootloader/build.sh [clean]
# Set CUBEIDE to your install folder if it is not C:/ST/STM32CubeIDE_2.2.0.
set -e
CUBEIDE="${CUBEIDE:-/c/ST/STM32CubeIDE_2.2.0/STM32CubeIDE}"
GCC_BIN=$(ls -d "$CUBEIDE"/plugins/*gnu-tools-for-stm32*/tools/bin | tail -1)
MAKE_BIN=$(ls -d "$CUBEIDE"/plugins/com.st.stm32cube.ide.mcu.externaltools.make.*/tools/bin | tail -1)
export PATH="$GCC_BIN:$MAKE_BIN:$PATH"
cd "$(dirname "$0")"
make "$@"
