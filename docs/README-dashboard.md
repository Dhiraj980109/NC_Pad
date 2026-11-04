# Charger dashboard

The dashboard is a Windows desktop application for monitoring the NC_PAd controller over its USB virtual COM port. It displays the parsed ADC voltage, polarity pins, polarity, sequence state, voltage history, charger settings, and the controller's full serial log.

Service buttons send the existing firmware menu commands to read CV/CC/output values or enter CV/CC settings. The buttons are enabled only when the latest reported state is `IDLE` and polarity is `NONE`; the firmware applies the same restriction.

The physical relay controls send the firmware service keys `4` (all relays OFF and resume automatic control), `5` (FORWARD: R1+R4), or `6` (REVERSE: R2+R3). Firmware accepts them only while the sequence is `IDLE` and the pad inputs report empty. Direction changes first confirm the charger is OFF, then switch break-before-make. A manual direction selection suppresses automatic landing start while the pad remains empty; detecting either polarity input forces the relays OFF and returns to automatic control. The dashboard relay indicators show the MCU's GPIO output latch states, not mechanical contact feedback. Flash the updated firmware before using these controls; the buttons remain disabled until relay telemetry is received.

During automatic charging the firmware polls the NPB `CHG_STATUS` CAN command. `FULLM` moves the controller to `CHARGED_WAIT`; the MCU leaves charger operation and the relay path enabled, and waits for the NPB's autonomous restart to clear `FULLM`. Before the first charge attempt, it verifies `CHG_RST_VBAT` and enables `RSTE` in `CURVE_CONFIG`. The NPB manual says a change to `CURVE_CONFIG` takes effect after an AC power cycle, so perform one charger AC cycle after the firmware first enables this setting. Subsequent full/recharge cycles use the NPB threshold without an MCU OFF/ON loop. A lost or invalid pad connection still stops charging and opens the relays. The dashboard displays the charger status reported by the firmware.

While the sequence is `CHARGING` or `CHARGED_WAIT`, firmware reads NPB `READ_IOUT` (`0x0061`) every two seconds. The charger reports hundredths of an amp; firmware converts that value to amps and sends it to the dashboard. This is charger output-current telemetry, separate from the battery-voltage ADC measurement.

CV and CC are loaded from the NPB's read-back settings at startup and again before each automatic charge attempt. Dashboard CV/CC writes are accepted only after firmware reads back the requested value from the charger; the automatic sequence verifies and uses that retained profile instead of restoring a compiled 10 A setting.

## Run

1. Install Python 3 for Windows if it is not already installed.
2. From the project directory, install the serial dependency:

   ```powershell
   py -m pip install -r requirements.txt
   ```

3. Connect the Nucleo board, then launch the dashboard:

   ```powershell
   py tools\windows\charger_dashboard.py
   ```

   After installing the dependency, you can also double-click `tools\windows\run_dashboard.bat`.

4. Select the board's COM port and click **Connect**. The serial settings are 115200 baud, 8 data bits, no parity, one stop bit.

The dashboard currently reads the firmware's human-readable serial output. Keep the existing firmware status format and service prompts enabled for the dashboard to parse the live fields and issue service commands.

## Raspberry Pi 4 Wi-Fi dashboard

The Pi dashboard reads the Pi 4's onboard UART at 115200 baud and serves a live page to devices on the same trusted Wi-Fi/LAN. Wire Pi GPIO14 TXD (physical pin 8) to Nucleo `D0 / PC5 / USART1_RX`; Pi GPIO15 RXD (physical pin 10) to `D1 / PC4 / USART1_TX`; and Pi GND (physical pin 6) to Nucleo GND. These are 3.3 V UART signals; do not connect either board's VCC/3V3 pin to the other. This uses the NUCLEO-G474RE's default D0/D1 routing, so no bridge changes are needed. The existing Windows ST-LINK VCP remains on USART2 at PA2/PA3. Enable the Pi serial hardware and disable the serial console using `sudo raspi-config` → Interface Options → Serial Port, then reboot. Linux exposes the primary UART as `/dev/serial0`. The dashboard tries that device first and retains USB serial adapter support. On Raspberry Pi OS:

```sh
sudo apt update
sudo apt install -y python3-venv
cd ~/NC_PAd
python3 -m venv .venv
.venv/bin/pip install -r requirements.txt
sudo bash tools/pi/install_pi_service.sh
```

The web dashboard has four pages, reachable from the sidebar (a drawer on phones):

