"""Runs the dashboard on a PC against a simulated MCU and NPB-1200-48, for trying
the pages with no hardware. Nothing here touches a real charger or the Pi.

    python tools/pi/sim_dashboard.py          # http://127.0.0.1:8090, PIN nc123
"""

from __future__ import annotations

import queue
import random
import threading
import time

import serial

from dashboard import create_app
from dashboard.config import Settings
from dashboard.curve import crc8

WRITABLE_CONFIG = 0x07CF
PORT = 8090
PIN = "nc123"


class SimMcu:
    """Stands in for serial.Serial and answers like Core/Src/main.c."""

    def __init__(self, *_args, **_kwargs) -> None:
        self.is_open = True
        self.out: queue.Queue[bytes] = queue.Queue()
        self.state = "IDLE"
        self.polarity = "NONE"
        self.fail_register: str | None = None
        self.registers = {"cc": 1000, "tc": 100, "cv": 5040, "fv": 4800, "cct": 600, "cvt": 600,
                          "fvt": 600, "cfg": 0x0884 | 0x0800}
        self.awaiting_line = False
        self.line = b""
        threading.Thread(target=self._status, daemon=True).start()

    # serial.Serial surface used by the bridge
    def readline(self) -> bytes:
        try:
            return self.out.get(timeout=0.25)
        except queue.Empty:
            return b""

    def write(self, data: bytes) -> int:
        for byte in data:
            if self.awaiting_line:
                if byte in b"\r\n":
                    self.awaiting_line = False
                    threading.Thread(target=self._write_curve, args=(self.line.decode(),), daemon=True).start()
                else:
                    self.line += bytes([byte])
            else:
                self._key(chr(byte))
        return len(data)

    def flush(self) -> None:
        pass

    def close(self) -> None:
        self.is_open = False

    def _print(self, text: str) -> None:
        self.out.put(text.encode() + b"\r\n")

    def _status(self) -> None:
        while self.is_open:
            r = self.registers
            self._print(f"ADC raw: {random.randint(10, 14):4} | Voltage: 0.120 V | PB0: 1 PB1: 1 | "
                        f"Polarity: {self.polarity:<16} | State: {self.state} | Relays: R1=0 R2=0 R3=0 R4=0 | "
                        f"Relay mode: AUTO | Charger: UNKNOWN | VDDA: 3.300 V | "
                        f"Profile: CV={r['cv'] / 100:.2f} V CC={r['cc'] / 100:.2f} A")
            time.sleep(0.5)

    def _gate(self) -> bool:
        return self.state == "MANUAL_STOP" or (self.state == "IDLE" and self.polarity == "NONE")

    def _key(self, key: str) -> None:
        if key == "C" and self._gate():
            threading.Thread(target=self._report, daemon=True).start()
        elif key == "W" and self._gate():
            threading.Thread(target=self._ready, daemon=True).start()

    def _ready(self) -> None:
        time.sleep(0.2)
        self.line = b""
        self.awaiting_line = True
        self._print("[CURVE] READY")

    def _report(self) -> None:
        time.sleep(0.8)
        r = self.registers
        self._print("[NPB-ID] model=NPB-1200-48 |mfr=MEANWELL    |date=230601|serial=RB2306000123|rev=010203040506")
        self._print(f"[CURVE] READ OK cc={r['cc']} tc={r['tc']} cv={r['cv']} fv={r['fv']} cct={r['cct']} "
                    f"cvt={r['cvt']} fvt={r['fvt']} cfg={r['cfg']} status=1 restart=5000")

    def _write_curve(self, line: str) -> None:
        body, _, crc = line.partition("*")
        if len(crc) != 2 or int(crc, 16) != crc8(body):
            self._print("[CURVE] WRITE REFUSED bad line or CRC")
        else:
            time.sleep(0.8)
            names = ("cc", "tc", "cv", "fv", "cct", "cvt", "fvt", "cfg")
            values = dict(zip(names, (int(v) for v in body.split())))
            config = (self.registers["cfg"] & ~WRITABLE_CONFIG) | (values["cfg"] & WRITABLE_CONFIG)
            power_cycle = config != self.registers["cfg"]
            for name in ("cc", "cv", "fv", "tc", "cfg", "cct", "cvt", "fvt"):
                if name == self.fail_register:
                    self._print(f"[CURVE] WRITE FAIL {name.upper()}")
                    self._report()
                    return
                self.registers[name] = config if name == "cfg" else values[name]
            self._print(f"[CURVE] WRITE OK power_cycle={int(power_cycle)}")
        self._report()


def main() -> None:
    serial.Serial = SimMcu
    app = create_app(Settings(serial_port="simulated-mcu", web_pin=PIN, web_port=PORT))
    print(f"Simulated NC-Pad dashboard: http://127.0.0.1:{PORT}  (PIN {PIN})")
    app.run(host="127.0.0.1", port=PORT, threaded=True)


if __name__ == "__main__":
    main()
