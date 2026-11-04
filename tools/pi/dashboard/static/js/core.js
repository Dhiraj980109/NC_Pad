/* NC-Pad dashboard core: state polling, API client, PIN unlock, top bar,
   dialogs and toasts. Page scripts subscribe with NCPad.onState(fn). */
(function () {
  "use strict";

  const PIN_KEY = "ncpad.pin";
  const POLL_MS = 1000;
  const FRESH_S = 3;
  const $ = (id) => document.getElementById(id);
  const listeners = [];
  let latest = null;

  function storage(kind) {
    try { return window[kind]; } catch (e) { return null; }
  }
  function getPin() { const s = storage("sessionStorage"); try { return (s && s.getItem(PIN_KEY)) || ""; } catch (e) { return ""; } }
  function setPin(pin) { const s = storage("sessionStorage"); try { if (!s) return; pin ? s.setItem(PIN_KEY, pin) : s.removeItem(PIN_KEY); } catch (e) {} }

  /* ---------------- API ---------------- */
  async function api(url, { method = "GET", json, form } = {}) {
    const headers = {};
    const pin = getPin();
    if (pin) headers["X-NC-Pad-Pin"] = pin;
    let body;
    if (json !== undefined) { headers["Content-Type"] = "application/json"; body = JSON.stringify(json); }
    if (form) body = form;
    let res;
    try {
      res = await fetch(url, { method, headers, body, cache: "no-store" });
    } catch (e) {
      throw new Error("The Pi did not respond. Check the network connection.");
    }
    let data = {};
    try { data = await res.json(); } catch (e) { /* non-JSON error page */ }
    if (res.status === 413) throw new Error("File is too large.");
    if (!res.ok) {
      if (res.status === 403 && pin) { setPin(""); updateLock(); }
      throw new Error(data.error || `Request failed (${res.status}).`);
    }
    return data;
  }

  /* ---------------- derived state ---------------- */
  function derive(s) {
    const now = Date.now() / 1000;
    const rxFresh = s.last_rx != null && now - s.last_rx < FRESH_S;
    const statusFresh = s.updated != null && now - s.updated < FRESH_S;
    const fwBusy = !!(s.firmware && s.firmware.status === "running");
    const idleEmpty = s.connected && s.controller_state === "IDLE" && s.polarity === "NONE";
    const live = s.connected && statusFresh && !fwBusy;
    const stopped = s.controller_state === "MANUAL_STOP";
    return {
      rxFresh, statusFresh, fwBusy, stopped, unlocked: !!getPin(),
      live: s.connected && statusFresh,
      canService: live && idleEmpty,
      canSettings: live && (idleEmpty || stopped),
      canStop: live && !NOT_STOPPABLE.includes(s.controller_state),
      canResume: live && stopped,
    };
  }

  const NOT_STOPPABLE = ["IDLE", "MANUAL_STOP", "FAULT_LATCHED", "UNKNOWN"];
  const STATE_TONE = {
    IDLE: "tone-ok", CHARGING: "tone-accent", CHARGED_WAIT: "tone-ok", RETRY_WAIT: "tone-warn",
    MANUAL_STOP: "tone-warn", FAULT_LATCHED: "tone-bad", UNKNOWN: "",
  };
  function stateTone(name) { return STATE_TONE[name] != null ? STATE_TONE[name] : "tone-info"; }
  function label(name) { return (name || "UNKNOWN").replace(/_/g, " "); }

  /* ---------------- top bar ---------------- */
  function renderShell(s, d) {
    const pill = $("link-pill");
    let tone, text;
    if (d.fwBusy) { tone = "warn"; text = "Firmware update"; }
    else if (!s.connected) { tone = "bad"; text = "Disconnected"; }
    else if (!d.rxFresh) { tone = "warn"; text = "No data"; }
    else if (!d.statusFresh) { tone = "warn"; text = "No status"; }
    else { tone = "ok"; text = "Live"; }
    pill.className = "pill " + tone;
    pill.querySelector(".pill-text").textContent = text;
    pill.title = s.device || "";

    const st = $("state-pill");
    st.textContent = d.live ? label(s.controller_state) : "—";
    st.className = "pill pill-state " + (d.live ? stateTone(s.controller_state) : "");

    $("foot-device").textContent = s.device || "—";
    $("stop-btn").hidden = !d.canStop;
    $("resume-btn").hidden = !d.canResume;

    let banner = null;
    if (d.fwBusy) banner = ["tone-warn", "Firmware update in progress. Monitoring and controls are paused until it finishes."];
    else if (!s.connected) banner = ["tone-bad", "No serial link to the controller. " + (s.error || "")];
    else if (!d.rxFresh) banner = ["tone-warn", "The serial port is open but no data is arriving. Check the TX/RX wiring and that the controller is running."];
    else if (!d.statusFresh) banner = ["tone-warn", "Data is arriving but no valid status line was parsed. Check the event log."];
    else if (s.controller_state === "FAULT_LATCHED") banner = ["tone-bad", "Fault latched. Relays are held open; inspect the event log."];
    else if (d.stopped) banner = ["tone-warn", "Charging stopped by operator. Relays are open and the charger is off until you resume or the drone is removed. CV/CC can be changed on the Controls page."];
    const el = $("banner");
    if (banner) { el.className = "banner " + banner[0]; $("banner-text").textContent = banner[1]; el.hidden = false; }
    else el.hidden = true;
  }

  async function poll() {
    try {
      const s = await api("/api/state");
      latest = s;
      const d = derive(s);
      renderShell(s, d);
      listeners.forEach((fn) => { try { fn(s, d); } catch (e) { console.error(e); } });
    } catch (e) {
      const pill = $("link-pill");
      pill.className = "pill bad";
      pill.querySelector(".pill-text").textContent = "Dashboard offline";
      const el = $("banner");
      el.className = "banner tone-bad"; $("banner-text").textContent = e.message; el.hidden = false;
    }
    setTimeout(poll, POLL_MS);
  }

  /* ---------------- unlock ---------------- */
  function updateLock() {
    document.body.classList.toggle("unlocked", !!getPin());
    if (latest) listeners.forEach((fn) => { try { fn(latest, derive(latest)); } catch (e) {} });
  }

  function askForPin() {
    if (latest && latest.controls_enabled === false) {
      toast("Remote controls are disabled on the Pi (NC_PAD_WEB_PIN is not set).", "warn"); return;
    }
    $("pin-error").hidden = true; $("pin-input").value = "";
    $("pin-dialog").showModal(); $("pin-input").focus();
  }

  /* Stop and Resume live in the top bar so they are on every page. Stopping is
     the safe direction, so it sends at once with no confirmation step. */
  function setupChargeButtons() {
    const send = async (btn, key) => {
      if (!getPin()) { toast("Unlock controls first, then press again.", "warn"); askForPin(); return; }
      btn.classList.add("busy"); btn.disabled = true;
      try { const r = await api("/api/command", { method: "POST", json: { key } }); toast(r.message, "ok"); }
      catch (e) { toast(e.message, "bad", 10000); }
      finally { btn.classList.remove("busy"); btn.disabled = false; }
    };
    $("stop-btn").addEventListener("click", (e) => send(e.currentTarget, "S"));
    $("resume-btn").addEventListener("click", (e) => send(e.currentTarget, "R"));
  }

  function setupLock() {
    const dlg = $("pin-dialog");
    $("lock-btn").addEventListener("click", () => {
      if (getPin()) { setPin(""); updateLock(); toast("Controls locked.", "info"); return; }
      askForPin();
    });
    $("pin-cancel").addEventListener("click", () => dlg.close());
    $("pin-form").addEventListener("submit", async (ev) => {
      ev.preventDefault();
      const btn = $("pin-submit");
      setPin($("pin-input").value);
      btn.classList.add("busy"); btn.disabled = true;
      try {
        await api("/api/auth", { method: "POST" });
        dlg.close(); updateLock(); toast("Controls unlocked for this tab.", "ok");
      } catch (e) {
        setPin("");
        $("pin-error").textContent = e.message; $("pin-error").hidden = false;
      } finally { btn.classList.remove("busy"); btn.disabled = false; }
    });
  }

  /* ---------------- confirm & toast ---------------- */
  function confirmAction(title, text, okLabel = "Confirm") {
    const dlg = $("confirm-dialog");
    $("confirm-title").textContent = title; $("confirm-text").textContent = text; $("confirm-ok").textContent = okLabel;
    return new Promise((resolve) => {
      dlg.addEventListener("close", () => resolve(dlg.returnValue === "ok"), { once: true });
      dlg.returnValue = ""; dlg.showModal();
    });
  }

  function toast(message, kind = "info", ms = 4500) {
    const el = document.createElement("div");
    el.className = "toast " + kind; el.textContent = message;
    $("toasts").appendChild(el);
    setTimeout(() => el.remove(), ms);
  }

  /* ---------------- theme & nav ---------------- */
  function setupChrome() {
    $("theme-btn").addEventListener("click", () => {
      const root = document.documentElement;
      const dark = root.dataset.theme ? root.dataset.theme === "dark" : matchMedia("(prefers-color-scheme: dark)").matches;
      root.dataset.theme = dark ? "light" : "dark";
      try { localStorage.setItem("ncpad.theme", root.dataset.theme); } catch (e) {}
      window.dispatchEvent(new Event("ncpad:theme"));
    });
    // Inside the NC-Pad Android app: let the user change the Pi address.
    if (window.NCPadAndroid) {
      const btn = $("app-address");
      btn.hidden = false;
      btn.addEventListener("click", () => window.NCPadAndroid.changeAddress());
    }
    const sidebar = $("sidebar"), scrim = $("scrim");
    const close = () => { sidebar.classList.remove("open"); scrim.hidden = true; };
    $("menu-btn").addEventListener("click", () => { sidebar.classList.add("open"); scrim.hidden = false; });
    scrim.addEventListener("click", close);
  }

  /* ---------------- helpers for pages ---------------- */
  function fmt(v, digits = 2, unit = "") {
    if (v == null || Number.isNaN(Number(v))) return "—";
    return Number(v).toFixed(digits) + (unit ? " " + unit : "");
  }
  function clock(t) {
    if (!t) return "";
    return new Date(t * 1000).toLocaleTimeString([], { hour12: false });
  }
  function cssVar(name) { return getComputedStyle(document.documentElement).getPropertyValue(name).trim(); }

  window.NCPad = {
    api, toast, confirm: confirmAction, onState: (fn) => listeners.push(fn),
    get state() { return latest; }, derive, label, stateTone, fmt, clock, cssVar,
    isUnlocked: () => !!getPin(),
  };

  setupChrome();
  setupLock();
  setupChargeButtons();
  updateLock();
  poll();
})();
