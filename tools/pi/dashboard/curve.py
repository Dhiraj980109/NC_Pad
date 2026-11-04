"""NPB-1200-48 charge curve: limits, CURVE_CONFIG bits, the line sent to the MCU,
and the CSV file format of Mean Well's SBP-001 programmer, so files move both ways.
The MCU re-validates every write; these checks exist to give clear messages."""

from __future__ import annotations

import math
import re
from dataclasses import asdict, dataclass, fields

CC_RANGE = (3.6, 18.0)
TC_RANGE = (0.36, 5.4)
VOLTAGE_RANGE = (42.0, 80.0)
TIMEOUT_RANGE = (60, 6000)      # minutes

# SBP-001 file identity for the NPB-1200-48.
FILE_SOFTWARE = "SBP-001"
FILE_SERIES = 17
FILE_MODEL = 3

CONFIG_PRESET = 0x0003
CONFIG_TEMP_COMP = 0x000C
CONFIG_TWO_STAGE = 0x0040
CONFIG_CURVE_ENABLED = 0x0080
CONFIG_CC_TIMEOUT = 0x0100
CONFIG_CV_TIMEOUT = 0x0200
CONFIG_FV_TIMEOUT = 0x0400


def crc8(text: str) -> int:
    """SMBus CRC-8 (polynomial 0x07), matching Curve_Crc8 in the firmware."""
    crc = 0
    for byte in text.encode("ascii"):
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07 if crc & 0x80 else crc << 1) & 0xFF
    return crc


@dataclass(frozen=True)
class Curve:
    cc: float = 18.0            # constant current, A
    tc: float = 1.8             # taper current, A
    cv: float = 57.6            # constant voltage, V
    fv: float = 55.2            # float voltage, V
    stage: int = 3
    cc_timeout: int = 600
    cv_timeout: int = 600
    fv_timeout: int = 600
    cc_timeout_on: bool = False
    cv_timeout_on: bool = False
    fv_timeout_on: bool = False
    temp_comp: int = 1          # 0 off, 1/2/3 = -3/-4/-5 mV per degree C per cell
    preset: int = 0             # 0 user-defined, 1-3 built-in curves
    curve_enabled: bool = True

    @classmethod
    def from_dict(cls, data: object) -> "Curve":
        if not isinstance(data, dict):
            raise ValueError("Curve settings are missing.")
        values = {}
        for field in fields(cls):
            raw = data.get(field.name)
            try:
                if field.type == "bool":
                    if not isinstance(raw, bool):
                        raise TypeError
                    values[field.name] = raw
                elif field.type == "int":
                    values[field.name] = int(raw)
                else:
                    values[field.name] = float(raw)
            except (TypeError, ValueError):
                raise ValueError(f"Invalid value for {field.name}.") from None
            if field.type == "float" and not math.isfinite(values[field.name]):
                raise ValueError(f"Invalid value for {field.name}.")
        return cls(**values)

    @classmethod
    def from_registers(cls, cc: int, tc: int, cv: int, fv: int, cct: int, cvt: int, fvt: int,
                       cfg: int) -> "Curve":
        return cls(
            cc=cc / 100, tc=tc / 100, cv=cv / 100, fv=fv / 100,
            stage=2 if cfg & CONFIG_TWO_STAGE else 3,
            cc_timeout=cct, cv_timeout=cvt, fv_timeout=fvt,
            cc_timeout_on=bool(cfg & CONFIG_CC_TIMEOUT),
            cv_timeout_on=bool(cfg & CONFIG_CV_TIMEOUT),
            fv_timeout_on=bool(cfg & CONFIG_FV_TIMEOUT),
            temp_comp=(cfg & CONFIG_TEMP_COMP) >> 2,
            preset=cfg & CONFIG_PRESET,
            curve_enabled=bool(cfg & CONFIG_CURVE_ENABLED),
        )

    def to_dict(self) -> dict[str, object]:
        return asdict(self)

    def config(self) -> int:
        return (self.preset | self.temp_comp << 2
                | (CONFIG_TWO_STAGE if self.stage == 2 else 0)
                | (CONFIG_CURVE_ENABLED if self.curve_enabled else 0)
                | (CONFIG_CC_TIMEOUT if self.cc_timeout_on else 0)
                | (CONFIG_CV_TIMEOUT if self.cv_timeout_on else 0)
                | (CONFIG_FV_TIMEOUT if self.fv_timeout_on else 0))

    def to_line(self) -> str:
        """The write line: raw register values, then '*' and the CRC-8 in hex."""
        body = " ".join(str(v) for v in (
            round(self.cc * 100), round(self.tc * 100), round(self.cv * 100), round(self.fv * 100),
            self.cc_timeout, self.cv_timeout, self.fv_timeout, self.config()))
        return f"{body}*{crc8(body):02X}"

    def problems(self) -> list[str]:
        """Reasons the charger must not be given this curve."""
        found = []

        def check(name: str, value: float, limits: tuple[float, float], unit: str) -> None:
            if not limits[0] <= value <= limits[1]:
                found.append(f"{name} must be {limits[0]:g}–{limits[1]:g} {unit}.")

        check("CC", self.cc, CC_RANGE, "A")
        check("TC", self.tc, TC_RANGE, "A")
        check("CV", self.cv, VOLTAGE_RANGE, "V")
        check("FV", self.fv, VOLTAGE_RANGE, "V")
        if self.tc > self.cc:
            found.append("TC cannot be above CC.")
        if self.fv > self.cv:
            found.append("FV cannot be above CV.")
        for name, value in (("CC", self.cc_timeout), ("CV", self.cv_timeout), ("Float", self.fv_timeout)):
            check(f"{name} timeout", value, TIMEOUT_RANGE, "minutes")
        if self.stage not in (2, 3):
            found.append("Stage must be 2 or 3.")
        if self.stage == 2 and self.fv_timeout_on:
            found.append("A 2-stage curve has no float timeout.")
        if self.temp_comp not in range(4):
            found.append("Temperature compensation must be 0–3.")
        if self.preset not in range(4):
            found.append("Curve selection must be 0–3.")
        return found

    def warnings(self, pack_max_v: float) -> list[str]:
        """Valid for the charger, but dangerous or disruptive on this pad."""
        found = []
        for name, value in (("CV", self.cv), ("FV", self.fv)):
            if value > pack_max_v:
                found.append(f"{name} {value:.2f} V is above the {pack_max_v:g} V pack limit and "
                             "would overcharge the pack.")
        if not self.curve_enabled:
            found.append("Curve mode off stops NC-Pad charging: the start sequence needs it for "
                         "automatic restart and will abort.")
        return found


