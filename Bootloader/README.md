# NC_PAd UART bootloader

Lets the Raspberry Pi update the STM32G474RE firmware over the existing Pi UART link
(USART1, PC4/PC5, 115200 8N1), with no BOOT0/NRST wiring and no Pi configuration change.

## Flash layout

| Address      | Size   | Contents                                                     |
|--------------|--------|--------------------------------------------------------------|
| `0x08000000` | 32 KB  | Bootloader (this folder)                                     |
| `0x08008000` | 476 KB | NC_PAd application                                           |
| `0x0807F000` | 4 KB   | App record (size + CRC-32), or the update-in-progress marker |

Addresses are defined once in `ncbl_layout.h`. The app side is `STM32G474RETX_FLASH.ld`
(FLASH origin) and `VECT_TAB_OFFSET` in `Core/Src/system_stm32g4xx.c`.

## How it behaves

- Relays (PA4/PA5/PA6/PA8) and the WS2812 line (PA9) are driven LOW immediately, and FDCAN
  is never started.
- On every boot the bootloader recomputes the app's CRC-32 and compares it with the app
  record. It starts the app only when the record is present, the CRC matches and the vector
  table is plausible (adds about 0.5 s plus ~40 ms per 64 KB of app to boot).
- It stays active when the app asked for an update, when that check fails (no record,
  damaged app, unfinished update), or when the Pi sends `NCBL` within 0.5 s of reset (recovery).
- If the app asked for an update but the Pi sends nothing for 60 s, it restarts the app.
- The app hands over only with the pad empty, the controller `IDLE` and the charger
  confirmed OFF over CAN; otherwise it prints `[UPDATE] Cancelled: ...` and keeps running.
- The update marker replaces the app record before the old app is erased, and a new record
  is written only after the new image passes its CRC-32 check, so a power cut at any point
  leaves the board in the bootloader, ready to try again.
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

The script first checks that the bootloader ELF is linked at `0x08000000` and the app ELF at
`0x08008000` (it stops if either is wrong, so a stale app cannot overwrite the bootloader).
It then writes the bootloader, the app, and the app record at `0x0807F000`. Pass another ELF
path as the first argument to flash a different app build.

**STM32CubeIDE Run/Debug:** CubeIDE writes the app but not the app record, so after it the
CRC no longer matches and the bootloader stays active instead of starting the app. To test a
new build on the bench, load it with `sh Bootloader/flash_stlink.sh` (or `pi_flash.py`) and
then attach the debugger. Do not use *full chip erase*: it removes the bootloader.

## Updating from the Pi dashboard

Open `http://<pi-address>:8080`, click **Unlock controls** and enter the control PIN, then go to
the **Firmware** page, drop `NC_PAd.elf` (or `.bin`) onto the upload area and click
**Flash firmware**. The button is enabled only while the controller reports `IDLE` with the pad
empty. The dashboard checks the file (same checks as
below), pauses its serial monitor, flashes, shows progress, and resumes monitoring. Tick
**Recovery mode** when the app is not running, then press RESET on the Nucleo.

## Updating from the Pi command line

Copy the new `NC_PAd.elf` (or `.bin`) to the Pi, along with `tools/pi/pi_flash.py` and
`tools/pi/ncbl_image.py`, then from `~/NC_PAd`:

```sh
.venv/bin/python tools/pi/pi_flash.py NC_PAd.elf
```

The pad must be empty, the controller `IDLE`, and the charger reachable over CAN so it can
be confirmed OFF. The script stops `nc-pad-dashboard.service`,
sends `UPDATE` to the app, uploads, verifies, starts the app, checks that status lines come
back, and starts the dashboard again.

If the app is not running (bad image, stuck in bootloader after an interrupted update):

```sh
.venv/bin/python tools/pi/pi_flash.py NC_PAd.elf --recover
```

then power-cycle the board or press RESET when asked.

Typing `UPDATE` and Enter in any serial terminal does the same hand-over by hand.

## Protocol

Host to bootloader: `0xA5, cmd, len (u16 LE), payload, CRC-32 (u32 LE)` over `cmd..payload`.
Bootloader to host: `0x5A, status, len, payload, CRC-32` over `status..payload`.

| Cmd | Name   | Payload                     | Notes                                       |
|-----|--------|-----------------------------|---------------------------------------------|
| 1   | HELLO  | -                           | version, chunk size, app slot, chip ID      |
| 2   | ERASE  | size                        | replaces app record with update marker, erases app pages |
| 3   | WRITE  | offset, data (8n, ≤1024 B)  | safe to repeat                              |
| 4   | VERIFY | size, crc                   | returns computed CRC                        |
| 5   | COMMIT | size, crc                   | re-checks, then writes the app record       |
| 6   | RUN    | -                           | resets into the app                         |

Status: 0 OK, 1 bad frame CRC, 2 unknown command, 3 bad argument, 4 flash error,
5 verify failed, 6 single-bank flash not supported.
