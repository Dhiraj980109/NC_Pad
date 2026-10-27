"""NC_PAd Raspberry Pi dashboard - entry point used by nc-pad-dashboard.service.

The application lives in the dashboard/ package (API, serial bridge, firmware
updater, templates and static files). Settings come from the environment:
NC_PAD_SERIAL_PORT, NC_PAD_WEB_PIN, NC_PAD_WEB_PORT.
"""

from __future__ import annotations

try:
    import serial  # noqa: F401
    import flask  # noqa: F401
except ImportError as exc:  # pragma: no cover - depends on deployment setup
    raise SystemExit("pyserial and Flask are required; install requirements.txt") from exc

from dashboard import create_app

app = create_app()


if __name__ == "__main__":
    # Use a trusted Wi-Fi/LAN only. Set a PIN before enabling physical controls.
    settings = app.extensions["ncpad"].settings
    app.run(host="0.0.0.0", port=settings.web_port, threaded=True)
