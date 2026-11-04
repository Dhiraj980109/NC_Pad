"""Permanent record on the Pi: notable events, charge sessions (start, full,
stop) and one reading per minute, in a small SQLite file.

Roughly 35 MB per year. Raw status and CAN debug lines are deliberately not
stored: they are bulky and constant writes wear out SD cards. A storage
failure must never affect the live dashboard, so errors disable recording
instead of reaching the serial reader thread.
"""

from __future__ import annotations

import os
import sqlite3
import threading
import time

CHARGING_STATES = ("CHARGING", "CHARGED_WAIT")
EVENT_PREFIXES = ("[SEQ]", "[MANUAL]", "[UPDATE]", "[PROFILE]", "[BOOT]")
READING_PERIOD_S = 60
RETENTION_S = 400 * 24 * 3600      # events and readings; sessions are kept
PRUNE_PERIOD_S = 24 * 3600

STOP_REASONS = {
    "IDLE": "Drone removed",
    "MANUAL_STOP": "Manual stop",
    "FAULT_LATCHED": "Fault",
    "RETRY_WAIT": "Charge failed",
}

SCHEMA = """
CREATE TABLE IF NOT EXISTS events (
    id INTEGER PRIMARY KEY, t REAL NOT NULL, source TEXT NOT NULL, text TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS events_t ON events (t);
CREATE TABLE IF NOT EXISTS sessions (
    id INTEGER PRIMARY KEY, started REAL NOT NULL, full_at REAL, stopped REAL,
    stop_reason TEXT, polarity TEXT, start_v REAL, end_v REAL, peak_a REAL,
    cv REAL, cc REAL);
CREATE TABLE IF NOT EXISTS readings (
    t REAL PRIMARY KEY, state TEXT, voltage REAL, output_v REAL, output_a REAL);
"""


