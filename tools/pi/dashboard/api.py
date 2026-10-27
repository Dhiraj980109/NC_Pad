"""JSON API used by the dashboard pages. Every command is re-checked here
against the live MCU state; the MCU's own interlocks still have the final say."""

from __future__ import annotations

import hmac
import os
import tempfile
from dataclasses import dataclass

import serial
from flask import Blueprint, current_app, jsonify, request

from ncbl_image import ImageError, load_app

from .config import Settings
from .firmware import FirmwareJob
from .serial_bridge import SerialBridge, controls_allowed, status_fresh

api = Blueprint("api", __name__, url_prefix="/api")

PIN_HEADER = "X-NC-Pad-Pin"
CV_RANGE = (42.0, 80.0)
CC_RANGE = (0.0, 18.0)
MANUAL_START_MAX_V = 50.4


@dataclass
class Services:
    settings: Settings
    bridge: SerialBridge
    firmware: FirmwareJob


def services() -> Services:
    return current_app.extensions["ncpad"]


def error(message: str, status: int):
    return jsonify(ok=False, error=message), status


def check_pin() -> str | None:
    """Returns an error message, or None when the request carries the control PIN."""
    pin = services().settings.web_pin
    if not pin:
        return "Remote controls are disabled: set NC_PAD_WEB_PIN on the Pi. Monitoring remains available."
    if not hmac.compare_digest(request.headers.get(PIN_HEADER, ""), pin):
        return "Unlock controls with the control PIN first."
    return None


# -- monitoring -------------------------------------------------------------

@api.get("/state")
def state():
    s = services()
    return jsonify(dict(s.bridge.snapshot(), firmware=s.firmware.snapshot(),
                        controls_enabled=bool(s.settings.web_pin)))


@api.get("/logs")
def logs():
    return jsonify(lines=services().bridge.log())


@api.post("/auth")
def auth():
    problem = check_pin()
    if problem:
        return error(problem, 403)
    return jsonify(ok=True, message="Controls unlocked.")


# -- service commands ---------------------------------------------------------

@api.post("/command")
def command():
    problem = check_pin()
    if problem:
        return error(problem, 403)
    s = services()
    key = str((request.get_json(silent=True) or {}).get("key", ""))
    st = s.bridge.snapshot(log_lines=0)
    if key == "7":
        if not (st.get("controller_state") == "CHARGED_WAIT"
                and st.get("polarity") in ("FORWARD", "REVERSE")
                and isinstance(st.get("voltage"), (int, float))
                and float(st["voltage"]) < MANUAL_START_MAX_V):
            return error("Manual restart requires CHARGED_WAIT, a valid pack polarity, "
                         f"and pack voltage below {MANUAL_START_MAX_V} V.", 409)
    elif key in ("3", "4", "5", "6"):
        if not controls_allowed(st):
            return error("This command is available only when the MCU reports IDLE and the pad is empty.", 409)
        if key in ("4", "5", "6") and st.get("relays") is None:
            return error("Relay telemetry is missing. Update MCU firmware before controlling relays.", 409)
    else:
        return error("Unsupported command.", 400)
    try:
        s.bridge.command(key)
    except (RuntimeError, serial.SerialException, OSError) as exc:
        return error(str(exc), 503)
    return jsonify(ok=True, message="Command sent to the MCU.")


@api.post("/profile")
def profile():
    problem = check_pin()
    if problem:
        return error(problem, 403)
    s = services()
    body = request.get_json(silent=True) or {}
    key = str(body.get("key", ""))
    try:
        value = float(body.get("value"))
    except (TypeError, ValueError):
        return error("Enter a numeric setting.", 400)
    limits = {"1": CV_RANGE, "2": CC_RANGE}.get(key)
    if limits is None or not limits[0] <= value <= limits[1]:
        return error(f"CV must be {CV_RANGE[0]:g}–{CV_RANGE[1]:g} V and CC {CC_RANGE[0]:g}–{CC_RANGE[1]:g} A.", 400)
    if not controls_allowed(s.bridge.snapshot(log_lines=0)):
        return error("Profile changes require MCU IDLE state and an empty pad.", 409)
    try:
        s.bridge.command(key, value)
    except TimeoutError as exc:
        return error(str(exc), 504)
    except ValueError as exc:
        return error(str(exc), 502)
    except (RuntimeError, serial.SerialException, OSError) as exc:
        return error(str(exc), 503)
    name = "CV" if key == "1" else "CC"
    unit = "V" if key == "1" else "A"
    return jsonify(ok=True, message=f"{name} set to {value:.2f} {unit} and confirmed by the charger.")


# -- firmware -----------------------------------------------------------------

@api.post("/firmware")
def firmware_upload():
    problem = check_pin()
    if problem:
        return error(problem, 403)
    s = services()
    upload = request.files.get("file")
    if upload is None or not upload.filename:
        return error("Choose NC_PAd.elf or NC_PAd.bin to upload.", 400)
    if not upload.filename.lower().endswith((".elf", ".bin")):
        return error("Firmware must be an .elf or .bin file.", 400)
    if s.firmware.running:
        return error("A firmware update is already running.", 409)

    # Same checks as pi_flash.py: linked for 0x08008000, plausible vectors, fits the slot.
    fd, path = tempfile.mkstemp(suffix=os.path.splitext(upload.filename)[1])
    try:
        with os.fdopen(fd, "wb") as f:
            upload.save(f)
        image = load_app(path)
    except (OSError, ImageError) as exc:
        return error(f"Rejected {upload.filename}: {str(exc).replace(path, upload.filename)}", 400)
    finally:
        os.unlink(path)

    recover = request.form.get("recover") == "1"
    if not recover:
        st = s.bridge.snapshot(log_lines=0)
        if not (status_fresh(st) and controls_allowed(st)):
            return error("Firmware update needs live status with the MCU IDLE and the pad empty. "
                         "Use recovery mode only if the app is not running.", 409)
    try:
        s.firmware.start(image, upload.filename, recover)
    except RuntimeError as exc:
        return error(str(exc), 409)
    return jsonify(ok=True, message=f"Flashing {upload.filename} ({len(image):,} bytes)" +
                   ("; press RESET on the Nucleo now." if recover else "."))
