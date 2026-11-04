"""Serial link to the NC_PAd MCU: reads and parses its status output, and
sends service-menu commands. The MCU's own safety checks stay authoritative."""

from __future__ import annotations

import glob
import os
import re
import threading
import time
from collections import deque

import serial

from .config import Settings
from .curve import Curve
from .history import History

STATUS_RE = re.compile(
    r"ADC raw:\s*(\d+)\s*\|\s*Voltage:\s*(-?[\d.]+)\s*V\s*\|\s*"
    r"PB0:\s*([01])\s+PB1:\s*([01])\s*\|\s*Polarity:\s*(.*?)\s*\|\s*"
    r"State:\s*([A-Z_]+)"
    r"(?:\s*\|\s*Relays:\s*R1=([01])\s+R2=([01])\s+R3=([01])\s+R4=([01])"
    r"\s*\|\s*Relay mode:\s*(AUTO|MANUAL))?"
    r"(?:\s*\|\s*Charger:\s*(FULL|NOT_FULL|UNKNOWN))?"
)
CV_RE = re.compile(r"CV Setting:\s*([\d.]+)\s*V")
CC_RE = re.compile(r"CC Setting:\s*([\d.]+)\s*A")
OUTPUT_V_RE = re.compile(r"Output Voltage:\s*([\d.]+)\s*V")
OUTPUT_I_RE = re.compile(r"Output Current:\s*([\d.]+)\s*A")
# CV/CC targets: on every status line (firmware with "| Profile: ..."), at boot
# ("Target charge profile: CV=.. V, CC=.. A") and when changed ("[PROFILE] ...").
PROFILE_RE = re.compile(r"(?:Profile|Target charge profile):\s*CV=([\d.]+)\s*V,?\s*CC=([\d.]+)\s*A")
PROFILE_CV_SAVED_RE = re.compile(r"Charge voltage target saved:\s*([\d.]+)\s*V")
PROFILE_CC_SAVED_RE = re.compile(r"Charge current target saved:\s*([\d.]+)\s*A")
CURVE_READ_RE = re.compile(
    r"\[CURVE\] READ OK cc=(\d+) tc=(\d+) cv=(\d+) fv=(\d+) cct=(\d+) cvt=(\d+) fvt=(\d+) "
    r"cfg=(\d+) status=(\d+) restart=(\d+)")
CURVE_WRITE_RE = re.compile(r"\[CURVE\] WRITE (OK|FAIL|REFUSED)\s*(.*)")
NPB_ID_RE = re.compile(r"\[NPB-ID\] (.*)")
CHARGING_STATES = ("CHARGING", "CHARGED_WAIT")
NOT_STOPPABLE_STATES = ("IDLE", "MANUAL_STOP", "FAULT_LATCHED", "UNKNOWN")

STATUS_FRESH_S = 3.0
CURVE_REPORT_S = 8.0          # identity + curve reads, or their timeouts
CURVE_PROMPT_S = 6.0          # the MCU first confirms the charger OFF
CURVE_WRITE_S = 15.0          # model check plus up to 8 verified registers
LOG_LINES = 1000
HISTORY_POINTS = 600          # 5 minutes at the MCU's 500 ms status period


def status_fresh(state: dict[str, object]) -> bool:
    updated = state.get("updated")
    return isinstance(updated, (int, float)) and time.time() - float(updated) < STATUS_FRESH_S


def controls_allowed(state: dict[str, object]) -> bool:
    """Service commands need the MCU connected, IDLE, and the pad empty."""
    return bool(state.get("connected") and state.get("controller_state") == "IDLE"
                and state.get("polarity") == "NONE")


def settings_allowed(state: dict[str, object]) -> bool:
    """CV/CC changes: as above, or held in a manual stop with a drone on the pad
    (relays open, charger OFF, the sequence cannot start)."""
    return controls_allowed(state) or bool(state.get("connected")
                                           and state.get("controller_state") == "MANUAL_STOP")


def stop_allowed(state: dict[str, object]) -> bool:
    """A manual stop applies to every state where the sequence is active."""
    return bool(state.get("connected")
                and state.get("controller_state") not in NOT_STOPPABLE_STATES)