def _number(values: dict[str, str], key: str) -> float:
    try:
        return float(values[key])
    except (KeyError, ValueError):
        raise ValueError(f"The file has no valid {key} value.") from None


def _flag(values: dict[str, str], key: str) -> bool:
    text = values.get(key, "").strip().lower()
    if text not in ("true", "false"):
        raise ValueError(f"The file has no valid {key} value.")
    return text == "true"


def parse_csv(text: str) -> tuple[Curve, str, str]:
    """Reads an SBP-001 file: 'Key=,Value,' rows. Returns (curve, client, project)."""
    values = {}
    for line in text.splitlines():
        match = re.match(r"\s*([^=]+)=,([^,]*)", line)
        if match:
            values[match.group(1).strip()] = match.group(2).strip()
    if values.get("Software Name") != FILE_SOFTWARE:
        raise ValueError("This is not an SBP-001 file.")
    if _number(values, "Series") != FILE_SERIES or _number(values, "Model") != FILE_MODEL:
        raise ValueError("This file is for a different charger model, not the NPB-1200-48.")
    curve = Curve(
        cc=_number(values, "CC Setting"), tc=_number(values, "TC Setting"),
        cv=_number(values, "CV Setting"), fv=_number(values, "FV Setting"),
        stage=int(_number(values, "Stage")),
        cc_timeout=int(_number(values, "CC Timeout")),
        cv_timeout=int(_number(values, "CV Timeout")),
        fv_timeout=int(_number(values, "FV Timeout")),
        cc_timeout_on=_flag(values, "CC Timeout Check"),
        cv_timeout_on=_flag(values, "CV Timeout Check"),
        fv_timeout_on=_flag(values, "FV Timeout Check"),
        temp_comp=int(_number(values, "Temperature Compensation")),
        preset=int(_number(values, "Curve Define")),
        curve_enabled=_number(values, "Curve Disable") == 0,
    )
    return curve, values.get("Client Name", ""), values.get("Project Name", "")


def _voltage_text(value: float) -> str:
    """The SBP-001 writes one decimal; keep a second one when it carries a value."""
    return f"{value:.1f}" if round(value * 100) % 10 == 0 else f"{value:.2f}"


def _clean(text: str) -> str:
    return re.sub(r"[,\r\n]", " ", text).strip()


def to_csv(curve: Curve, client: str, project: str) -> str:
    rows = [
        f"Software Name=,{FILE_SOFTWARE},",
        "Software Version=,NC-Pad dashboard",
        f"Series=,{FILE_SERIES},",
        f"Model=,{FILE_MODEL},",
        f"Client Name=,{_clean(client)},",
        f"Project Name=,{_clean(project)},",
        f"Stage=,{curve.stage},",
        f"CC Setting=,{curve.cc:06.2f},",
        f"TC Setting=,{curve.tc:06.2f},",
        f"CV Setting=,{_voltage_text(curve.cv)},",
        f"FV Setting=,{_voltage_text(curve.fv)},",
        f"CC Timeout Check=,{curve.cc_timeout_on},",
        f"CC Timeout=,{curve.cc_timeout},",
        f"CV Timeout Check=,{curve.cv_timeout_on},",
        f"CV Timeout=,{curve.cv_timeout},",
        f"FV Timeout Check=,{curve.fv_timeout_on},",
        f"FV Timeout=,{curve.fv_timeout},",
        f"Temperature Compensation=,{curve.temp_comp},",
        f"Curve Define=,{curve.preset},",
        f"Curve Disable=,{0 if curve.curve_enabled else 1},",
    ]
    return "\r\n".join(rows) + "\r\n"
