/* Charge curve page: edit, read, write, open and save the NPB curve. Writes go
   through the server and MCU checks; this page only explains them early. */
(function () {
  "use strict";
  const { api, toast, fmt } = NCPad;
  const $ = (id) => document.getElementById(id);
  const form = $("curve-form");
  const SVG = "http://www.w3.org/2000/svg";
  const NUMBERS = ["cc", "tc", "cv", "fv", "cc_timeout", "cv_timeout", "fv_timeout", "stage", "preset", "temp_comp"];
  const FLAGS = ["cc_timeout_on", "cv_timeout_on", "fv_timeout_on", "curve_enabled"];
  const TEMP = ["Off", "−3 mV", "−4 mV", "−5 mV"];
  const PRESET = ["User-defined", "Curve 1", "Curve 2", "Curve 3"];
  const onOff = (v) => (v ? "On" : "Off");
  const ROWS = [
    ["Stages", (c) => c.stage],
    ["Curve selection", (c) => PRESET[c.preset]],
    ["CC", (c) => fmt(c.cc, 2, "A")],
    ["TC", (c) => fmt(c.tc, 2, "A")],
    ["CV", (c) => fmt(c.cv, 2, "V")],
    ["FV", (c) => fmt(c.fv, 2, "V")],
    ["CC timeout", (c) => `${onOff(c.cc_timeout_on)}, ${c.cc_timeout} min`],
    ["CV timeout", (c) => `${onOff(c.cv_timeout_on)}, ${c.cv_timeout} min`],
    ["Float timeout", (c) => `${onOff(c.fv_timeout_on)}, ${c.fv_timeout} min`],
    ["Temperature comp.", (c) => TEMP[c.temp_comp]],
    ["Curve mode", (c) => onOff(c.curve_enabled)],
  ];

  let current = null;       // latest { s, d }
  let meta = null;
  let filled = false;       // the editor holds a real curve, not page defaults
  let checkTimer = null;

  function editor() {
    const c = {};
    NUMBERS.forEach((k) => { c[k] = Number(form.elements[k].value); });
    FLAGS.forEach((k) => { c[k] = form.elements[k].checked; });
    return c;
  }

  function fill(curve, client, project) {
    NUMBERS.forEach((k) => { form.elements[k].value = curve[k]; });
    FLAGS.forEach((k) => { form.elements[k].checked = !!curve[k]; });
    if (client != null) form.elements.client.value = client;
    if (project != null) form.elements.project.value = project;
    filled = true;
    changed();
  }

  /* ---------------- derived views ---------------- */
  function changed() {
    const c = editor();
    const twoStage = c.stage === 2;
    document.querySelectorAll("[data-float]").forEach((el) => { el.classList.toggle("curve-off", twoStage); });
    if (twoStage) form.elements.fv_timeout_on.checked = false;
    form.elements.cc_timeout.disabled = !c.cc_timeout_on;
    form.elements.cv_timeout.disabled = !c.cv_timeout_on;
    form.elements.fv_timeout.disabled = !form.elements.fv_timeout_on.checked;
    drawChart(editor());
    renderCompare();
    clearTimeout(checkTimer);
    checkTimer = setTimeout(check, 200);
  }

  let verdict = { problems: [], warnings: [] };
  async function check() {
    try {
      verdict = await api("/api/curve/check", { method: "POST", json: { curve: editor() } });
    } catch (e) { return; }
    const list = $("curve-warnings");
    list.textContent = "";
    verdict.problems.forEach((text) => addNote(list, text, "tone-bad"));
    verdict.warnings.forEach((text) => addNote(list, text, "tone-warn"));
    list.hidden = !list.children.length;
    renderGate();
  }

  function addNote(list, text, tone) {
    const li = document.createElement("li");
    li.className = tone;
    li.textContent = text;
    list.appendChild(li);
  }

  function renderCompare() {
    const held = current && current.s.curve;
    const c = editor();
    const body = $("curve-compare");
    body.textContent = "";
    let differs = 0;
    ROWS.forEach(([name, value]) => {
      const tr = document.createElement("tr");
      const mine = String(value(c));
      const theirs = held ? String(value(held)) : "—";
      if (held && mine !== theirs) { tr.className = "curve-diff"; differs++; }
      [name, mine, theirs].forEach((text) => {
        const td = document.createElement("td");
        td.textContent = text;
        tr.appendChild(td);
      });
      body.appendChild(tr);
    });
    const sync = $("curve-sync");
    if (!held) { sync.textContent = "Not read yet"; sync.className = "tag"; }
    else if (differs) { sync.textContent = `${differs} unsaved ${differs === 1 ? "change" : "changes"}`; sync.className = "tag tone-warn"; }
    else { sync.textContent = "Matches charger"; sync.className = "tag tone-ok"; }
  }

  function renderGate() {
    if (!current) return;
    const { s, d } = current;
    const unlocked = NCPad.isUnlocked();
    const service = unlocked && d.canSettings;
    $("curve-read").disabled = !service;
    $("curve-write").disabled = !service || !s.curve || verdict.problems.length > 0;
    let text;
    if (!d.live) text = "Needs live status from the controller.";
    else if (!d.canSettings) text = "Available with the pad empty and the controller IDLE, or after a manual stop.";
    else if (!unlocked) text = "Unlock controls to read or write the charger.";
    else if (!s.curve) text = "Read the charger first, so a write starts from what it holds.";
    else if (verdict.problems.length) text = "Fix the settings marked above before writing.";
    else text = "Writes confirm the charger OFF, then verify every changed setting by reading it back.";
    $("curve-gate").textContent = text;
  }

  function render(s, d) {
    current = { s, d };
    renderGate();
    const id = s.npb_identity;
    if (id) {
      const parts = [id.model, id.serial && `S/N ${id.serial}`, id.date && `made ${id.date}`, id.rev && `rev ${id.rev}`];
      $("curve-identity").textContent = parts.filter(Boolean).join(" · ");
    }
    $("curve-restart").textContent = s.curve ? fmt(s.curve.restart_v, 2, "V") : "—";
    $("curve-status").textContent = s.curve ? "0x" + s.curve.status.toString(16).toUpperCase().padStart(4, "0") : "—";
    if (s.curve && !filled) fill(s.curve);
    renderCompare();
  }

  /* ---------------- chart ---------------- */
  /* Voltage and current have different units, so they get a panel each over
     the same stage axis rather than sharing a scale. */
  function element(name, attrs, text) {
    const el = document.createElementNS(SVG, name);
    Object.entries(attrs).forEach(([k, v]) => el.setAttribute(k, v));
    if (text != null) el.textContent = text;
    return el;
  }

  function panel(svg, top, height, W, stops, points, unit, labels, max, min) {
    const left = 44, right = W - 14;
    const X = (t) => left + t * (right - left);
    const Y = (v) => top + height - ((v - min) / (max - min)) * height;
    [min, max].forEach((v) => {
      svg.appendChild(element("line", { x1: left, x2: right, y1: Y(v), y2: Y(v), class: "curve-grid-line" }));
      svg.appendChild(element("text", { x: left - 6, y: Y(v) + 4, "text-anchor": "end", class: "curve-axis" }, `${Math.round(v)} ${unit}`));
    });
    stops.slice(1, -1).forEach((stop) => {
      svg.appendChild(element("line", { x1: X(stop.at), x2: X(stop.at), y1: top, y2: top + height, class: "curve-grid-line" }));
    });
    svg.appendChild(element("polyline", {
      points: points.map(([t, v]) => `${X(t)},${Y(v)}`).join(" "), class: "curve-line",
    }));
    labels.forEach(([t, v, text, anchor]) => {
      const dy = Y(v) - top < 18 ? 16 : -8;
      svg.appendChild(element("circle", { cx: X(t), cy: Y(v), r: 4, class: "curve-dot" }));
      svg.appendChild(element("text", { x: X(t), y: Y(v) + dy, "text-anchor": anchor, class: "curve-label" }, text));
    });
    return X;
  }

  function drawChart(c) {
    const host = $("curve-chart");
    host.textContent = "";
    if (![c.cc, c.tc, c.cv, c.fv].every(Number.isFinite)) return;
    const W = Math.max(host.clientWidth, 320), H = 300;
    const svg = element("svg", { viewBox: `0 0 ${W} ${H}`, width: "100%", height: H });
    const three = c.stage !== 2;
    const stops = three
      ? [{ at: 0 }, { at: 0.4 }, { at: 0.72 }, { at: 1 }]
      : [{ at: 0 }, { at: 0.5 }, { at: 1 }];
    const bend = stops[1].at, end = stops[2].at;
    const startV = Math.max(c.cv * 0.82, 1);
    const vPoints = [[0, startV], [bend, c.cv], [end, c.cv]];
    const iPoints = [[0, c.cc], [bend, c.cc], [end, c.tc]];
    if (three) { vPoints.push([end, c.fv], [1, c.fv]); iPoints.push([1, c.tc * 0.3]); }
    const vMax = Math.ceil(Math.max(c.cv, 1) / 10) * 10 + 10, vMin = Math.floor(startV / 10) * 10 - 10;
    const iMax = Math.ceil(Math.max(c.cc, 1) * 1.25 / 5) * 5;   // headroom for the CC label

    const vLabels = [[bend, c.cv, `CV ${fmt(c.cv, 2, "V")}`, "middle"]];
    if (three) vLabels.push([1, c.fv, `FV ${fmt(c.fv, 2, "V")}`, "end"]);
    const iLabels = [[bend, c.cc, `CC ${fmt(c.cc, 2, "A")}`, "middle"], [end, c.tc, `TC ${fmt(c.tc, 2, "A")}`, three ? "middle" : "end"]];

    svg.appendChild(element("text", { x: 44, y: 14, class: "curve-panel-title" }, "Voltage"));
    const X = panel(svg, 26, 92, W, stops, vPoints, "V", vLabels, vMax, Math.max(vMin, 0));
    svg.appendChild(element("text", { x: 44, y: 148, class: "curve-panel-title" }, "Current"));
    panel(svg, 160, 92, W, stops, iPoints, "A", iLabels, iMax, 0);

    const names = three ? ["CC stage", "CV stage", "Float stage"] : ["CC stage", "CV stage"];
    names.forEach((name, i) => {
      svg.appendChild(element("text", {
        x: X((stops[i].at + stops[i + 1].at) / 2), y: H - 14, "text-anchor": "middle", class: "curve-axis",
      }, name));
    });
    host.appendChild(svg);
  }

  /* ---------------- actions ---------------- */
  async function run(button, fn) {
    button.classList.add("busy"); button.disabled = true;
    try { await fn(); }
    catch (e) { toast(e.message, "bad", 9000); }
    finally { button.classList.remove("busy"); button.disabled = false; renderGate(); }
  }

  $("curve-read").addEventListener("click", (e) => run(e.currentTarget, async () => {
    const r = await api("/api/curve/read", { method: "POST" });
    fill(r.curve);
    toast("Curve read from the charger.", "ok");
  }));

  $("curve-write").addEventListener("click", (e) => run(e.currentTarget, async () => {
    const lines = verdict.warnings.length ? verdict.warnings.join(" ") + " " : "";
    const ok = await NCPad.confirm("Write curve to charger", lines +
      "The charger keeps these settings and the next charge uses them.", lines ? "Write anyway" : "Write curve");
    if (!ok) return;
    const r = await api("/api/curve/write", { method: "POST", json: { curve: editor(), acknowledged: true } });
    toast(r.message, r.power_cycle ? "warn" : "ok", r.power_cycle ? 12000 : 5000);
  }));

  $("curve-defaults").addEventListener("click", () => {
    if (meta) { fill(meta.defaults); toast("Factory values loaded into the editor. Nothing was written.", "info"); }
  });

  $("curve-open").addEventListener("click", () => $("curve-file").click());
  $("curve-file").addEventListener("change", async (e) => {
    const file = e.target.files[0];
    e.target.value = "";
    if (!file) return;
    try {
      const r = await api("/api/curve/parse", { method: "POST", json: { text: await file.text() } });
      fill(r.curve, r.client, r.project);
      toast(`Loaded ${file.name} into the editor. Nothing was written.`, "ok");
    } catch (err) { toast(err.message, "bad", 7000); }
  });

  $("curve-save").addEventListener("click", (e) => run(e.currentTarget, async () => {
    const r = await api("/api/curve/csv", {
      method: "POST",
      json: { curve: editor(), client: form.elements.client.value, project: form.elements.project.value },
    });
    const link = document.createElement("a");
    link.href = URL.createObjectURL(new Blob([r.text], { type: "text/csv" }));
    link.download = r.filename;
    link.click();
    URL.revokeObjectURL(link.href);
  }));

  form.addEventListener("input", changed);
  form.addEventListener("submit", (e) => e.preventDefault());
  window.addEventListener("resize", () => drawChart(editor()));
  window.addEventListener("ncpad:theme", () => drawChart(editor()));

  (async function start() {
    meta = await api("/api/curve/meta");
    const limits = { cc: meta.cc, tc: meta.tc, cv: meta.voltage, fv: meta.voltage,
                     cc_timeout: meta.timeout, cv_timeout: meta.timeout, fv_timeout: meta.timeout };
    Object.entries(limits).forEach(([name, [min, max]]) => {
      form.elements[name].min = min; form.elements[name].max = max;
    });
    const held = NCPad.state && NCPad.state.curve;
    fill(held || meta.defaults);
    filled = !!held;
  })().catch((e) => toast(e.message, "bad"));

  NCPad.onState(render);
})();
