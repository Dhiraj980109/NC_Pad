"""Raspberry Pi Wi-Fi dashboard and USB-serial bridge for the NC_PAd MCU."""

from __future__ import annotations

import glob
import os
import re
import tempfile
import threading
import time
from collections import deque

from flask import Flask, jsonify, render_template_string, request

try:
    import serial
except ImportError as exc:  # pragma: no cover - depends on deployment setup
    raise SystemExit("pyserial and Flask are required; install requirements.txt") from exc

import pi_flash
from ncbl_image import ImageError, load_app


app = Flask(__name__)
app.config["MAX_CONTENT_LENGTH"] = 8 * 1024 * 1024   # firmware uploads (ELF with debug info)
SERIAL_DEVICE_OVERRIDE = os.environ.get("NC_PAD_SERIAL_PORT", "").strip()
SERIAL_DEVICE = SERIAL_DEVICE_OVERRIDE or "auto-detect (/dev/serial0, /dev/ttyUSB*, /dev/ttyACM*)"
WEB_PIN = os.environ.get("NC_PAD_WEB_PIN", "")
BAUD_RATE = 115200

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
OUTPUT_V_RE = re.compile(r"Output Voltage:\s*(\d+)")
OUTPUT_I_RE = re.compile(r"Output Current:\s*([\d.]+)\s*A")


