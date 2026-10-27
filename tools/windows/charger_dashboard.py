"""Windows serial dashboard for the NC_PAd STM32 charger controller."""

from __future__ import annotations

import queue
import re
import threading
import tkinter as tk
from collections import deque
from tkinter import messagebox, simpledialog, ttk

try:
    import serial
    from serial.tools import list_ports
except ImportError as exc:  # pragma: no cover - depends on local setup
    raise SystemExit("pyserial is required. Install it with: py -m pip install -r requirements.txt") from exc


STATUS_RE = re.compile(
    r"ADC raw:\s*(\d+)\s*\|\s*Voltage:\s*(-?[\d.]+)\s*V\s*\|\s*"
    r"PB0:\s*([01])\s+PB1:\s*([01])\s*\|\s*Polarity:\s*(.*?)\s*\|\s*"
    r"State:\s*([A-Z_]+)"
    r"(?:\s*\|\s*Relays:\s*R1=([01])\s+R2=([01])\s+R3=([01])\s+R4=([01])"
    r"\s*\|\s*Relay mode:\s*(AUTO|MANUAL))?"
    r"(?:\s*\|\s*Charger:\s*(FULL|NOT_FULL|UNKNOWN))?"
)
CV_RE = re.compile(r"CV Setting:\s*([\d.]+)\s*V")
CC_RE = re.compile(r"CC Setting:\s*([\d.]+)\s*A")
OUTPUT_V_RE = re.compile(r"Output Voltage:\s*([\d.]+)")
OUTPUT_I_RE = re.compile(r"Output Current:\s*([\d.]+)\s*A")


