# NC_PAd — Landing Pad Charger Controller

STM32G474RE firmware for a drone landing-pad charger controller, with Windows and Raspberry Pi dashboards. The MCU reads pad polarity and battery voltage, switches the relay path, and controls an NPB-1200-48 charger over FDCAN. Dashboard commands are passed to the MCU, where the charger and relay safety checks remain authoritative.

## Repository layout

```text
Core/                   STM32 application and NPB CAN driver
Drivers/                STM32 HAL, CMSIS, and Nucleo board support
tools/charger_dashboard.py
                        Windows serial monitor and controls
tools/pi_dashboard.py   Raspberry Pi Wi-Fi monitor and controls
tools/README-dashboard.md
                        Dashboard setup, commands, and wiring notes
NC_PAd.ioc              STM32CubeMX pin/peripheral configuration
STM32G474RETX_*.ld      MCU linker scripts
```

Generated build output, local backups, Python caches, and local credentials are excluded from version control.

## Build the firmware

Open `NC_PAd.ioc` or import this project into STM32CubeIDE, select the `Debug` or `Release` configuration, and build for the NUCLEO-G474RE. Before flashing onto live power hardware, review the configured battery threshold, CV/CC limits, relay wiring, CAN transceiver wiring, and WS2812B logic-level requirements for the actual pack and power system.

## Windows dashboard

With Python installed, from the project directory:

```powershell
py -m pip install -r requirements.txt
py tools\charger_dashboard.py
```

Select the Nucleo's USB virtual COM port at 115200 baud and connect. Service controls require the MCU to report `IDLE` with the pad empty. Relay and manual charger controls retain the firmware-side safety interlocks.

## Raspberry Pi 4 dashboard

Connect the Nucleo to the Pi over USB. On Raspberry Pi OS, install Python's virtual environment support, then run:

```sh
sudo apt install -y python3-venv
cd ~/NC_PAd/tools
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r ../requirements.txt
export NC_PAD_SERIAL_PORT=/dev/ttyACM0
export NC_PAD_WEB_PIN='choose-a-private-pin'
python pi_dashboard.py
```

Open `http://<pi-address>:8080` from a device on the same trusted Wi-Fi/LAN. Find the Pi address with `hostname -I`. Set `NC_PAD_SERIAL_PORT` if the board uses a different device path. Without `NC_PAD_WEB_PIN`, the page remains monitor-only. Do not expose the dashboard port to the public internet.

## Current hardware defaults

- STM32: NUCLEO-G474RE
- ADC battery input: PA0 through the configured divider
- Polarity inputs: PB0 and PB1
- Relay outputs: PA4, PA5, PA6, and PA8
- NPB charger CAN: FDCAN1 on PA11/PA12, external CAN transceiver
- USB serial: USART2 / ST-Link virtual COM, 115200 baud
- WS2812B status data: PA9

The firmware's battery threshold is explicitly marked as a placeholder and must be set for the real pack. See [dashboard and wiring notes](tools/README-dashboard.md) for Pi setup, WS2812B level shifting, and dashboard behavior.
