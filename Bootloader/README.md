# NC_PAd UART bootloader

Lets the Raspberry Pi update the STM32G474RE firmware over the existing Pi UART link
(USART1, PC4/PC5, 115200 8N1), with no BOOT0/NRST wiring and no Pi configuration change.

## Flash layout

| Address      | Size   | Contents                                                     |
|--------------|--------|--------------------------------------------------------------|
| `0x08000000` | 32 KB  | Bootloader (this folder)                                     |
| `0x08008000` | 476 KB | NC_PAd application                                           |
| `0x0807F000` | 4 KB   | Update state: erased = app OK, marker = update not finished  |

Addresses are defined once in `ncbl_layout.h`. The app side is `STM32G474RETX_FLASH.ld`
(FLASH origin) and `VECT_TAB_OFFSET` in `Core/Src/system_stm32g4xx.c`.

## How it behaves

- Relays (PA4/PA5/PA6/PA8) and the WS2812 line (PA9) are driven LOW immediately, and FDCAN
  is never started.
- The bootloader stays active when the app asked for an update, when an update did not finish,
  when there is no valid app, or when the Pi sends `NCBL` within 0.5 s of reset (recovery).
  Otherwise it starts the app (adds about 0.5 s to boot).
- If the app asked for an update but the Pi sends nothing for 60 s, it restarts the app.
- The update marker is written before the old app is erased, and removed only after the
  new image passes its CRC-32 check, so a power cut mid-update leaves the board in the
  bootloader, ready to try again.
- The flash must be in dual-bank mode (`DBANK=1`, the factory default on the G474RE).

## Build

```sh
sh Bootloader/build.sh          # -> Bootloader/build/ncbl.bin / .hex / .elf
```

Build the app in STM32CubeIDE as usual. To get `NC_PAd.bin` too, tick
*Project > Properties > C/C++ Build > Settings > MCU Post build outputs > Convert to binary file*.
`pi_flash.py` also accepts `NC_PAd.elf` directly.

## One-time setup (ST-LINK)

With the Nucleo's USB plugged into the PC:

```sh
sh Bootloader/flash_stlink.sh
```

This writes the bootloader at `0x08000000` and the relocated app at `0x08008000`.
After this, running or debugging from STM32CubeIDE still works: it writes the app at
`0x08008000` and leaves the bootloader alone. Do not use *full chip erase*: it removes the
bootloader.

## Updating from the Pi

Copy the new `NC_PAd.elf` (or `.bin`) to the Pi, then from `~/NC_PAd`:

```sh
.venv/bin/python tools/pi_flash.py NC_PAd.elf
```

The pad must be empty and the controller `IDLE`. The script stops `nc-pad-dashboard.service`,
sends `UPDATE` to the app, uploads, verifies, starts the app, checks that status lines come
back, and starts the dashboard again.

If the app is not running (bad image, stuck in bootloader after an interrupted update):

```sh
.venv/bin/python tools/pi_flash.py NC_PAd.elf --recover
```

then power-cycle the board or press RESET when asked.

Typing `UPDATE` and Enter in any serial terminal does the same hand-over by hand.

## Protocol

Host to bootloader: `0xA5, cmd, len (u16 LE), payload, CRC-32 (u32 LE)` over `cmd..payload`.
Bootloader to host: `0x5A, status, len, payload, CRC-32` over `status..payload`.

| Cmd | Name   | Payload                     | Notes                                       |
|-----|--------|-----------------------------|---------------------------------------------|
| 1   | HELLO  | -                           | version, chunk size, app slot, chip ID      |
| 2   | ERASE  | size                        | writes update marker, erases app pages      |
| 3   | WRITE  | offset, data (8n, ≤1024 B)  | safe to repeat                              |
| 4   | VERIFY | size, crc                   | returns computed CRC                        |
| 5   | COMMIT | size, crc                   | re-checks, then clears the update marker    |
| 6   | RUN    | -                           | resets into the app                         |

Status: 0 OK, 1 bad frame CRC, 2 unknown command, 3 bad argument, 4 flash error,
5 verify failed, 6 single-bank flash not supported.
