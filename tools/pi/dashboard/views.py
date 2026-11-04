"""Dashboard pages. Each page is a template that loads its data from /api."""

from __future__ import annotations

from flask import Blueprint, render_template

views = Blueprint("views", __name__)

# (endpoint, URL, title, icon) - drives both routing and the sidebar.
PAGES = [
    ("overview", "/", "Overview", "gauge"),
    ("controls", "/controls", "Controls", "sliders"),
    ("curve", "/curve", "Charge curve", "curve"),
    ("history", "/history", "Charge history", "clock"),
    ("firmware", "/firmware", "Firmware", "chip"),
    ("logs", "/logs", "Event log", "list"),
]


def _register(endpoint: str, url: str, title: str) -> None:
    def page():
        return render_template(f"{endpoint}.html", title=title, active=endpoint, pages=PAGES)
    views.add_url_rule(url, endpoint, page)


for _endpoint, _url, _title, _icon in PAGES:
    _register(_endpoint, _url, _title)
