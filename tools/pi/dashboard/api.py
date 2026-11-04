"""JSON API used by the dashboard pages. Every command is re-checked here
against the live MCU state; the MCU's own interlocks still have the final say."""

from __future__ import annotations

import csv
import hmac
import io
import os
import tempfile
from dataclasses import dataclass

import serial
from flask import Blueprint, Response, current_app, jsonify, request

from ncbl_image import ImageError, load_app

from . import curve as curves
from .config import Settings
from .firmware import FirmwareJob
from .history import History
from .serial_bridge import SerialBridge, controls_allowed, settings_allowed, status_fresh, stop_allowed

api = Blueprint("api", __name__, url_prefix="/api")

PIN_HEADER = "X-NC-Pad-Pin"
CV_RANGE = (42.0, 80.0)
CC_RANGE = (0.0, 18.0)
MANUAL_START_MAX_V = 50.4
STOP_CONFIRM_S = 8.0    # the MCU may take a few seconds to confirm the charger OFF


@dataclass
class Services:
    settings: Settings
    bridge: SerialBridge
    firmware: FirmwareJob
    history: History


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


# -- history ------------------------------------------------------------------

@api.get("/history")
def history():
    h = services().history
    return jsonify(sessions=h.sessions(), events=h.events(), size_bytes=h.size_bytes(), error=h.error)


def csv_response(rows: list[dict[str, object]], filename: str) -> Response:
    out = io.StringIO()
    if rows:
        writer = csv.DictWriter(out, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)
    return Response(out.getvalue(), mimetype="text/csv",
                    headers={"Content-Disposition": f"attachment; filename={filename}"})


@api.get("/history/sessions.csv")
def history_sessions_csv():
    return csv_response(services().history.sessions(limit=100000), "ncpad-sessions.csv")


@api.get("/history/readings.csv")
def history_readings_csv():
    return csv_response(services().history.readings(), "ncpad-readings.csv")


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
    elif key == "S":
        if not stop_allowed(st):
            return error("Nothing to stop: the controller is not charging.", 409)
    elif key == "R":
        if not (st.get("connected") and st.get("controller_state") == "MANUAL_STOP"):
            return error("Resume is available only after a manual stop.", 409)
    elif key == "3":
        if not settings_allowed(st):
            return error("Reading settings needs IDLE with an empty pad, or a manual stop.", 409)
    elif key in ("4", "5", "6"):
        if not controls_allowed(st):
            return error("This command is available only when the MCU reports IDLE and the pad is empty.", 409)
        if st.get("relays") is None:
            return error("Relay telemetry is missing. Update MCU firmware before controlling relays.", 409)
    else:
        return error("Unsupported command.", 400)
    try:
        s.bridge.command(key)
    except (RuntimeError, serial.SerialException, OSError) as exc:
        return error(str(exc), 503)
    # Never report a stop that did not happen: wait for the controller to say so.
    if key == "S":
        if not s.bridge.wait_for(lambda st: st.get("controller_state") == "MANUAL_STOP", STOP_CONFIRM_S):
            return error("The controller did not confirm the stop. If charging continues, cut the charger's "
                         "AC power. Controllers without manual-stop firmware ignore this command.", 504)
        return jsonify(ok=True, message="Charging stopped: charger off, relays open.")
    if key == "R":
        if not s.bridge.wait_for(lambda st: st.get("controller_state") != "MANUAL_STOP", STOP_CONFIRM_S):
            return error("The controller did not confirm the resume.", 504)
        return jsonify(ok=True, message="Resumed: the full start checks run again.")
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
    if not settings_allowed(s.bridge.snapshot(log_lines=0)):
        return error("Profile changes need IDLE with an empty pad, or a manual stop.", 409)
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


# -- charge curve -------------------------------------------------------------

@api.get("/curve/meta")
def curve_meta():
    return jsonify(cc=curves.CC_RANGE, tc=curves.TC_RANGE, voltage=curves.VOLTAGE_RANGE,
                   timeout=curves.TIMEOUT_RANGE, defaults=curves.Curve().to_dict())


def posted_curve() -> curves.Curve:
    return curves.Curve.from_dict((request.get_json(silent=True) or {}).get("curve"))


@api.post("/curve/check")
def curve_check():
    try:
        c = posted_curve()
    except ValueError as exc:
        return jsonify(problems=[str(exc)], warnings=[])
    return jsonify(problems=c.problems(), warnings=c.warnings(MANUAL_START_MAX_V))


@api.post("/curve/parse")
def curve_parse():
    try:
        c, client, project = curves.parse_csv(str((request.get_json(silent=True) or {}).get("text", "")))
    except ValueError as exc:
        return error(str(exc), 400)
    return jsonify(curve=c.to_dict(), client=client, project=project)


@api.post("/curve/csv")
def curve_csv():
    body = request.get_json(silent=True) or {}
    try:
        c = posted_curve()
    except ValueError as exc:
        return error(str(exc), 400)
    project = str(body.get("project", ""))
    name = "".join(ch if ch.isalnum() else "-" for ch in project).strip("-") or "npb-1200-48-curve"
    return jsonify(text=curves.to_csv(c, str(body.get("client", "")), project), filename=f"{name}.csv")


@api.post("/curve/read")
def curve_read():
    problem = check_pin()
    if problem:
        return error(problem, 403)
    s = services()
    if not settings_allowed(s.bridge.snapshot(log_lines=0)):
        return error("Reading the charger needs IDLE with an empty pad, or a manual stop.", 409)
    try:
        return jsonify(ok=True, curve=s.bridge.curve_read())
    except TimeoutError as exc:
        return error(str(exc), 504)
    except ValueError as exc:
        return error(str(exc), 502)
    except (RuntimeError, serial.SerialException, OSError) as exc:
        return error(str(exc), 503)


@api.post("/curve/write")
def curve_write():
    problem = check_pin()
    if problem:
        return error(problem, 403)
    s = services()
    try:
        c = posted_curve()
    except ValueError as exc:
        return error(str(exc), 400)
    problems = c.problems()
    if problems:
        return error(" ".join(problems), 400)
    warnings = c.warnings(MANUAL_START_MAX_V)
    if warnings and (request.get_json(silent=True) or {}).get("acknowledged") is not True:
        return error(" ".join(warnings), 409)
    if not settings_allowed(s.bridge.snapshot(log_lines=0)):
        return error("Writing the charger needs IDLE with an empty pad, or a manual stop.", 409)
    try:
        power_cycle = s.bridge.curve_write(c.to_line())
    except TimeoutError as exc:
        return error(str(exc), 504)
    except ValueError as exc:
        return error(str(exc), 502)
    except (RuntimeError, serial.SerialException, OSError) as exc:
        return error(str(exc), 503)
    message = "Curve written and verified by the charger."
    if power_cycle:
        message += " Mode settings changed: cycle the charger's AC power for them to take effect."
    return jsonify(ok=True, message=message, power_cycle=power_cycle)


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