class ChargerDashboard(tk.Tk):
    def __init__(self) -> None:
        super().__init__()
        self.title("NC_PAd | Charger Monitor")
        self.geometry("1120x780")
        self.minsize(900, 650)
        self.configure(bg="#101820")

        self.events: queue.Queue[tuple[str, object]] = queue.Queue()
        self.serial_port: serial.Serial | None = None
        self.serial_lock = threading.Lock()
        self.reader_thread: threading.Thread | None = None
        self.stop_reader = threading.Event()
        self.pending_entry: str | None = None
        self.service_busy = False
        self.pending_lock = threading.Lock()
        self.pending_token = 0
        self.state = "UNKNOWN"
        self.polarity = "UNKNOWN"
        self.charger_status = "UNKNOWN"
        self.relay_outputs: tuple[int, int, int, int] | None = None
        self.relay_mode = "UNKNOWN"
        self.relay_busy = False
        self.manual_start_busy = False
        self.voltage: float | None = None
        self.voltage_history: deque[float] = deque(maxlen=120)
        self.last_settings: dict[str, str] = {"CV": "—", "CC": "—", "VOUT": "—", "IOUT": "—"}

        self._setup_style()
        self._build_ui()
        self.refresh_ports()
        self.after(100, self._drain_events)
        self.protocol("WM_DELETE_WINDOW", self.close_app)

    def _setup_style(self) -> None:
        style = ttk.Style(self)
        style.theme_use("clam")
        style.configure("TFrame", background="#101820")
        style.configure("Card.TFrame", background="#1b2834")
        style.configure("TLabel", background="#101820", foreground="#dce6ef", font=("Segoe UI", 10))
        style.configure("Title.TLabel", font=("Segoe UI", 19, "bold"), foreground="#f5f8fb")
        style.configure("Sub.TLabel", foreground="#9fb1c1")
        style.configure("CardTitle.TLabel", background="#1b2834", foreground="#9fb1c1", font=("Segoe UI", 9, "bold"))
        style.configure("CardValue.TLabel", background="#1b2834", foreground="#f5f8fb", font=("Segoe UI", 22, "bold"))
        style.configure("CardSmall.TLabel", background="#1b2834", foreground="#c0ced9", font=("Segoe UI", 11))
        style.configure("TButton", font=("Segoe UI", 10), padding=(10, 6))
        style.configure("Accent.TButton", background="#147d92", foreground="white")
        style.map("Accent.TButton", background=[("active", "#1996aa"), ("disabled", "#44535e")])
        style.configure("TCombobox", fieldbackground="#f5f8fb", padding=4)
        style.configure("TNotebook", background="#1b2834", borderwidth=0)
        style.configure("TNotebook.Tab", background="#253440", foreground="#c0ced9", padding=(12, 7))
        style.map("TNotebook.Tab", background=[("selected", "#147d92")], foreground=[("selected", "white")])

    def _build_ui(self) -> None:
        root = ttk.Frame(self, padding=18)
        root.pack(fill="both", expand=True)

        head = ttk.Frame(root)
        head.pack(fill="x", pady=(0, 14))
        titlebox = ttk.Frame(head)
        titlebox.pack(side="left", fill="x", expand=True)
        ttk.Label(titlebox, text="Landing Pad Charger", style="Title.TLabel").pack(anchor="w")
        ttk.Label(titlebox, text="Live STM32 / NPB-1200-48 status over USB serial", style="Sub.TLabel").pack(anchor="w", pady=(2, 0))

        connectbox = ttk.Frame(head)
        connectbox.pack(side="right")
        self.port_var = tk.StringVar()
        self.port_combo = ttk.Combobox(connectbox, textvariable=self.port_var, width=18, state="readonly")
        self.port_combo.grid(row=0, column=0, padx=(0, 6))
        ttk.Button(connectbox, text="↻", width=3, command=self.refresh_ports).grid(row=0, column=1, padx=(0, 6))
        self.connect_button = ttk.Button(connectbox, text="Connect", style="Accent.TButton", command=self.toggle_connection)
        self.connect_button.grid(row=0, column=2)

        self.connection_label = tk.StringVar(value="Disconnected")
        self.connection_badge = tk.Label(connectbox, textvariable=self.connection_label, bg="#34414b", fg="#dce6ef", padx=10, pady=5, font=("Segoe UI", 9, "bold"))
        self.connection_badge.grid(row=1, column=0, columnspan=3, sticky="e", pady=(7, 0))

        cards = ttk.Frame(root)
        cards.pack(fill="x", pady=(0, 13))
        self.voltage_var = tk.StringVar(value="— V")
        self.raw_var = tk.StringVar(value="ADC —")
        self.polarity_var = tk.StringVar(value="—")
        self.gpio_var = tk.StringVar(value="PB0 —   PB1 —")
        self.state_var = tk.StringVar(value="Waiting for data")
        self.cv_var = tk.StringVar(value="—")
        self.cc_var = tk.StringVar(value="—")
        self.vout_var = tk.StringVar(value="—")
        self.iout_var = tk.StringVar(value="—")

        self._card(cards, 0, "BATTERY VOLTAGE", self.voltage_var, self.raw_var)
        self._card(cards, 1, "POLARITY INPUTS", self.polarity_var, self.gpio_var)
        self.state_card_value = self._card(cards, 2, "CONTROLLER STATE", self.state_var, tk.StringVar(value=""))
        self._card(cards, 3, "CHARGER SETTINGS", self.cv_var, self.cc_var)

        middle = ttk.Frame(root)
        middle.pack(fill="both", expand=True)
        left = ttk.Frame(middle, style="Card.TFrame", padding=12)
        left.pack(side="left", fill="both", expand=True, padx=(0, 12))
        ttk.Label(left, text="Voltage history", style="CardTitle.TLabel").pack(anchor="w")
        self.chart = tk.Canvas(left, bg="#1b2834", highlightthickness=0, height=215)
        self.chart.pack(fill="both", expand=True, pady=(8, 8))
        self.chart.bind("<Configure>", lambda _event: self._draw_chart())
        metrics = ttk.Frame(left, style="Card.TFrame")
        metrics.pack(fill="x")
        self._metric(metrics, "Output voltage", self.vout_var).pack(side="left", padx=(0, 24))
        self._metric(metrics, "Output current", self.iout_var).pack(side="left")

        side = ttk.Frame(middle, style="Card.TFrame", padding=14)
        side.pack(side="right", fill="y")
        ttk.Label(side, text="Live state", style="CardTitle.TLabel").pack(anchor="w")
        self.safety_note = tk.Label(side, text="Connect to begin monitoring", bg="#253440", fg="#c0ced9", justify="left", wraplength=320, padx=10, pady=9, font=("Segoe UI", 9))
        self.safety_note.pack(fill="x", pady=(7, 0))
        self.charger_state_var = tk.StringVar(value="Charger status: UNKNOWN")
        ttk.Label(side, textvariable=self.charger_state_var, style="CardSmall.TLabel", wraplength=320).pack(anchor="w", pady=(6, 8))

        self.control_tabs = ttk.Notebook(side)
        self.control_tabs.pack(fill="both", expand=True, pady=(4, 0))
        service_tab = ttk.Frame(self.control_tabs, style="Card.TFrame", padding=10)
        charge_tab = ttk.Frame(self.control_tabs, style="Card.TFrame", padding=10)
        relay_tab = ttk.Frame(self.control_tabs, style="Card.TFrame", padding=10)
        self.control_tabs.add(service_tab, text="Service")
        self.control_tabs.add(charge_tab, text="Charging")
        self.control_tabs.add(relay_tab, text="Relays")
        self.control_tabs.select(relay_tab)

        ttk.Label(service_tab, text="Available only when IDLE and pad is empty.", style="CardSmall.TLabel", wraplength=280).pack(anchor="w", pady=(0, 8))
        self.read_button = ttk.Button(service_tab, text="Read charger settings", command=self.read_settings)
        self.read_button.pack(fill="x", pady=4)
        self.cv_button = ttk.Button(service_tab, text="Set charge voltage…", command=self.set_voltage)
        self.cv_button.pack(fill="x", pady=4)
        self.cc_button = ttk.Button(service_tab, text="Set charge current…", command=self.set_current)
        self.cc_button.pack(fill="x", pady=4)

        ttk.Label(charge_tab, text="Manual charging", style="CardTitle.TLabel").pack(anchor="w")
        ttk.Label(charge_tab, text="One guarded charger OFF/ON attempt. Available only in CHARGED_WAIT with a valid connected pack. The NPB may still report FULL afterward.", style="CardSmall.TLabel", wraplength=280).pack(anchor="w", pady=(7, 10))
        self.manual_start_button = ttk.Button(charge_tab, text="Start charging manually", style="Accent.TButton", command=self._send_manual_charge_start)
        self.manual_start_button.pack(fill="x", pady=4)

        ttk.Label(relay_tab, text="Physical relay controls", style="CardTitle.TLabel").pack(anchor="w")
        ttk.Label(relay_tab, text="Commands go to the MCU. Available only when IDLE and pad empty; direction changes require charger OFF confirmation.", style="CardSmall.TLabel", wraplength=280).pack(anchor="w", pady=(6, 8))
        self.relay_off_button = ttk.Button(relay_tab, text="All relays OFF / Auto", command=lambda: self._send_relay_command("4"))
        self.relay_off_button.pack(fill="x", pady=3)
        self.relay_forward_button = ttk.Button(relay_tab, text="FORWARD (R1 + R4)", command=lambda: self._send_relay_command("5"))
        self.relay_forward_button.pack(fill="x", pady=3)
        self.relay_reverse_button = ttk.Button(relay_tab, text="REVERSE (R2 + R3)", command=lambda: self._send_relay_command("6"))
        self.relay_reverse_button.pack(fill="x", pady=3)
        self.relay_canvas = tk.Canvas(relay_tab, bg="#1b2834", height=140, highlightthickness=0)
        self.relay_canvas.pack(fill="x", expand=True, pady=(8, 0))
        self.relay_canvas.bind("<Configure>", lambda _event: self._draw_relay_outputs(self.relay_outputs))
        self.relay_status = tk.StringVar(value="MCU relay outputs: waiting for firmware telemetry")
        ttk.Label(relay_tab, textvariable=self.relay_status, style="CardSmall.TLabel", wraplength=280).pack(anchor="w", pady=(4, 0))
        self._draw_relay_outputs(None)

        logframe = ttk.Frame(root, style="Card.TFrame", padding=10)
        logframe.pack(fill="both", expand=True, pady=(13, 0))
        loghead = ttk.Frame(logframe, style="Card.TFrame")
        loghead.pack(fill="x", pady=(0, 6))
        ttk.Label(loghead, text="Controller log", style="CardTitle.TLabel").pack(side="left")
        ttk.Button(loghead, text="Clear", command=self.clear_log).pack(side="right")
        self.log = tk.Text(logframe, height=10, bg="#0c1218", fg="#c9d5df", insertbackground="white", relief="flat", font=("Consolas", 9), wrap="none")
        self.log.pack(fill="both", expand=True)
        self.log.tag_configure("error", foreground="#ff8b84")
        self.log.tag_configure("state", foreground="#78d6c6")

    def _card(self, parent: ttk.Frame, column: int, heading: str, value: tk.StringVar, detail: tk.StringVar) -> ttk.Label:
        card = ttk.Frame(parent, style="Card.TFrame", padding=(13, 11))
        card.grid(row=0, column=column, sticky="nsew", padx=(0 if column == 0 else 7, 0 if column == 3 else 7))
        parent.columnconfigure(column, weight=1)
        ttk.Label(card, text=heading, style="CardTitle.TLabel").pack(anchor="w")
        value_label = ttk.Label(card, textvariable=value, style="CardValue.TLabel")
        value_label.pack(anchor="w", pady=(8, 1))
        ttk.Label(card, textvariable=detail, style="CardSmall.TLabel").pack(anchor="w")
        return value_label

    def _metric(self, parent: ttk.Frame, label: str, value: tk.StringVar) -> ttk.Frame:
        box = ttk.Frame(parent, style="Card.TFrame")
        ttk.Label(box, text=label, style="CardTitle.TLabel").pack(anchor="w")
        ttk.Label(box, textvariable=value, style="CardSmall.TLabel").pack(anchor="w", pady=(3, 0))
        return box

    def refresh_ports(self) -> None:
        ports = [f"{item.device} — {item.description}" for item in list_ports.comports()]
        self.port_combo["values"] = ports
        if ports and self.port_var.get() not in ports:
            self.port_var.set(ports[0])
        elif not ports:
            self.port_var.set("")

    def toggle_connection(self) -> None:
        if self.serial_port and self.serial_port.is_open:
            self.disconnect()
            return
        selected = self.port_var.get().split(" — ", 1)[0].strip()
        if not selected:
            messagebox.showinfo("Select a COM port", "Connect the controller and select its COM port.")
            return
        try:
            self.serial_port = serial.Serial(selected, 115200, timeout=0.2, write_timeout=1)
        except serial.SerialException as exc:
            messagebox.showerror("Serial connection failed", str(exc))
            return
        self.stop_reader.clear()
        self.reader_thread = threading.Thread(target=self._read_serial, daemon=True)
        self.reader_thread.start()
        self.connect_button.configure(text="Disconnect")
        self.connection_label.set(f"Connected: {selected}")
        self.connection_badge.configure(bg="#155f58")
        self._append_log(f"Connected to {selected} at 115200 baud", "state")
        self._update_controls()

    def disconnect(self) -> None:
        self.stop_reader.set()
        port = self.serial_port
        self.serial_port = None
        if port:
            try:
                if port.is_open:
                    port.close()
            except serial.SerialException:
                pass
        self.connect_button.configure(text="Connect")
        self.connection_label.set("Disconnected")
        self.connection_badge.configure(bg="#34414b")
        self.state = "UNKNOWN"
        self.polarity = "UNKNOWN"
        self.charger_status = "UNKNOWN"
        self.relay_outputs = None
        self.relay_mode = "UNKNOWN"
        self.relay_busy = False
        self.manual_start_busy = False
        self.pending_entry = None
        self.service_busy = False
        self.state_var.set("Waiting for data")
        self.charger_state_var.set("Charger status: UNKNOWN")
        self._draw_relay_outputs(None)
        self._update_controls()
        self._append_log("Disconnected")

    def _read_serial(self) -> None:
        while not self.stop_reader.is_set():
            port = self.serial_port
            if not port:
                break
            try:
                raw = port.readline()
            except serial.SerialException as exc:
                self.events.put(("error", str(exc)))
                break
            if raw:
                line = raw.decode("utf-8", errors="replace").strip()
                if line:
                    self.events.put(("line", line))
        self.events.put(("reader_stopped", None))

    def _drain_events(self) -> None:
        while True:
            try:
                kind, payload = self.events.get_nowait()
            except queue.Empty:
                break
            if kind == "line":
                self._process_line(str(payload))
            elif kind == "error":
                self._append_log(f"Serial error: {payload}", "error")
                self.disconnect()
            elif kind == "reader_stopped" and self.serial_port:
                self.disconnect()
        self.after(100, self._drain_events)

    def _process_line(self, line: str) -> None:
        match = STATUS_RE.search(line)
        if match:
            fields = match.groups()
            raw, voltage, pb0, pb1, polarity, state = fields[:6]
            relay_data = fields[6:11]
            self.voltage = float(voltage)
            self.voltage_history.append(self.voltage)
            self.raw_var.set(f"ADC {raw}")
            self.voltage_var.set(f"{self.voltage:.3f} V")
            self.polarity = polarity.strip().split(" ", 1)[0]
            self.polarity_var.set(self.polarity)
            self.gpio_var.set(f"PB0 {pb0}   PB1 {pb1}")
            self.state = state
            self.state_var.set(state.replace("_", " "))
            self._set_state_color(state)
            if relay_data and relay_data[0] is not None:
                self.relay_outputs = tuple(int(bit) for bit in relay_data[:4])
                self.relay_mode = relay_data[4]
            if fields[11] is not None:
                self.charger_status = fields[11]
                self.charger_state_var.set(f"Charger status: {self.charger_status.replace('_', ' ')}")
            self._draw_relay_outputs(self.relay_outputs)
            self._draw_chart()
            self._update_controls()

        for regex, key, fmt in (
            (CV_RE, "CV", lambda value: f"{float(value):.2f} V"),
            (CC_RE, "CC", lambda value: f"{float(value):.2f} A"),
            (OUTPUT_V_RE, "VOUT", lambda value: f"{value} raw"),
            (OUTPUT_I_RE, "IOUT", lambda value: f"{float(value):.2f} A"),
        ):
            setting = regex.search(line)
            if setting:
                self.last_settings[key] = fmt(setting.group(1))
        self.cv_var.set(f"CV {self.last_settings['CV']}")
        self.cc_var.set(f"CC {self.last_settings['CC']}")
        self.vout_var.set(self.last_settings["VOUT"])
        self.iout_var.set(self.last_settings["IOUT"])

        if "Enter voltage in V" in line:
            self._send_pending_entry()
        elif "Enter current in A" in line:
            self._send_pending_entry()
        elif "NPB-1200-48 CONTROLLER" in line and self.service_busy:
            self.service_busy = False
            self._update_controls()
        if line.startswith("[MANUAL]"):
            self.relay_busy = False
            if "Restarting NPB once" not in line:
                self.manual_start_busy = False
            self._update_controls()

        tag = "error" if any(word in line.lower() for word in ("failed", "fatal", "error", "mismatch", "not confirmed")) else None
        if line.startswith("[SEQ]"):
            tag = "state"
        self._append_log(line, tag)

    def _set_state_color(self, state: str) -> None:
        colors = {
            "CHARGING": ("#5ce0ad", "#16483c"),
            "FAULT_LATCHED": ("#ff8b84", "#592c31"),
            "RETRY_WAIT": ("#ffd36e", "#514326"),
        }
        foreground, background = colors.get(state, ("#f5f8fb", "#1b2834"))
        self.state_card_value.configure(foreground=foreground)
        self.safety_note.configure(bg=background, fg=foreground)
        if state == "FAULT_LATCHED":
            self.safety_note.configure(text="FAULT LATCHED\nRelays should remain OFF. Check the preceding sequence failure in the log.")
        elif state == "CHARGED_WAIT":
            self.safety_note.configure(text="Charger reported FULL. The MCU is leaving charger operation and relays enabled while it waits for the NPB's automatic restart. If FULL persists below the restart threshold, check RSTE / CHG_RST_VBAT in the serial log.")
        elif state == "CHARGING":
            self.safety_note.configure(text="Charging state reported by the controller. Monitor voltage and connection.")
        elif state == "RETRY_WAIT":
            self.safety_note.configure(text="A charge attempt failed. Controller is waiting before retrying.")
        else:
            self.safety_note.configure(text="Manual service commands are enabled only with IDLE state and an empty pad.")

    def _update_controls(self) -> None:
        connected = bool(self.serial_port and self.serial_port.is_open)
        allowed = connected and self.state == "IDLE" and self.polarity == "NONE" and not self.service_busy and not self.relay_busy
        new_state = "normal" if allowed else "disabled"
        self.read_button.configure(state=new_state)
        self.cv_button.configure(state=new_state)
        self.cc_button.configure(state=new_state)
        relay_state = "normal" if allowed and self.relay_outputs is not None and not self.relay_busy else "disabled"
        self.relay_off_button.configure(state=relay_state)
        self.relay_forward_button.configure(state=relay_state)
        self.relay_reverse_button.configure(state=relay_state)
        manual_start_allowed = (
            connected and self.state == "CHARGED_WAIT" and
            self.polarity in ("FORWARD", "REVERSE") and
            self.voltage is not None and self.voltage < 50.4 and
            not self.service_busy and not self.relay_busy and
            not self.manual_start_busy
        )
        self.manual_start_button.configure(state="normal" if manual_start_allowed else "disabled")

    def _send_manual_charge_start(self) -> None:
        if not (self.serial_port and self.serial_port.is_open):
            return
        if (self.state != "CHARGED_WAIT" or self.polarity not in ("FORWARD", "REVERSE") or
                self.voltage is None or self.voltage >= 50.4 or self.manual_start_busy):
            messagebox.showwarning(
                "Manual start unavailable",
                "The MCU must report CHARGED_WAIT, a valid polarity, and pack voltage below 50.4 V.",
            )
            return
        self.manual_start_busy = True
        self._update_controls()
        try:
            with self.serial_lock:
                self.serial_port.write(b"7")
                self.serial_port.flush()
        except (serial.SerialException, AttributeError) as exc:
            messagebox.showerror("Manual start failed", str(exc))
            self.disconnect()
            return
        self._append_log("Sent guarded manual charger restart request", "state")
        self.after(5000, self._expire_manual_start)

    def _expire_manual_start(self) -> None:
        if self.manual_start_busy:
            self.manual_start_busy = False
            self._update_controls()

    def read_settings(self) -> None:
        self._send_service_command("3")

    def set_voltage(self) -> None:
        value = simpledialog.askfloat("Set charge voltage", "Voltage in V (42–80):", minvalue=42.0, maxvalue=80.0, parent=self)
        if value is not None:
            self._send_service_command("1", f"{value:.2f}")

    def set_current(self) -> None:
        value = simpledialog.askfloat("Set charge current", "Current in A (0–18):", minvalue=0.0, maxvalue=18.0, parent=self)
        if value is not None:
            self._send_service_command("2", f"{value:.2f}")

    def _send_service_command(self, key: str, value: str | None = None) -> None:
        if not (self.serial_port and self.serial_port.is_open):
            return
        if self.state != "IDLE" or self.polarity != "NONE":
            messagebox.showwarning("Service controls unavailable", "The controller must report IDLE with the pad empty.")
            return
        if value is not None:
            with self.pending_lock:
                self.pending_entry = value
                self.pending_token += 1
                token = self.pending_token
            self.after(5000, lambda: self._expire_pending_entry(token))
        self.service_busy = True
        self._update_controls()
        try:
            with self.serial_lock:
                self.serial_port.write(key.encode("ascii"))
                self.serial_port.flush()
        except (serial.SerialException, AttributeError) as exc:
            messagebox.showerror("Command failed", str(exc))
            self.disconnect()
            return
        self._append_log(f"Sent service command {key}")

    def _send_pending_entry(self) -> None:
        with self.pending_lock:
            value = self.pending_entry
            self.pending_entry = None
            self.pending_token += 1
        if value is None:
            return
        self._update_controls()
        try:
            with self.serial_lock:
                if self.serial_port and self.serial_port.is_open:
                    self.serial_port.write((value + "\r").encode("ascii"))
                    self.serial_port.flush()
            self._append_log(f"Sent entered value: {value}")
        except (serial.SerialException, AttributeError) as exc:
            self._append_log(f"Could not send value: {exc}", "error")

    def _expire_pending_entry(self, token: int) -> None:
        with self.pending_lock:
            if token != self.pending_token or self.pending_entry is None:
                return
            self.pending_entry = None
        self.service_busy = False
        self._update_controls()
        self._append_log("Timed out waiting for the controller’s service prompt", "error")

    def _send_relay_command(self, key: str) -> None:
        if not (self.serial_port and self.serial_port.is_open):
            return
        if self.state != "IDLE" or self.polarity != "NONE" or self.service_busy or self.relay_busy:
            messagebox.showwarning("Relay controls unavailable", "The MCU must report IDLE with the pad empty.")
            return
        if self.relay_outputs is None:
            messagebox.showwarning("Firmware update required", "Relay controls need firmware that reports relay GPIO status. Flash the updated MCU firmware, then reconnect.")
            return
        self.relay_busy = True
        self._update_controls()
        try:
            with self.serial_lock:
                self.serial_port.write(key.encode("ascii"))
                self.serial_port.flush()
        except (serial.SerialException, AttributeError) as exc:
            messagebox.showerror("Relay command failed", str(exc))
            self.disconnect()
            return
        self._append_log(f"Sent physical relay command {key}")

    def _draw_chart(self) -> None:
        canvas = self.chart
        canvas.delete("all")
        width = max(canvas.winfo_width(), 250)
        height = max(canvas.winfo_height(), 150)
        pad = 28
        canvas.create_rectangle(pad, 8, width - 8, height - pad, outline="#354754")
        if not self.voltage_history:
            canvas.create_text(width / 2, height / 2, text="Waiting for voltage samples…", fill="#9fb1c1", font=("Segoe UI", 10))
            return
        ceiling = max(60.0, max(self.voltage_history) * 1.1)
        for tick in (0, 20, 40, 60):
            y = height - pad - (tick / ceiling) * (height - pad - 16)
            canvas.create_line(pad, y, width - 8, y, fill="#2c3c48")
            canvas.create_text(pad - 4, y, text=str(tick), fill="#718697", anchor="e", font=("Segoe UI", 8))
        values = list(self.voltage_history)
        points: list[float] = []
        plot_w = width - pad - 12
        plot_h = height - pad - 16
        for index, value in enumerate(values):
            x = pad + (index / max(len(values) - 1, 1)) * plot_w
            y = height - pad - (value / ceiling) * plot_h
            points.extend((x, y))
        if len(points) >= 4:
            canvas.create_line(*points, fill="#48c7d8", width=2, smooth=True)
        if self.voltage is not None:
            canvas.create_text(width - 12, 12, text=f"{self.voltage:.2f} V", fill="#48c7d8", anchor="ne", font=("Segoe UI", 9, "bold"))

    def _draw_relay_outputs(self, outputs: tuple[int, int, int, int] | None) -> None:
        canvas = self.relay_canvas
        canvas.delete("all")
        width = max(canvas.winfo_width(), 205)
        active = {f"R{index + 1}" for index, value in enumerate(outputs or ()) if value}
        relay_positions = {
            "R1": (width * 0.27, 31),
            "R2": (width * 0.73, 31),
            "R3": (width * 0.27, 78),
            "R4": (width * 0.73, 78),
        }
        for name, (x, y) in relay_positions.items():
            is_on = outputs is not None and name in active
            fill = "#36d399" if is_on else "#53616d"
            outline = "#a5f3d0" if is_on else "#82909b"
            canvas.create_oval(x - 10, y - 10, x + 10, y + 10, fill=fill, outline=outline, width=2)
            canvas.create_text(x, y + 19, text=name, fill="#dce6ef", font=("Segoe UI", 9, "bold"))
        label = f"GPIO outputs — {self.relay_mode}" if outputs is not None else "No relay telemetry"
        canvas.create_text(width / 2, 8, text=label, fill="#9fb1c1", anchor="n", font=("Segoe UI", 8))
        active_text = ", ".join(sorted(active)) if active else "none"
        detail = f"MCU GPIOs ON: {active_text}. This is output-pin status, not contact feedback."
        if outputs is None:
            detail = "Waiting for updated firmware output-pin telemetry."
        self.relay_status.set(detail)

    def _append_log(self, line: str, tag: str | None = None) -> None:
        self.log.insert("end", line + "\n", tag or "")
        self.log.see("end")
        line_count = int(self.log.index("end-1c").split(".")[0])
        if line_count > 1200:
            self.log.delete("1.0", "200.0")

    def clear_log(self) -> None:
        self.log.delete("1.0", "end")

    def close_app(self) -> None:
        self.disconnect()
        self.destroy()


if __name__ == "__main__":
    ChargerDashboard().mainloop()
