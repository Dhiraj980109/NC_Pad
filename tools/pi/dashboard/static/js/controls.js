/* Controls page: interlock checklist, charge profile, relays, manual restart.
   Buttons are enabled from the live state; the server and MCU re-check. */
(function () {
  "use strict";
  const { api, toast, fmt } = NCPad;
  const $ = (id) => document.getElementById(id);
  const MANUAL_MAX_V = 50.4;
  let current = null;

  function manualReady(s, d) {
    return d.live && s.controller_state === "CHARGED_WAIT" && ["FORWARD", "REVERSE"].includes(s.polarity) &&
      s.voltage != null && s.voltage < MANUAL_MAX_V;
  }

  function render(s, d) {
    current = { s, d };
    const unlocked = NCPad.isUnlocked();
    const checks = {
      link: s.connected && !d.fwBusy,
      fresh: d.statusFresh,
      idle: d.live && (s.controller_state === "IDLE" || d.stopped),
      empty: d.live && (s.polarity === "NONE" || d.stopped),
      unlocked,
    };
    document.querySelectorAll("#checks li").forEach((li) => {
      const ok = checks[li.dataset.check];
      li.className = ok ? "pass" : "fail";
    });

    const allowed = {
      settings: unlocked && d.canSettings,
      relay: unlocked && d.canService && s.relays != null,
      stop: unlocked && d.canStop,
      resume: unlocked && d.canResume,
      manual: unlocked && manualReady(s, d) && !d.fwBusy,
    };
    document.querySelectorAll("[data-needs]").forEach((el) => {
      if (!el.classList.contains("busy")) el.disabled = !allowed[el.dataset.needs];
    });

    $("tgt-cv").textContent = fmt(s.cv_target, 2, "V");
    $("tgt-cc").textContent = fmt(s.cc_target, 2, "A");
    $("cur-cv").textContent = s.cv != null ? fmt(s.cv, 2, "V") : "Press Read";
    $("cur-cc").textContent = s.cc != null ? fmt(s.cc, 2, "A") : "Press Read";
    const mode = $("ctl-relay-mode");
    mode.textContent = s.relay_mode || "—";
    mode.className = "tag " + (s.relay_mode === "MANUAL" ? "tone-warn" : s.relay_mode === "AUTO" ? "tone-ok" : "");

    let reason;
    if (manualReady(s, d)) reason = `Pack at ${fmt(s.voltage, 2, "V")} on ${s.polarity.toLowerCase()} polarity is ready to restart.`;
    else if (d.live && s.controller_state === "CHARGED_WAIT") reason = `Waiting for the pack to fall below ${MANUAL_MAX_V} V.`;
    else reason = `Available in CHARGED_WAIT with a connected pack below ${MANUAL_MAX_V} V.`;
    $("manual-reason").textContent = reason;
  }

  async function run(button, fn) {
    button.classList.add("busy"); button.disabled = true;
    try { const r = await fn(); toast(r.message || "Done.", "ok"); return true; }
    catch (e) { toast(e.message, "bad", 7000); return false; }
    finally { button.classList.remove("busy"); if (current) render(current.s, current.d); }
  }

  document.querySelectorAll("[data-command]").forEach((btn) => {
    btn.addEventListener("click", async () => {
      const text = btn.dataset.confirm;
      if (text && !(await NCPad.confirm("Confirm command", text, "Send command"))) return;
      run(btn, () => api("/api/command", { method: "POST", json: { key: btn.dataset.command } }));
    });
  });

  document.querySelectorAll("form.setpoint").forEach((form) => {
    form.addEventListener("submit", (ev) => {
      ev.preventDefault();
      const input = form.elements.value;
      if (!input.reportValidity()) return;
      const btn = form.querySelector("button");
      run(btn, () => api("/api/profile", { method: "POST", json: { key: form.dataset.key, value: Number(input.value) } }))
        .then((ok) => { if (ok) input.value = ""; });
    });
  });

  NCPad.onState(render);
})();