class SerialBridge:
    def __init__(self) -> None:
        self.lock = threading.RLock()
        self.condition = threading.Condition(self.lock)
        self.port: serial.Serial | None = None
        self.paused = False                      # port released for a firmware update
        self.pause_ack = threading.Event()       # set by the reader thread once it let go
        self.lines: deque[str] = deque(maxlen=300)
        self.history: deque[dict[str, float]] = deque(maxlen=300)
        self.last_voltage_prompt_at = 0.0
        self.last_current_prompt_at = 0.0
        self.last_cv_readback_at = 0.0
        self.last_cc_readback_at = 0.0
        self.state: dict[str, object] = {
            "connected": False, "device": SERIAL_DEVICE, "raw": None,
            "last_rx": None,
            "voltage": None, "pb0": None, "pb1": None, "polarity": "UNKNOWN",
            "controller_state": "UNKNOWN", "relays": None, "relay_mode": "UNKNOWN",
            "charger": "UNKNOWN", "cv": None, "cc": None,
            "output_voltage": None, "output_current": None, "updated": None,
        }
        threading.Thread(target=self._run, daemon=True, name="mcu-serial").start()

    def _run(self) -> None:
        while True:
            if self.paused:
                if self.port is not None:
                    try:
                        self.port.close()
                    except (serial.SerialException, OSError):
                        pass
                    self.port = None
                    with self.condition:
                        self.state["connected"] = False
                self.pause_ack.set()
                time.sleep(0.1)
                continue
            if self.port is None or not self.port.is_open:
                candidates = ([SERIAL_DEVICE_OVERRIDE] if SERIAL_DEVICE_OVERRIDE else
                              (["/dev/serial0"] if os.path.exists("/dev/serial0") else []) +
                              sorted(glob.glob("/dev/ttyUSB*")) + sorted(glob.glob("/dev/ttyACM*")))
                connected = False
                last_error = "No serial device found (/dev/serial0, /dev/ttyUSB*, or /dev/ttyACM*)"
                for device in candidates:
                    try:
                        self.port = serial.Serial(device, BAUD_RATE, timeout=0.25, write_timeout=1)
                        with self.condition:
                            self.state["connected"] = True
                            self.state["device"] = device
                            self.state["last_rx"] = None
                            self._add_line(f"Connected to {device} at {BAUD_RATE} baud")
                        connected = True
                        break
                    except (serial.SerialException, OSError) as exc:
                        last_error = str(exc)
                if not connected:
                    with self.condition:
                        self.state["connected"] = False
                        self.state["device"] = SERIAL_DEVICE
                        self.state["error"] = last_error
                    time.sleep(3)
                    continue
            try:
                raw = self.port.readline()
                if raw:
                    self._process(raw.decode("utf-8", errors="replace").strip())
            except (serial.SerialException, OSError) as exc:
                with self.condition:
                    self._add_line(f"Serial error: {exc}")
                    self.state["connected"] = False
                try:
                    self.port.close()
                except (serial.SerialException, OSError, AttributeError):
                    pass
                self.port = None

    def _add_line(self, line: str) -> None:
        self.lines.append(line)
        self.condition.notify_all()

    def _process(self, line: str) -> None:
        if not line:
            return
        with self.condition:
            self.state["last_rx"] = time.time()
            match = STATUS_RE.search(line)
            if match:
                (raw, voltage, pb0, pb1, polarity, state, r1, r2, r3, r4,
                 relay_mode, charger) = match.groups()
                self.state.update({
                    "raw": int(raw), "voltage": float(voltage), "pb0": int(pb0), "pb1": int(pb1),
                    "polarity": polarity.strip().split(" ", 1)[0],
                    "controller_state": state,
                    "relays": [int(r1), int(r2), int(r3), int(r4)] if r1 is not None else None,
                    "relay_mode": relay_mode or "UNKNOWN", "charger": charger or "UNKNOWN",
                    "updated": time.time(),
                })
                self.history.append({"time": time.time(), "voltage": float(voltage)})
            for pattern, key, scale in ((CV_RE, "cv", 1.0), (CC_RE, "cc", 1.0),
                                        (OUTPUT_V_RE, "output_voltage", 1.0),
                                        (OUTPUT_I_RE, "output_current", 1.0)):
                found = pattern.search(line)
                if found:
                    self.state[key] = float(found.group(1)) * scale
                    if key == "cv":
                        self.last_cv_readback_at = time.monotonic()
                    elif key == "cc":
                        self.last_cc_readback_at = time.monotonic()
            if "Enter voltage in V" in line:
                self.last_voltage_prompt_at = time.monotonic()
            elif "Enter current in A" in line:
                self.last_current_prompt_at = time.monotonic()
            self._add_line(line)

    def snapshot(self) -> dict[str, object]:
        with self.lock:
            result = dict(self.state)
            result["history"] = list(self.history)
            result["log"] = list(self.lines)
            return result

    def pause(self, reason: str) -> None:
        """Closes the port so another user (the firmware updater) can open it."""
        with self.condition:
            self.pause_ack.clear()
            self.paused = True
            self._add_line(f"[WEB] {reason}")
        # The reader thread acknowledges at the top of its loop: after at most
        # one readline timeout, or its 3 s reconnect back-off.
        if not self.pause_ack.wait(timeout=5.0):
            self.resume("Serial monitor resumed")
            raise RuntimeError("Serial monitor did not release the port")

    def resume(self, reason: str) -> None:
        with self.condition:
            self.paused = False
            self._add_line(f"[WEB] {reason}")

    def _write(self, data: bytes) -> None:
        if self.port is None or not self.port.is_open:
            raise RuntimeError("MCU serial connection is not available")
        self.port.write(data)
        self.port.flush()

    def command(self, key: str, value: float | None = None) -> None:
        with self.condition:
            if not self.state["connected"] or self.port is None:
                raise RuntimeError("MCU serial connection is not available")
            prompt_started_at = time.monotonic()
            self._write(key.encode("ascii"))
            self._add_line(f"[WEB] Sent service command {key}")
            if value is None:
                return
            deadline = time.monotonic() + 6.0
            while time.monotonic() < deadline:
                prompt_at = self.last_voltage_prompt_at if key == "1" else self.last_current_prompt_at
                if prompt_at >= prompt_started_at:
                    verify_started_at = time.monotonic()
                    self._write(f"{value:.2f}\r".encode("ascii"))
                    self._add_line(f"[WEB] Entered {value:.2f}")
                    verified_key = "cv" if key == "1" else "cc"
                    readback_attr = "last_cv_readback_at" if key == "1" else "last_cc_readback_at"
                    verify_deadline = time.monotonic() + 5.0
                    while time.monotonic() < verify_deadline:
                        reported = self.state.get(verified_key)
                        if getattr(self, readback_attr) >= verify_started_at and isinstance(reported, (float, int)):
                            if abs(float(reported) - value) > 0.011:
                                raise ValueError(f"Charger read-back is {reported:.2f}; requested {value:.2f} was not accepted.")
                            return
                        self.condition.wait(timeout=max(0.0, verify_deadline - time.monotonic()))
                    raise TimeoutError("Timed out waiting for charger CV/CC read-back")
                remaining = deadline - time.monotonic()
                self.condition.wait(timeout=max(0.0, remaining))
            raise TimeoutError("Timed out waiting for the MCU service prompt")