class History:
    def __init__(self, path: str = ":memory:") -> None:
        self.path = path
        self.lock = threading.Lock()
        self.error: str | None = None
        self.last_state: str | None = None
        self.session: dict[str, object] | None = None    # open session
        self.last_reading_at = 0.0
        self.last_prune_at = 0.0
        self.db: sqlite3.Connection | None = None
        try:
            if path != ":memory:":
                os.makedirs(os.path.dirname(path), exist_ok=True)
            self.db = sqlite3.connect(path, check_same_thread=False)
            self.db.row_factory = sqlite3.Row
            self.db.execute("PRAGMA journal_mode=WAL")
            self.db.execute("PRAGMA synchronous=NORMAL")
            self.db.executescript(SCHEMA)
            self.db.commit()
            row = self.db.execute("SELECT * FROM sessions WHERE stopped IS NULL ORDER BY id DESC LIMIT 1").fetchone()
            if row:         # the dashboard restarted during a charge
                self.session = dict(row)
        except (sqlite3.Error, OSError) as exc:
            self._fail(exc)

    def _fail(self, exc: Exception) -> None:
        self.error = str(exc)
        self.db = None

    def _guarded(self, fn, *args) -> None:
        with self.lock:
            if self.db is None:
                return
            try:
                fn(*args)
                self.db.commit()
            except sqlite3.Error as exc:
                self._fail(exc)

    # -- recording -------------------------------------------------------------

    def on_line(self, text: str, source: str) -> None:
        """Called for every log line; keeps only the notable ones."""
        if source == "web" or text.startswith(EVENT_PREFIXES):
            self._guarded(self._record_line, text, source, time.time())

    def _record_line(self, text: str, source: str, now: float) -> None:
        self._event(now, source, text)
        if text.startswith("[BOOT]") and self.session is not None:
            self._close_session(now, "Controller restarted")

    def on_status(self, status: dict[str, object]) -> None:
        """Called for every parsed status line."""
        self._guarded(self._record_status, dict(status), time.time())

    def _event(self, now: float, source: str, text: str) -> None:
        self.db.execute("INSERT INTO events (t, source, text) VALUES (?, ?, ?)", (now, source, text))

    def _record_status(self, s: dict[str, object], now: float) -> None:
        state = str(s.get("controller_state"))
        previous, self.last_state = self.last_state, state
        charging = state in CHARGING_STATES

        if previous is None and self.session is not None and not charging:
            # Ended while the dashboard was not running; the last saved reading
            # is the best known stop time.
            self._close_session(float(self.session.get("last_seen") or self.session["started"]),
                                "Ended while the dashboard was offline")
        elif state != previous and previous is not None:
            if charging and self.session is None:
                self._open_session(s, now)
            if state == "CHARGED_WAIT" and previous == "CHARGING" and self.session is not None \
                    and self.session.get("full_at") is None:
                self.session["full_at"] = now
                self.db.execute("UPDATE sessions SET full_at = ? WHERE id = ?", (now, self.session["id"]))
                self._event(now, "pi", f"Charge reached FULL at {s.get('voltage')} V")
            if not charging and self.session is not None:
                # end_v stays the last reading during the charge; this one is
                # already after the drone left or the relays opened.
                self._close_session(now, STOP_REASONS.get(state, state))
        elif previous is None and charging and self.session is None:
            self._open_session(s, now)      # dashboard started during a charge

        if self.session is not None:
            amps = s.get("output_current")
            if isinstance(amps, (int, float)):
                self.session["peak_a"] = max(float(self.session.get("peak_a") or 0.0), float(amps))
            self.session["end_v"] = s.get("voltage")
            self.session["last_seen"] = now

        if now - self.last_reading_at >= READING_PERIOD_S:
            self.last_reading_at = now
            self.db.execute("INSERT OR REPLACE INTO readings VALUES (?, ?, ?, ?, ?)",
                            (now, state, s.get("voltage"), s.get("output_voltage"), s.get("output_current")))
            if self.session is not None:
                self.db.execute("UPDATE sessions SET end_v = ?, peak_a = ? WHERE id = ?",
                                (self.session.get("end_v"), self.session.get("peak_a"), self.session["id"]))
        if now - self.last_prune_at >= PRUNE_PERIOD_S:
            self.last_prune_at = now
            self.db.execute("DELETE FROM events WHERE t < ?", (now - RETENTION_S,))
            self.db.execute("DELETE FROM readings WHERE t < ?", (now - RETENTION_S,))

    def _open_session(self, s: dict[str, object], now: float) -> None:
        cur = self.db.execute(
            "INSERT INTO sessions (started, polarity, start_v, cv, cc) VALUES (?, ?, ?, ?, ?)",
            (now, s.get("polarity"), s.get("voltage"), s.get("cv_target"), s.get("cc_target")))
        self.session = {"id": cur.lastrowid, "started": now, "full_at": None, "peak_a": None,
                        "end_v": s.get("voltage")}
        self._event(now, "pi", f"Charge started at {s.get('voltage')} V")

    def _close_session(self, now: float, reason: str) -> None:
        session, self.session = self.session, None
        self.db.execute("UPDATE sessions SET stopped = ?, stop_reason = ?, end_v = ?, peak_a = ? WHERE id = ?",
                        (now, reason, session.get("end_v"), session.get("peak_a"), session["id"]))
        self._event(now, "pi", f"Charge ended: {reason}")

    # -- reading ---------------------------------------------------------------

    def _rows(self, sql: str, *args) -> list[dict[str, object]]:
        with self.lock:
            if self.db is None:
                return []
            try:
                return [dict(r) for r in self.db.execute(sql, args).fetchall()]
            except sqlite3.Error as exc:
                self._fail(exc)
                return []

    def sessions(self, limit: int = 200) -> list[dict[str, object]]:
        return self._rows("SELECT * FROM sessions ORDER BY started DESC LIMIT ?", limit)

    def events(self, limit: int = 300) -> list[dict[str, object]]:
        return self._rows("SELECT t, source, text FROM events ORDER BY t DESC LIMIT ?", limit)

    def readings(self) -> list[dict[str, object]]:
        return self._rows("SELECT * FROM readings ORDER BY t")

    def size_bytes(self) -> int:
        if self.path == ":memory:":
            return 0
        return sum(os.path.getsize(p) for p in (self.path, self.path + "-wal") if os.path.exists(p))
