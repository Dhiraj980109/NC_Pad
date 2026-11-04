"""NC_PAd Raspberry Pi dashboard: Flask app factory.

    from dashboard import create_app
    app = create_app()          # starts the MCU serial reader
"""

from __future__ import annotations

from flask import Flask

from .api import Services, api
from .config import Settings
from .firmware import FirmwareJob
from .history import History
from .serial_bridge import SerialBridge
from .views import views

__version__ = "2.3"


def create_app(settings: Settings | None = None, start_serial: bool = True) -> Flask:
    settings = settings or Settings.from_env()
    app = Flask(__name__)
    app.config["MAX_CONTENT_LENGTH"] = settings.max_upload_bytes
    app.config["SEND_FILE_MAX_AGE_DEFAULT"] = 300

    history = History(settings.history_db)
    bridge = SerialBridge(settings, history)
    app.extensions["ncpad"] = Services(settings, bridge, FirmwareJob(bridge, settings), history)
    app.register_blueprint(api)
    app.register_blueprint(views)

    @app.context_processor
    def inject_globals():
        return {"app_version": __version__}

    if start_serial:
        bridge.start()
    return app
