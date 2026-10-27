"""Background firmware update through the UART bootloader (see pi_flash.py)."""

from __future__ import annotations

import threading
import time

import serial

import pi_flash

from .config import Settings
from .serial_bridge import SerialBridge


class FirmwareJob:
    """Runs one firmware update at a time while the serial bridge has
    released the port, and keeps the result of the last one."""

    def __init__(self, bridge: SerialBridge, settings: Settings) -> None:
        self.bridge = bridge
        self.settings = settings
        self.lock = threading.Lock()
        self.state: dict[str, object] = {"status": "idle", "message": "", "progress": 0,
                                         "filename": None, "size": None, "recover": False,
                                         "started": None, "finished": None, "log": []}

    def snapshot(self) -> dict[str, object]:
        with self.lock:
            return dict(self.state, log=list(self.state["log"]))

    @property
    def running(self) -> bool:
        with self.lock:
            return self.state["status"] == "running"

    def _log(self, line: str) -> None:
        with self.lock:
            log = self.state["log"]
            log.append({"t": time.time(), "text": line})
            del log[:-50]
            self.state["message"] = line

    def _progress(self, done: int, total: int) -> None:
        with self.lock:
            self.state["progress"] = done * 100 // total
            self.state["message"] = f"Writing {done * 100 // total}% ({done}/{total} bytes)"

    def start(self, image: bytes, filename: str, recover: bool) -> None:
        with self.lock:
            if self.state["status"] == "running":
                raise RuntimeError("A firmware update is already running.")
            self.state = {"status": "running", "message": "Starting firmware update...",
                          "progress": 0, "filename": filename, "size": len(image),
                          "recover": recover, "started": time.time(), "finished": None, "log": []}
        threading.Thread(target=self._run, args=(image, recover), daemon=True, name="firmware").start()

    def _device(self) -> str:
        if self.settings.serial_port:
            return self.settings.serial_port
        device = str(self.bridge.snapshot(log_lines=0).get("device", ""))
        return device if device.startswith("/dev/") else "/dev/serial0"

    def _run(self, image: bytes, recover: bool) -> None:
        device = self._device()
        status, message = "failed", ""
        try:
            self.bridge.pause("Firmware update started; serial monitor paused")
            try:
                pi_flash.flash(device, image, recover, log=self._log, progress=self._progress)
                status, message = "done", "Firmware updated and the app is running."
            finally:
                self.bridge.resume("Firmware update finished; serial monitor resumed")
        except (pi_flash.FlashError, serial.SerialException, OSError, RuntimeError) as exc:
            message = str(exc)
        with self.lock:
            self.state["status"] = status
            self.state["message"] = message
            self.state["finished"] = time.time()
            self.state["log"].append({"t": time.time(), "text": message})
