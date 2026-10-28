/* Overview page: KPIs, voltage chart, relay lamps, profile and recent events. */
(function () {
  "use strict";
  const { fmt, label, stateTone, clock, cssVar } = NCPad;
  const $ = (id) => document.getElementById(id);
  const WINDOW_S = 300;
  const LIMIT_V = 50.4;
  const CHARGING_STATES = ["CHARGING", "CHARGED_WAIT"];
  let lastHistory = [];

  function setTone(el, tone) {
    el.classList.remove("tone-ok", "tone-warn", "tone-bad", "tone-info", "tone-accent");
    if (tone) el.classList.add(tone);
    el.style.color = tone ? `var(--${tone.replace("tone-", "")})` : "";
  }

  function render(s, d) {
    $("kpi-voltage").textContent = d.live ? fmt(s.voltage, 2) : "—";
    $("kpi-voltage-sub").textContent = "ADC " + (s.raw != null ? s.raw : "—");

    const pol = d.live ? (s.polarity === "NONE" ? "Empty" : label(s.polarity)) : "—";
    $("kpi-polarity").textContent = pol;
    setTone($("kpi-polarity"), !d.live ? "" : s.polarity === "NONE" ? "" : s.polarity === "FAULT" ? "tone-bad" : "tone-accent");
    $("kpi-polarity-sub").textContent = `PB0 ${s.pb0 != null ? s.pb0 : "—"} · PB1 ${s.pb1 != null ? s.pb1 : "—"}`;

    $("kpi-state").textContent = d.live ? label(s.controller_state) : "—";
    setTone($("kpi-state"), d.live ? stateTone(s.controller_state) : "");
    $("kpi-state-sub").textContent = "Relay mode " + (s.relay_mode || "—").toLowerCase();

    // The firmware only reads the charger's status while charging; outside
    // that, "UNKNOWN" just means the charger is switched off.
    const charging = CHARGING_STATES.includes(s.controller_state);
    let charger, tone;
    if (!d.live) { charger = "—"; tone = ""; }
    else if (s.charger === "FULL") { charger = "Full"; tone = "tone-ok"; }
    else if (s.charger === "NOT_FULL") { charger = "Charging"; tone = "tone-accent"; }
    else if (charging) { charger = "Starting"; tone = "tone-warn"; }
    else { charger = "Off"; tone = ""; }
    $("kpi-charger").textContent = charger;
    setTone($("kpi-charger"), tone);
    $("kpi-charger-sub").textContent = charging
      ? `Output ${fmt(s.output_voltage, 2, "V")} · ${fmt(s.output_current, 2, "A")}`
      : "Not charging";

    const relays = s.relays || [0, 0, 0, 0];
    relays.forEach((on, i) => $("relay-" + (i + 1)).classList.toggle("on", !!on));
    const mode = $("relay-mode");
    mode.textContent = s.relay_mode || "—";
    mode.className = "tag " + (s.relay_mode === "MANUAL" ? "tone-warn" : s.relay_mode === "AUTO" ? "tone-ok" : "");

    $("pf-cv").textContent = fmt(s.cv_target != null ? s.cv_target : s.cv, 2, "V");
    $("pf-cc").textContent = fmt(s.cc_target != null ? s.cc_target : s.cc, 2, "A");
    $("pf-vout").textContent = charging ? fmt(s.output_voltage, 2, "V") : "Charger off";
    $("pf-iout").textContent = charging ? fmt(s.output_current, 2, "A") : "Charger off";

    renderEvents(s.log || []);
    lastHistory = s.history || [];
    drawChart(lastHistory);
  }

  function renderEvents(lines) {
    const items = lines.filter((l) => !/^ADC raw:/.test(l.text) && !/^Output Current:/.test(l.text)).slice(-8).reverse();
    const ul = $("events");
    ul.replaceChildren();
    if (!items.length) {
      const li = document.createElement("li"); li.className = "muted"; li.textContent = "No events yet."; ul.appendChild(li); return;
    }
    for (const l of items) {
      const li = document.createElement("li");
      const t = document.createElement("span"); t.className = "t"; t.textContent = clock(l.t);
      const src = document.createElement("span"); src.className = "src src-" + l.source; src.textContent = l.source === "web" ? "Dashboard" : "Controller";
      const msg = document.createElement("span"); msg.className = "msg"; msg.textContent = l.text; msg.title = l.text;
      li.append(t, src, msg); ul.appendChild(li);
    }
  }

  function drawChart(points) {
    const canvas = $("chart");
    const now = Date.now() / 1000;
    const pts = points.filter((p) => now - p.time <= WINDOW_S);
    $("chart-empty").hidden = pts.length > 1;
    const vs = pts.map((p) => p.voltage);
    $("chart-min").textContent = vs.length ? Math.min(...vs).toFixed(2) + " V" : "—";
    $("chart-max").textContent = vs.length ? Math.max(...vs).toFixed(2) + " V" : "—";

    const dpr = window.devicePixelRatio || 1;
    const w = canvas.clientWidth, h = canvas.clientHeight;
    if (!w || !h) return;
    canvas.width = Math.round(w * dpr); canvas.height = Math.round(h * dpr);
    const ctx = canvas.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);

    const pad = { l: 40, r: 12, t: 10, b: 24 };
    const pw = w - pad.l - pad.r, ph = h - pad.t - pad.b;
    const yMax = Math.max(60, Math.ceil((Math.max(0, ...vs) + 2) / 10) * 10);
    const x = (t) => pad.l + (1 - (now - t) / WINDOW_S) * pw;
    const y = (v) => pad.t + (1 - v / yMax) * ph;

    ctx.font = "11px " + getComputedStyle(document.body).fontFamily;
    ctx.lineWidth = 1;
    ctx.strokeStyle = cssVar("--chart-grid"); ctx.fillStyle = cssVar("--chart-label");
    ctx.textAlign = "right"; ctx.textBaseline = "middle";
    for (let v = 0; v <= yMax; v += 10) {
      const yy = Math.round(y(v)) + 0.5;
      ctx.beginPath(); ctx.moveTo(pad.l, yy); ctx.lineTo(w - pad.r, yy); ctx.stroke();
      ctx.fillText(v + " V", pad.l - 6, yy);
    }
    ctx.textAlign = "center"; ctx.textBaseline = "top";
    const step = pw < 420 ? 2 : 1;                 // fewer time labels on phones
    for (let m = 5; m >= 0; m--) {
      if (m % step) continue;
      const xx = pad.l + (1 - (m * 60) / WINDOW_S) * pw;
      ctx.fillText(m ? `−${m} min` : "now", Math.min(Math.max(xx, pad.l + 16), w - pad.r - 14), h - pad.b + 7);
    }

    ctx.strokeStyle = cssVar("--chart-limit"); ctx.setLineDash([5, 4]);
    ctx.beginPath(); ctx.moveTo(pad.l, y(LIMIT_V)); ctx.lineTo(w - pad.r, y(LIMIT_V)); ctx.stroke();
    ctx.setLineDash([]);

    if (pts.length > 1) {
      ctx.beginPath();
      pts.forEach((p, i) => (i ? ctx.lineTo(x(p.time), y(p.voltage)) : ctx.moveTo(x(p.time), y(p.voltage))));
      ctx.strokeStyle = cssVar("--chart-line"); ctx.lineWidth = 2; ctx.lineJoin = "round"; ctx.stroke();
      ctx.lineTo(x(pts[pts.length - 1].time), y(0)); ctx.lineTo(x(pts[0].time), y(0)); ctx.closePath();
      ctx.fillStyle = cssVar("--chart-fill"); ctx.fill();
      const last = pts[pts.length - 1];
      ctx.beginPath(); ctx.arc(x(last.time), y(last.voltage), 3.5, 0, Math.PI * 2);
      ctx.fillStyle = cssVar("--chart-line"); ctx.fill();
    }
  }

  NCPad.onState(render);
  window.addEventListener("resize", () => drawChart(lastHistory));
  window.addEventListener("ncpad:theme", () => drawChart(lastHistory));
})();