- **Overview**: battery voltage, pad polarity, controller and charger state, a 5-minute voltage chart with the 50.4 V limit, relay outputs, charge profile, and recent events.
- **Controls**: an interlock checklist (link, live status, `IDLE`, pad empty, unlocked), CV/CC setpoints with charger read-back, relay selection with confirmation, and the guarded manual charge restart.
- **Charge curve**: everything Mean Well's SBP-001 programmer sets on an NPB-1200-48 over CAN: CC, TC, CV, FV, 2 or 3 stages, stage timeouts, temperature compensation and curve selection. It reads and writes the charger with read-back verification, shows the charger's model and serial number, draws the curve, and opens and saves SBP-001 `.csv` files. Available when Controls CV/CC changes are: `IDLE` with an empty pad, or a manual stop. Writes keep the restart-after-full bit, warn before CV or FV goes above the 50.4 V pack limit, and report when the charger needs an AC power cycle. To try it with no hardware, run `python tools/pi/sim_dashboard.py` on a PC.
- **Charge history**: every charge saved permanently with start, full and stop times, time to full, duration, voltages, peak current, profile and how it ended, plus saved events. Sessions and one-per-minute readings download as CSV.
- **Firmware**: drag-and-drop upload of `NC_PAd.elf`/`.bin`, recovery mode, and step-by-step progress (enter bootloader, erase, write, verify, start). It flashes through the UART bootloader with the pad empty, the controller `IDLE` and the charger reachable over CAN. See [Bootloader/README.md](../Bootloader/README.md).
- **Event log**: the last 1,000 controller and dashboard events with search, source filter, optional status lines, and download.

On Android phones the **NC-Pad app** opens this dashboard full screen and adds the Pi address setting, firmware file picking and log saving. See [tools/android/README.md](../tools/android/README.md).

**Stop charging** appears in the top bar on every page whenever the sequence is active (service key `S`). The charger is switched OFF first, the relays then open, and the controller holds in `MANUAL_STOP` (blue LEDs): it will not restart by itself. While stopped, CV/CC can be changed even with a drone on the pad. **Resume charging** (key `R`) returns to `IDLE`, so the full verification sequence runs again; removing the drone also clears the stop. The dashboard reports success only after the controller confirms the new state. A failed confirmation shows an error, and the charger's AC supply is then the way to stop it.

History is stored on the Pi in `data/history.db` (SQLite, set another path with `NC_PAD_HISTORY_DB`), about 35 MB per year: events, sessions, and one reading per minute. Events and readings older than 400 days are removed; sessions are kept. Raw status and CAN debug lines are not stored. If the file cannot be written, the dashboard keeps working and the Charge history page shows why.

Monitoring needs no PIN. Commands need **Unlock controls** in the top bar; the PIN is kept only for that browser tab. A light/dark theme toggle sits next to it.

Code layout (`tools/pi/dashboard/`): `config.py` (environment settings), `serial_bridge.py` (MCU link and status parsing), `firmware.py` (background update job), `api.py` (`/api/*` endpoints, all commands re-checked against live state), `views.py` (pages), `templates/` and `static/` (CSS, JavaScript, icons; no internet access needed). `tools/pi/pi_dashboard.py` is the entry point the service runs.

The installer enables the dashboard at boot with the fixed control PIN `nc123` and grants the `nc` account serial-device access. Find the Pi's LAN address with `hostname -I`, then open `http://<pi-address>:8080` from a phone or computer on the same network. Check service status with `sudo systemctl status nc-pad-dashboard.service`, or follow logs with `sudo journalctl -u nc-pad-dashboard.service -f`. Keep the Pi on a trusted network and do not forward port 8080 to the public internet. The MCU independently enforces its state, pad-presence, polarity, and charger-operation guards.

It supports the same service settings, relay selection, and guarded manual charge restart as the Windows dashboard.

## WS2812B status strip

Firmware drives all 30 WS2812B pixels in the strip from Nucleo PA9; all pixels show the same status color. The strip is off in ordinary idle/sequence states, blinks green in `CHARGING`, is solid red in `CHARGED_WAIT`, and yellow during retry/fault states or a polarity fault. Power the strip from a regulated external 5 V supply, not the Nucleo. Size the supply for the strip; 30 pixels can draw up to about 1.8 A at full white. Use a 3.3 V to 5 V logic-level buffer (such as 74AHCT125) on DIN, a 330 Ω series resistor near the first pixel, and a 500–1000 µF capacitor across the strip's 5 V/GND supply. Join LED and Nucleo grounds.
