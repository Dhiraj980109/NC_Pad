# Charger dashboard

The dashboard is a Windows desktop application for monitoring the NC_PAd controller over its USB virtual COM port. It displays the parsed ADC voltage, polarity pins, polarity, sequence state, voltage history, charger settings, and the controller's full serial log.

Service buttons send the existing firmware menu commands to read CV/CC/output values or enter CV/CC settings. The buttons are enabled only when the latest reported state is `IDLE` and polarity is `NONE`; the firmware applies the same restriction.

The physical relay controls send the firmware service keys `4` (all relays OFF and resume automatic control), `5` (FORWARD: R1+R4), or `6` (REVERSE: R2+R3). Firmware accepts them only while the sequence is `IDLE` and the pad inputs report empty. Direction changes first confirm the charger is OFF, then switch break-before-make. A manual direction selection suppresses automatic landing start while the pad remains empty; detecting either polarity input forces the relays OFF and returns to automatic control. The dashboard relay indicators show the MCU's GPIO output latch states, not mechanical contact feedback. Flash the updated firmware before using these controls; the buttons remain disabled until relay telemetry is received.

During automatic charging the firmware polls the NPB `CHG_STATUS` CAN command. `FULLM` moves the controller to `CHARGED_WAIT`; the MCU leaves charger operation and the relay path enabled, and waits for the NPB's autonomous restart to clear `FULLM`. Before the first charge attempt, it verifies `CHG_RST_VBAT` and enables `RSTE` in `CURVE_CONFIG`. The NPB manual says a change to `CURVE_CONFIG` takes effect after an AC power cycle, so perform one charger AC cycle after the firmware first enables this setting. Subsequent full/recharge cycles use the NPB threshold without an MCU OFF/ON loop. A lost or invalid pad connection still stops charging and opens the relays. The dashboard displays the charger status reported by the firmware.

CV and CC are loaded from the NPB's read-back settings at startup and again before each automatic charge attempt. Dashboard CV/CC writes are accepted only after firmware reads back the requested value from the charger; the automatic sequence verifies and uses that retained profile instead of restoring a compiled 10 A setting.

## Run

1. Install Python 3 for Windows if it is not already installed.
2. From the project directory, install the serial dependency:

   ```powershell
   py -m pip install -r requirements.txt
   ```

3. Connect the Nucleo board, then launch the dashboard:

   ```powershell
   py tools\charger_dashboard.py
   ```

   After installing the dependency, you can also double-click `run_dashboard.bat` in the project folder.

4. Select the board's COM port and click **Connect**. The serial settings are 115200 baud, 8 data bits, no parity, one stop bit.

The dashboard currently reads the firmware's human-readable serial output. Keep the existing firmware status format and service prompts enabled for the dashboard to parse the live fields and issue service commands.

## Raspberry Pi 4 Wi-Fi dashboard

The Pi dashboard uses the MCU's USB virtual COM port and serves a live page to devices on the same trusted Wi-Fi/LAN. Connect the Nucleo to the Pi using a data-capable USB cable. On Raspberry Pi OS:

```sh
sudo apt update
sudo apt install -y python3-venv
cd ~/NC_PAd/tools
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r ../requirements.txt
export NC_PAD_SERIAL_PORT=/dev/ttyACM0
export NC_PAD_WEB_PIN='choose-a-private-pin'
python pi_dashboard.py
```

Find the Pi's LAN address with `hostname -I`, then open `http://<pi-address>:8080` from a phone or computer on the same network. If the board enumerates at a different device path, set `NC_PAD_SERIAL_PORT` to that path. To view status without remote controls, leave `NC_PAD_WEB_PIN` unset; set a private PIN to enable control buttons. Keep the Pi on a trusted network and do not forward port 8080 to the public internet. The MCU independently enforces its state, pad-presence, polarity, and charger-operation guards.

The page displays ADC voltage, polarity, controller/charger state, CV/CC settings, GPIO relay telemetry, and a voltage history. It supports the same service settings, relay selection, and guarded manual charge restart as the Windows dashboard.

## WS2812B status pixel

Firmware drives one WS2812B data input from Nucleo PA9. The pixel is off in ordinary idle/sequence states, blinks green in `CHARGING`, is solid red in `CHARGED_WAIT`, and yellow during retry/fault states or a polarity fault. For a 5 V powered pixel, use a 3.3 V to 5 V logic-level buffer (such as 74AHCT125) on DIN, a 330 Ω series resistor near the pixel, and a 500–1000 µF capacitor across the pixel's 5 V/GND supply. Join LED and Nucleo grounds. Do not power the LED from the MCU 3.3 V pin.
