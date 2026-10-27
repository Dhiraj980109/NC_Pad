"""Dashboard settings, read from the environment set by install_pi_service.sh."""

from __future__ import annotations

import os
from dataclasses import dataclass

AUTO_DETECT = "auto-detect (/dev/serial0, /dev/ttyUSB*, /dev/ttyACM*)"


@dataclass(frozen=True)
class Settings:
    serial_port: str = ""          # empty = auto-detect
    web_pin: str = ""              # empty = monitoring only, controls disabled
    web_port: int = 8080
    baud_rate: int = 115200
    max_upload_bytes: int = 8 * 1024 * 1024   # firmware ELF with debug info

    @classmethod
    def from_env(cls) -> "Settings":
        return cls(
            serial_port=os.environ.get("NC_PAD_SERIAL_PORT", "").strip(),
            web_pin=os.environ.get("NC_PAD_WEB_PIN", ""),
            web_port=int(os.environ.get("NC_PAD_WEB_PORT", "8080")),
        )

    @property
    def serial_description(self) -> str:
        return self.serial_port or AUTO_DETECT
