# NC_PAd — Landing Pad Charger Controller

STM32G474RE firmware for a drone landing-pad charger controller, with Windows and Raspberry Pi dashboards. The MCU reads pad polarity and battery voltage, switches the relay path, and controls an NPB-1200-48 charger over FDCAN. Dashboard commands are passed to the MCU, where the charger and relay safety checks remain authoritative.

## Repository layout

```text
Core/                   STM32 application and NPB CAN driver
Drivers/                STM32 HAL, CMSIS, and Nucleo board support
NC_PAd.ioc              STM32CubeMX pin/peripheral configuration
STM32G474RETX_*.ld      MCU linker scripts
Bootloader/             UART bootloader for firmware updates from the Pi
tools/pi/               Raspberry Pi side
  pi_dashboard.py         web dashboard entry point (run by the systemd service)
  dashboard/              Flask app: API, serial bridge, firmware updater, templates, static CSS/JS
  pi_flash.py             firmware updater (via the UART bootloader)
  ncbl_image.py           firmware image checks (used by pi_flash.py and Bootloader/flash_stlink.sh)
  install_pi_service.sh   installs the dashboard as a systemd service
  install_wifi_fallback.sh, network/
                          Wi-Fi fallback: own "NC-Pad" hotspot when no known Wi-Fi (docs/README-network.md)
tools/android/          Android app (APK) that opens the Pi dashboard; see tools/android/README.md
tools/windows/          Windows side
  charger_dashboard.py    serial monitor and controls
  run_dashboard.bat       double-click launcher
docs/README-dashboard.md
docs/README-network.md  Pi Wi-Fi, NC-Pad hotspot fallback, options without Wi-Fi
                        Dashboard setup, commands, and wiring notes
```

The STM32CubeIDE project files (`.project`, `.cproject`, `.mxproject`, `NC_PAd.ioc`, linker scripts, `Core/`, `Drivers/`) must stay in the project root. Generated build output, local backups, Python caches, and local credentials are excluded from version control.

## Build the firmware

Open `NC_PAd.ioc` or import this project into STM32CubeIDE, select the `Debug` or `Release` configuration, and build for the NUCLEO-G474RE. Before flashing onto live power hardware, review the configured battery threshold, CV/CC limits, relay wiring, CAN transceiver wiring, and WS2812B logic-level requirements for the actual pack and power system.

## Windows dashboard

With Python installed, from the project directory:

```powershell
py -m pip install -r requirements.txt
py tools\windows\charger_dashboard.py
```

Or double-click `tools\windows\run_dashboard.bat`.

Select the Nucleo's USB virtual COM port at 115200 baud and connect. Service controls require the MCU to report `IDLE` with the pad empty. Relay and manual charger controls retain the firmware-side safety interlocks.

## Raspberry Pi 4 dashboard

Use the Raspberry Pi 4's onboard UART at 115200 baud. Wire Pi GPIO14 TXD (physical pin 8) to Nucleo D0 / PC5 / USART1_RX; Pi GPIO15 RXD (physical pin 10) to Nucleo D1 / PC4 / USART1_TX; and Pi GND (physical pin 6) to Nucleo GND. Use 3.3 V logic and do not connect either board's VCC/3V3 pin to the other. The Nucleo's existing Windows ST-LINK VCP remains on USART2. Enable the Pi serial hardware and disable its serial console with `sudo raspi-config` → Interface Options → Serial Port, then reboot. The dashboard prefers `/dev/serial0` and also supports USB serial adapters. On Raspberry Pi OS, install Python's virtual environment support, then run:

```sh
sudo apt install -y python3-venv
cd ~/NC_PAd
python3 -m venv .venv
.venv/bin/pip install -r requirements.txt
sudo bash tools/pi/install_pi_service.sh
```

The installer enables `nc-pad-dashboard.service` at boot, sets the fixed control PIN `nc123`, and grants the `nc` account access to serial devices. Check it with `sudo systemctl status nc-pad-dashboard.service`; view logs with `sudo journalctl -u nc-pad-dashboard.service -f`. Open `http://<pi-address>:8080` from a device on the same trusted Wi-Fi/LAN; get the address with `hostname -I`. The service tries `/dev/serial0` first, then `/dev/ttyUSB*` and `/dev/ttyACM*`. Do not expose the dashboard port to the public internet.

## Firmware updates from the Pi

The app is linked at `0x08008000`, behind a 32 KB UART bootloader. After a one-time ST-LINK
flash of both, the Pi can update the app over its UART link:
`.venv/bin/python tools/pi/pi_flash.py NC_PAd.elf`. See [Bootloader/README.md](Bootloader/README.md).
A board without the bootloader will not start this app build.

## Current hardware defaults

- STM32: NUCLEO-G474RE
- ADC battery input: PA0 through the configured divider
- Polarity inputs: PB0 and PB1
- Relay outputs: PA4, PA5, PA6, and PA8
- NPB charger CAN: FDCAN1 on PA11/PA12, external CAN transceiver
- Windows serial: USART2 TX/RX on PA2/PA3, 115200 baud via ST-Link VCP
- Pi serial: USART1 TX/RX on PC4/PC5 (D1/D0), 115200 baud via Pi GPIO14/15 onboard UART
- 30 WS2812B status LEDs: PA9 data output (external 5 V LED supply, common ground, 3.3 V to 5 V data buffer)

The firmware's battery threshold is explicitly marked as a placeholder and must be set for the real pack. See [dashboard and wiring notes](docs/README-dashboard.md) for Pi setup, WS2812B level shifting, and dashboard behavior.