class SerialBridge:
    def __init__(self, settings: Settings, history: History | None = None) -> None:
        self.settings = settings
        self.recorder = history
        self.lock = threading.RLock()
        self.condition = threading.Condition(self.lock)
        self.port: serial.Serial | None = None
        self.paused = False                      # port released for a firmware update
        self.pause_ack = threading.Event()       # set by the reader thread once it let go
        self.lines: deque[dict[str, object]] = deque(maxlen=LOG_LINES)
        self.history: deque[dict[str, float]] = deque(maxlen=HISTORY_POINTS)
        self.last_voltage_prompt_at = 0.0
        self.last_current_prompt_at = 0.0
        self.last_cv_readback_at = 0.0
        self.last_cc_readback_at = 0.0
        self.curve_lock = threading.Lock()       # one curve transaction at a time
        self.last_curve_ready_at = 0.0
        self.last_curve_report_at = 0.0
        self.last_curve_read_failed_at = 0.0
        self.last_curve_result: tuple[float, str, str] = (0.0, "", "")
        self.state: dict[str, object] = {
            "connected": False, "device": settings.serial_description, "raw": None,
            "last_rx": None,
            "voltage": None, "pb0": None, "pb1": None, "polarity": "UNKNOWN",
            "controller_state": "UNKNOWN", "relays": None, "relay_mode": "UNKNOWN",
            "charger": "UNKNOWN", "cv": None, "cc": None, "cv_target": None, "cc_target": None,
            "output_voltage": None, "output_current": None, "updated": None,
            "curve": None, "npb_identity": None,
        }
        self._thread: threading.Thread | None = None

    def start(self) -> None:
        if self._thread is None:
            self._thread = threading.Thread(target=self._run, daemon=True, name="mcu-serial")
            self._thread.start()

    # -- reader thread -------------------------------------------------------

    def _candidates(self) -> list[str]:
        if self.settings.serial_port:
            return [self.settings.serial_port]
        return ((["/dev/serial0"] if os.path.exists("/dev/serial0") else []) +
                sorted(glob.glob("/dev/ttyUSB*")) + sorted(glob.glob("/dev/ttyACM*")))

    def _run(self) -> None:
        baud = self.settings.baud_rate
        while True:
            if self.paused:
                if self.port is not None:
                    try:
                        self.port.close()
                    except (serial.SerialException, OSError):
                        pass
                    self.port = None
                    with self.condition:
                        self.state["connected"] = False
                self.pause_ack.set()
                time.sleep(0.1)
                continue
            if self.port is None or not self.port.is_open:
                connected = False
                last_error = "No serial device found (/dev/serial0, /dev/ttyUSB*, or /dev/ttyACM*)"
                for device in self._candidates():
                    try:
                        self.port = serial.Serial(device, baud, timeout=0.25, write_timeout=1)
                        with self.condition:
                            self.state["connected"] = True
                            self.state["device"] = device
                            self.state["last_rx"] = None
                            self._add_line(f"Connected to {device} at {baud} baud", "web")
                        connected = True
                        break
                    except (serial.SerialException, OSError) as exc:
                        last_error = str(exc)
                if not connected:
                    with self.condition:
                        self.state["connected"] = False
                        self.state["device"] = self.settings.serial_description
                        self.state["error"] = last_error
                    time.sleep(3)
                    continue
            try:
                raw = self.port.readline()
                if raw:
                    self._process(raw.decode("utf-8", errors="replace").strip())
            except (serial.SerialException, OSError) as exc:
                with self.condition:
                    self._add_line(f"Serial error: {exc}", "web")
                    self.state["connected"] = False
                try:
                    self.port.close()
                except (serial.SerialException, OSError, AttributeError):
                    pass
                self.port = None

    def _add_line(self, text: str, source: str = "mcu") -> None:
        self.lines.append({"t": time.time(), "source": source, "text": text})
        self.condition.notify_all()
        if self.recorder:
            self.recorder.on_line(text, source)

    def _process(self, line: str) -> None:
        if not line:
            return
        with self.condition:
            self.state["last_rx"] = time.time()
            match = STATUS_RE.search(line)
            if match:
                (raw, voltage, pb0, pb1, polarity, state, r1, r2, r3, r4,
                 relay_mode, charger) = match.groups()
                self.state.update({
                    "raw": int(raw), "voltage": float(voltage), "pb0": int(pb0), "pb1": int(pb1),
                    "polarity": polarity.strip().split(" ", 1)[0],
                    "controller_state": state,
                    "relays": [int(r1), int(r2), int(r3), int(r4)] if r1 is not None else None,
                    "relay_mode": relay_mode or "UNKNOWN", "charger": charger or "UNKNOWN",
                    "updated": time.time(),
                })
                self.history.append({"time": time.time(), "voltage": float(voltage)})
                # Charger output readings only mean something while charging.
                if state not in CHARGING_STATES:
                    self.state.update(output_voltage=None, output_current=None)
            profile = PROFILE_RE.search(line)
            if profile:
                self.state.update(cv_target=float(profile.group(1)), cc_target=float(profile.group(2)))
            if match and self.recorder:
                self.recorder.on_status(self.state)
            for pattern, key in ((CV_RE, "cv"), (CC_RE, "cc"),
                                 (PROFILE_CV_SAVED_RE, "cv_target"), (PROFILE_CC_SAVED_RE, "cc_target"),
                                 (OUTPUT_V_RE, "output_voltage"), (OUTPUT_I_RE, "output_current")):
                found = pattern.search(line)
                if found:
                    self.state[key] = float(found.group(1))
                    if key == "cv":
                        self.last_cv_readback_at = time.monotonic()
                    elif key == "cc":
                        self.last_cc_readback_at = time.monotonic()
            self._process_curve(line)
            if "Enter voltage in V" in line:
                self.last_voltage_prompt_at = time.monotonic()
            elif "Enter current in A" in line:
                self.last_current_prompt_at = time.monotonic()
            self._add_line(line)

    def _process_curve(self, line: str) -> None:
        identity = NPB_ID_RE.search(line)
        if identity:
            pairs = (part.split("=", 1) for part in identity.group(1).split("|") if "=" in part)
            self.state["npb_identity"] = {key: value.strip() for key, value in pairs}
        report = CURVE_READ_RE.search(line)
        if report:
            *registers, status, restart = (int(value) for value in report.groups())
            self.state["curve"] = dict(Curve.from_registers(*registers).to_dict(), status=status,
                                       restart_v=restart / 100, config=registers[-1])
            self.last_curve_report_at = time.monotonic()
        elif "[CURVE] READ FAIL" in line:
            self.last_curve_read_failed_at = time.monotonic()
        elif "[CURVE] READY" in line:
            self.last_curve_ready_at = time.monotonic()
        else:
            result = CURVE_WRITE_RE.search(line)
            if result:
                self.last_curve_result = (time.monotonic(), result.group(1), result.group(2).strip())

    # -- public API ----------------------------------------------------------

    def snapshot(self, log_lines: int = 200) -> dict[str, object]:
        with self.lock:
            result = dict(self.state)
            result["history"] = list(self.history)
            result["log"] = list(self.lines)[-log_lines:] if log_lines else []
            return result

    def log(self) -> list[dict[str, object]]:
        with self.lock:
            return list(self.lines)

    def note(self, text: str) -> None:
        """Adds a dashboard event to the controller log."""
        with self.condition:
            self._add_line(text, "web")

    def pause(self, reason: str) -> None:
        """Closes the port so another user (the firmware updater) can open it."""
        with self.condition:
            self.pause_ack.clear()
            self.paused = True
            self._add_line(reason, "web")
        # The reader thread acknowledges at the top of its loop: after at most
        # one readline timeout, or its 3 s reconnect back-off.
        if not self.pause_ack.wait(timeout=5.0):
            self.resume("Serial monitor resumed")
            raise RuntimeError("Serial monitor did not release the port")

    def resume(self, reason: str) -> None:
        with self.condition:
            self.paused = False
            self._add_line(reason, "web")

    def wait_for(self, predicate, timeout: float) -> bool:
        """Waits until predicate(state) is true; False if `timeout` s pass first."""
        deadline = time.monotonic() + timeout
        with self.condition:
            while not predicate(self.state):
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return False
                self.condition.wait(timeout=remaining)
            return True

    def _write(self, data: bytes) -> None:
        if self.port is None or not self.port.is_open:
            raise RuntimeError("MCU serial connection is not available")
        self.port.write(data)
        self.port.flush()

    def _wait_until(self, predicate, timeout: float, message: str) -> None:
        deadline = time.monotonic() + timeout
        while not predicate():
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(message)
            self.condition.wait(timeout=remaining)

    def _wait_curve_report(self, started_at: float) -> None:
        self._wait_until(lambda: max(self.last_curve_report_at, self.last_curve_read_failed_at) >= started_at,
                         CURVE_REPORT_S, "Timed out waiting for the charger curve report")
        if self.last_curve_report_at < started_at:
            raise ValueError("The charger did not answer the curve read. Check the CAN link.")

    def curve_read(self) -> dict[str, object]:
        """Asks the MCU for the charger's curve and identity."""
        if not self.curve_lock.acquire(blocking=False):
            raise RuntimeError("Another charger read or write is already running.")
        try:
            with self.condition:
                if not self.state["connected"] or self.port is None:
                    raise RuntimeError("MCU serial connection is not available")
                started_at = time.monotonic()
                self._write(b"C")
                self._add_line("Sent curve read", "web")
                self._wait_curve_report(started_at)
                return dict(self.state["curve"])
        finally:
            self.curve_lock.release()

    def curve_write(self, line: str) -> bool:
        """Sends a write line only after the MCU's prompt: outside that prompt its
        digits would be menu keys. Returns True if the charger needs an AC power
        cycle. Raises ValueError with the MCU's reason when it refuses or fails."""
        if not self.curve_lock.acquire(blocking=False):
            raise RuntimeError("Another charger read or write is already running.")
        try:
            with self.condition:
                if not self.state["connected"] or self.port is None:
                    raise RuntimeError("MCU serial connection is not available")
                started_at = time.monotonic()
                self._write(b"W")
                self._add_line("Sent curve write", "web")
                self._wait_until(lambda: self.last_curve_ready_at >= started_at or
                                 self.last_curve_result[0] >= started_at,
                                 CURVE_PROMPT_S, "Timed out waiting for the MCU curve prompt")
                if self.last_curve_ready_at >= started_at:
                    self._write(line.encode("ascii") + b"\r")
                    self._add_line(f"Entered curve {line}", "web")
                    self._wait_until(lambda: self.last_curve_result[0] >= started_at,
                                     CURVE_WRITE_S, "Timed out waiting for the curve write result")
                _, outcome, detail = self.last_curve_result
                # The MCU reports the curve after every write, even a failed one.
                try:
                    self._wait_curve_report(started_at)
                except (TimeoutError, ValueError):
                    if outcome == "OK":
                        raise
                if outcome == "REFUSED":
                    raise ValueError(f"The MCU refused the curve: {detail}. Nothing was changed.")
                if outcome == "FAIL":
                    raise ValueError(f"The write stopped at {detail}; earlier settings were changed. "
                                     "The Charger column shows what the charger now holds.")
                return detail.endswith("=1")
        finally:
            self.curve_lock.release()

    def command(self, key: str, value: float | None = None) -> None:
        """Sends a service-menu key; for CV/CC ('1'/'2') also answers the MCU's
        prompt with `value` and waits for the charger read-back."""
        with self.condition:
            if not self.state["connected"] or self.port is None:
                raise RuntimeError("MCU serial connection is not available")
            prompt_started_at = time.monotonic()
            self._write(key.encode("ascii"))
            self._add_line(f"Sent service command {key}", "web")
            if value is None:
                return
            deadline = time.monotonic() + 6.0
            while time.monotonic() < deadline:
                prompt_at = self.last_voltage_prompt_at if key == "1" else self.last_current_prompt_at
                if prompt_at >= prompt_started_at:
                    verify_started_at = time.monotonic()
                    self._write(f"{value:.2f}\r".encode("ascii"))
                    self._add_line(f"Entered {value:.2f}", "web")
                    verified_key = "cv" if key == "1" else "cc"
                    readback_attr = "last_cv_readback_at" if key == "1" else "last_cc_readback_at"
                    verify_deadline = time.monotonic() + 5.0
                    while time.monotonic() < verify_deadline:
                        reported = self.state.get(verified_key)
                        if getattr(self, readback_attr) >= verify_started_at and isinstance(reported, (float, int)):
                            if abs(float(reported) - value) > 0.011:
                                raise ValueError(f"Charger read-back is {reported:.2f}; requested {value:.2f} was not accepted.")
                            return
                        self.condition.wait(timeout=max(0.0, verify_deadline - time.monotonic()))
                    raise TimeoutError("Timed out waiting for charger CV/CC read-back")
                remaining = deadline - time.monotonic()
                self.condition.wait(timeout=max(0.0, remaining))
            raise TimeoutError("Timed out waiting for the MCU service prompt")