bridge = SerialBridge()


def controls_allowed(state: dict[str, object]) -> bool:
    return bool(state.get("connected") and state.get("controller_state") == "IDLE"
                and state.get("polarity") == "NONE")


def require_remote_access() -> tuple[bool, str]:
    if not WEB_PIN:
        return False, "Set NC_PAD_WEB_PIN to enable remote controls; monitoring remains available."
    if request.headers.get("X-NC-Pad-Pin", "") != WEB_PIN:
        return False, "Enter the configured control PIN to send commands."
    return True, ""


class FirmwareJob:
    """Runs one firmware update at a time in the background (see pi_flash.py)
    while the serial bridge has released the port."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.state: dict[str, object] = {"status": "idle", "message": "", "progress": 0,
                                         "filename": None, "log": []}

    def snapshot(self) -> dict[str, object]:
        with self.lock:
            return dict(self.state, log=list(self.state["log"]))

    def _log(self, line: str) -> None:
        with self.lock:
            log = self.state["log"]
            log.append(line)
            del log[:-50]
            self.state["message"] = line

    def _progress(self, done: int, total: int) -> None:
        with self.lock:
            self.state["progress"] = done * 100 // total
            self.state["message"] = f"Writing {done * 100 // total}% ({done}/{total} bytes)"

    def start(self, image: bytes, filename: str, recover: bool) -> None:
        with self.lock:
            if self.state["status"] == "running":
                raise RuntimeError("A firmware update is already running.")
            self.state = {"status": "running", "message": "Starting firmware update...",
                          "progress": 0, "filename": filename, "log": []}
        threading.Thread(target=self._run, args=(image, recover), daemon=True, name="firmware").start()

    def _run(self, image: bytes, recover: bool) -> None:
        device = str(bridge.snapshot().get("device", ""))
        if SERIAL_DEVICE_OVERRIDE:
            device = SERIAL_DEVICE_OVERRIDE
        elif not device.startswith("/dev/"):
            device = "/dev/serial0"
        status, message = "failed", ""
        try:
            bridge.pause("Firmware update started; serial monitor paused")
            try:
                pi_flash.flash(device, image, recover, log=self._log, progress=self._progress)
                status, message = "done", "Firmware updated and the app is running."
            finally:
                bridge.resume("Firmware update finished; serial monitor resumed")
        except (pi_flash.FlashError, serial.SerialException, OSError, RuntimeError) as exc:
            message = str(exc)
        with self.lock:
            self.state["status"] = status
            self.state["message"] = message
            self.state["log"].append(message)


firmware = FirmwareJob()


PAGE = r"""<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>NC_PAd | Landing Pad Charger</title><style>
:root{color-scheme:dark;--bg:#101820;--card:#1b2834;--muted:#9fb1c1;--line:#354754;--cyan:#48c7d8;--green:#5ce0ad;--amber:#ffd36e;--red:#ff8b84}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:#f5f8fb;font:15px system-ui,Segoe UI,sans-serif}header{display:flex;align-items:center;justify-content:space-between;padding:18px 24px;border-bottom:1px solid var(--line)}h1{font-size:22px;margin:0}small,.muted{color:var(--muted)}main{padding:18px;max-width:1600px;margin:auto}.grid{display:grid;grid-template-columns:repeat(4,minmax(160px,1fr));gap:12px}.card,section{background:var(--card);padding:16px;border-radius:8px}.label{font-size:12px;font-weight:700;color:var(--muted);text-transform:uppercase}.big{font-size:28px;font-weight:750;margin:7px 0}.layout{display:grid;grid-template-columns:minmax(0,1fr) 340px;gap:12px;margin-top:12px}canvas{width:100%;height:420px}h2{font-size:15px;color:var(--muted);margin:0 0 12px}button,input{font:inherit;border:1px solid #536675;border-radius:5px;padding:10px;background:#253440;color:white}button{cursor:pointer;width:100%;margin:4px 0}button:disabled{opacity:.4;cursor:not-allowed}.primary{background:#147d92;border-color:#147d92}.danger{background:#783c3c}.row{display:flex;gap:6px}.row>*{flex:1}.status{padding:6px 9px;border-radius:5px;background:#34414b;font-size:13px}.status.ok{background:#155f58}.note{padding:10px;background:#253440;border-radius:5px;color:var(--muted);line-height:1.4;margin:10px 0}.relays{display:grid;grid-template-columns:1fr 1fr;gap:12px;text-align:center;padding:12px}.lamp{width:22px;height:22px;border-radius:50%;display:inline-block;background:#53616d;border:2px solid #82909b}.lamp.on{background:#36d399;border-color:#a5f3d0}input[type=file]{width:100%;padding:8px}.check{display:flex;gap:8px;align-items:flex-start;margin:8px 0;color:var(--muted);font-size:13px;line-height:1.35}.check input{width:auto;margin-top:2px}.bar{height:8px;background:#0c1218;border-radius:4px;overflow:hidden;margin:6px 0}.bar>div{height:100%;width:0;background:var(--cyan);transition:width .3s}pre{height:190px;overflow:auto;white-space:pre-wrap;background:#0c1218;padding:10px;color:#c9d5df;border-radius:5px;font-size:12px}@media(max-width:900px){.grid{grid-template-columns:repeat(2,1fr)}.layout{grid-template-columns:1fr}}@media(max-width:520px){header{padding:14px}.grid{grid-template-columns:1fr 1fr}.big{font-size:21px}main{padding:10px}}
</style></head><body><header><div><h1>Landing Pad Charger</h1><small>STM32 / NPB-1200-48 over Raspberry Pi Wi-Fi</small></div><span id="connection" class="status">Connectingâ€¦</span></header>
<main><div class="grid"><div class="card"><div class="label">Battery voltage</div><div id="voltage" class="big">â€”</div><span id="raw" class="muted">ADC â€”</span></div><div class="card"><div class="label">Polarity</div><div id="polarity" class="big">â€”</div><span id="pins" class="muted">PB0 â€” PB1 â€”</span></div><div class="card"><div class="label">Controller state</div><div id="state" class="big">Waiting for data</div><span id="charger" class="muted">Charger â€”</span></div><div class="card"><div class="label">Charger profile</div><div id="cv" class="big">CV â€”</div><span id="cc" class="muted">CC â€”</span></div></div>
<div class="layout"><section><h2>Battery voltage history</h2><canvas id="chart"></canvas><div class="row muted"><span>Output voltage: <b id="vout">â€”</b></span><span>Output current: <b id="iout">â€”</b></span></div></section><section><h2>Live state</h2><div id="note" class="note">Waiting for MCU status.</div><div id="relays" class="relays"></div><div class="note">Relay lamps show MCU GPIO outputs, not mechanical contact feedback.</div>
<h2>Remote controls</h2><input id="pin" type="password" placeholder="Control PIN" autocomplete="current-password"><div class="note">Controls need NC_PAD_WEB_PIN configured on the Pi. MCU safety checks still apply.</div>
<button onclick="send('3')">Read charger settings</button><div class="row"><input id="cvInput" type="number" min="42" max="80" step="0.01" placeholder="CV volts"><button onclick="setProfile('1','cvInput')">Set CV</button></div><div class="row"><input id="ccInput" type="number" min="0" max="18" step="0.01" placeholder="CC amps"><button onclick="setProfile('2','ccInput')">Set CC</button></div>
<button class="primary" id="manual" onclick="send('7')">Start charging manually</button><button onclick="send('4')">All relays OFF / Auto</button><button onclick="send('5')">FORWARD (R1 + R4)</button><button onclick="send('6')">REVERSE (R2 + R3)</button>
<h2 style="margin-top:12px">Firmware update</h2><input id="fwFile" type="file" accept=".elf,.bin"><label class="check"><input id="fwRecover" type="checkbox">Recovery mode: the app is not running. Press RESET on the Nucleo after starting.</label><button class="danger" id="fwStart" onclick="flashFirmware()">Upload and flash firmware</button><div class="bar"><div id="fwBar"></div></div><div id="fwStatus" class="note">Needs the control PIN, the pad empty, the controller IDLE and the charger reachable over CAN (it is switched OFF first). The pad is offline for about a minute.</div>
<h2 style="margin-top:12px">Controller log</h2><pre id="log"></pre></section></div></main>
<script>
let state=null;const $=id=>document.getElementById(id);function pinHeaders(){return {'Content-Type':'application/json','X-NC-Pad-Pin':$('pin').value}}
async function api(url,body){const r=await fetch(url,{method:body?'POST':'GET',headers:body?pinHeaders():{},body:body?JSON.stringify(body):undefined});const d=await r.json();if(!r.ok)throw Error(d.error||'Request failed');return d}
async function send(key){try{const d=await api('/api/command',{key});$('note').textContent=d.message||'Command sent.'}catch(e){$('note').textContent=e.message}}
async function flashFirmware(){const f=$('fwFile').files[0];if(!f){$('fwStatus').textContent='Choose NC_PAd.elf or NC_PAd.bin first.';return}
 const recover=$('fwRecover').checked;if(!confirm((recover?'Recovery-flash ':'Flash ')+f.name+'? The pad will be offline for about a minute.'))return;
 const fd=new FormData();fd.append('file',f);fd.append('recover',recover?'1':'0');$('fwStatus').textContent='Uploading '+f.name+'...';
 try{const r=await fetch('/api/firmware',{method:'POST',headers:{'X-NC-Pad-Pin':$('pin').value},body:fd});const d=await r.json();if(!r.ok)throw Error(d.error||'Upload failed');$('fwStatus').textContent=d.message}catch(e){$('fwStatus').textContent=e.message}}
async function setProfile(key,id){const value=Number($(id).value);if(!Number.isFinite(value)){ $('note').textContent='Enter a valid value.';return }try{const d=await api('/api/profile',{key,value});$('note').textContent=d.message}catch(e){$('note').textContent=e.message}}
function draw(points){const c=$('chart'),ctx=c.getContext('2d'),dpr=devicePixelRatio||1,w=c.clientWidth,h=c.clientHeight;c.width=w*dpr;c.height=h*dpr;ctx.scale(dpr,dpr);ctx.clearRect(0,0,w,h);const p=30,ph=h-p-12,pw=w-p-12;ctx.strokeStyle='#2c3c48';ctx.fillStyle='#718697';ctx.font='11px sans-serif';for(const tick of [0,20,40,60]){let y=h-p-tick/65*ph;ctx.beginPath();ctx.moveTo(p,y);ctx.lineTo(w-8,y);ctx.stroke();ctx.fillText(tick,4,y+4)}if(points.length){ctx.strokeStyle='#48c7d8';ctx.lineWidth=2;ctx.beginPath();points.forEach((v,i)=>{let x=p+i/Math.max(points.length-1,1)*pw,y=h-p-v.voltage/65*ph;i?ctx.lineTo(x,y):ctx.moveTo(x,y)});ctx.stroke();ctx.fillStyle='#48c7d8';ctx.fillText(points.at(-1).voltage.toFixed(2)+' V',w-60,18)}}
function render(s){
 state=s;
 const now=Date.now()/1000;
 const rxAge=s.last_rx==null?Infinity:now-s.last_rx;
 const statusAge=s.updated==null?Infinity:now-s.updated;
 const rxFresh=rxAge<3;
 const statusFresh=statusAge<3;
 const fw=s.firmware||{};const fwBusy=fw.status==='running';
 let connectionText;
 if(fwBusy) connectionText='Firmware update in progress';
 else if(!s.connected) connectionText='Disconnected: '+s.device;
 else if(!rxFresh) connectionText='Port open; no recent serial data';
 else if(!statusFresh) connectionText='Serial bytes received; no valid status parsed';
 else connectionText='Receiving: '+s.device;
 $('connection').textContent=connectionText;
 $('connection').className='status '+(rxFresh&&statusFresh?'ok':'');
 $('voltage').textContent=s.voltage==null?'—':s.voltage.toFixed(3)+' V';
 $('raw').textContent='ADC '+(s.raw??'—');
 $('polarity').textContent=s.polarity;
 $('pins').textContent='PB0 '+(s.pb0??'—')+'   PB1 '+(s.pb1??'—');
 $('state').textContent=(s.controller_state||'UNKNOWN').replaceAll('_',' ');
 $('charger').textContent='Charger: '+(s.charger||'UNKNOWN');
 $('cv').textContent='CV '+(s.cv==null?'—':s.cv.toFixed(2)+' V');
 $('cc').textContent='CC '+(s.cc==null?'—':s.cc.toFixed(2)+' A');
 $('vout').textContent=s.output_voltage==null?'—':s.output_voltage+' raw';
 $('iout').textContent=s.output_current==null?'—':Number(s.output_current).toFixed(2)+' A';
 let msg;
 if(fwBusy) msg='Firmware update in progress; monitoring and controls are paused.';
 else if(!s.connected) msg='Serial port is disconnected.';
 else if(!rxFresh) msg='The Pi opened the USB-TTL port, but no serial bytes are arriving. Check that the updated firmware is flashed, TX/RX are crossed, and the adapter is set to 115200 baud.';
 else if(!statusFresh) msg='Serial bytes are arriving, but no valid MCU status line was parsed. Check the controller log and firmware status format.';
 else if(s.controller_state==='FAULT_LATCHED') msg='FAULT LATCHED — inspect controller log; relays should remain off.';
 else if(s.controller_state==='CHARGED_WAIT') msg='Charger reports FULL; the MCU is waiting for the charger restart threshold.';
 else if(s.controller_state==='CHARGING') msg='Charging is ongoing. Completion follows the charger FULL flag.';
 else msg='Remote commands are guarded by MCU state and pad-presence checks.';
 $('note').textContent=msg;
 let lamps=(s.relays||[0,0,0,0]).map((v,i)=>'<div><span class="lamp '+(v?'on':'')+'"></span><br>R'+(i+1)+'</div>').join('');
 $('relays').innerHTML=lamps+'<div style="grid-column:1/-1" class="muted">GPIO outputs — '+s.relay_mode+'</div>';
 $('manual').disabled=!(s.connected&&rxFresh&&statusFresh&&s.controller_state==='CHARGED_WAIT'&&['FORWARD','REVERSE'].includes(s.polarity)&&s.voltage!=null&&s.voltage<50.4);
 $('fwStart').disabled=fwBusy||(!$('fwRecover').checked&&!(s.connected&&statusFresh&&s.controller_state==='IDLE'&&s.polarity==='NONE'));
 $('fwBar').style.width=(fw.status==='done'?100:(fw.progress||0))+'%';
 if(fw.status&&fw.status!=='idle') $('fwStatus').textContent=(fw.status==='done'?'Done: ':fw.status==='failed'?'Failed: ':'')+(fw.filename?fw.filename+': ':'')+fw.message;
 $('log').textContent=(s.log||[]).slice(-100).join('\n');
 $('log').scrollTop=$('log').scrollHeight;
 draw(s.history||[])
}
async function poll(){try{render(await api('/api/state'))}catch(e){$('note').textContent=e.message}setTimeout(poll,1000)}window.addEventListener('resize',()=>state&&draw(state.history||[]));poll();
</script></body></html>"""


@app.get("/")
def index():
    return render_template_string(PAGE)


@app.get("/api/state")
def api_state():
    return jsonify(dict(bridge.snapshot(), firmware=firmware.snapshot()))


@app.post("/api/firmware")
def api_firmware():
    allowed, message = require_remote_access()
    if not allowed:
        return jsonify(error=message), 403
    upload = request.files.get("file")
    if upload is None or not upload.filename:
        return jsonify(error="Choose NC_PAd.elf or NC_PAd.bin to upload."), 400
    if not upload.filename.lower().endswith((".elf", ".bin")):
        return jsonify(error="Firmware must be an .elf or .bin file."), 400
    if firmware.snapshot()["status"] == "running":
        return jsonify(error="A firmware update is already running."), 409
    # Same checks as pi_flash.py: linked for 0x08008000, plausible vectors, fits the slot.
    fd, path = tempfile.mkstemp(suffix=os.path.splitext(upload.filename)[1])
    try:
        with os.fdopen(fd, "wb") as f:
            upload.save(f)
        image = load_app(path)
    except (OSError, ImageError) as exc:
        return jsonify(error=f"Rejected {upload.filename}: {str(exc).replace(path, upload.filename)}"), 400
    finally:
        os.unlink(path)

    recover = request.form.get("recover") == "1"
    if not recover:
        state = bridge.snapshot()
        fresh = isinstance(state.get("updated"), (int, float)) and time.time() - float(state["updated"]) < 3
        if not (fresh and controls_allowed(state)):
            return jsonify(error="Firmware update needs live status with the MCU IDLE and the pad empty. "
                                 "Use recovery mode only if the app is not running."), 409

    try:
        firmware.start(image, upload.filename, recover)
    except RuntimeError as exc:
        return jsonify(error=str(exc)), 409
    return jsonify(ok=True, message=f"Flashing {upload.filename} ({len(image)} bytes)" +
                   ("; press RESET on the Nucleo now." if recover else "..."))


@app.post("/api/command")
def api_command():
    allowed, message = require_remote_access()
    if not allowed:
        return jsonify(error=message), 403
    key = str((request.get_json(silent=True) or {}).get("key", ""))
    state = bridge.snapshot()
    if key == "7":
        if not (state.get("controller_state") == "CHARGED_WAIT"
                and state.get("polarity") in ("FORWARD", "REVERSE")
                and isinstance(state.get("voltage"), (int, float))
                and float(state["voltage"]) < 50.4):
            return jsonify(error="Manual restart requires CHARGED_WAIT, a valid pack polarity, and pack voltage below 50.4 V."), 409
    elif key in ("3", "4", "5", "6"):
        if not controls_allowed(state):
            return jsonify(error="This command is available only when the MCU reports IDLE and the pad is empty."), 409
        if key in ("4", "5", "6") and state.get("relays") is None:
            return jsonify(error="Relay telemetry is missing. Update MCU firmware before controlling relays."), 409
    else:
        return jsonify(error="Unsupported command."), 400
    try:
        bridge.command(key)
    except (RuntimeError, serial.SerialException, OSError) as exc:
        return jsonify(error=str(exc)), 503
    return jsonify(ok=True, message="Command sent to MCU; controller safety logic remains authoritative.")


@app.post("/api/profile")
def api_profile():
    allowed, message = require_remote_access()
    if not allowed:
        return jsonify(error=message), 403
    body = request.get_json(silent=True) or {}
    key = str(body.get("key", ""))
    try:
        value = float(body.get("value"))
    except (TypeError, ValueError):
        return jsonify(error="Enter a numeric setting."), 400
    low, high = (42.0, 80.0) if key == "1" else (0.0, 18.0) if key == "2" else (None, None)
    if low is None or not low <= value <= high:
        return jsonify(error="CV must be 42â€“80 V or CC must be 0â€“18 A."), 400
    if not controls_allowed(bridge.snapshot()):
        return jsonify(error="Profile changes require MCU IDLE state and an empty pad."), 409
    try:
        bridge.command(key, value)
    except TimeoutError as exc:
        return jsonify(error=str(exc)), 504
    except ValueError as exc:
        return jsonify(error=str(exc)), 502
    except (RuntimeError, serial.SerialException, OSError) as exc:
        return jsonify(error=str(exc)), 503
    return jsonify(ok=True, message=f"Sent {value:.2f} to the charger. Read back CV/CC to verify the accepted setting.")


if __name__ == "__main__":
    # Use a trusted Wi-Fi/LAN only. Set a PIN before enabling physical controls.
    app.run(host="0.0.0.0", port=int(os.environ.get("NC_PAD_WEB_PORT", "8080")), threaded=True)
