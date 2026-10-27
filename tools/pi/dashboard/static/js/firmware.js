/* Firmware page: file selection, preconditions, upload, and live progress
   of the background update job reported in /api/state (state.firmware). */
(function () {
  "use strict";
  const { api, toast, clock } = NCPad;
  const $ = (id) => document.getElementById(id);
  const STEPS = ["enter", "erase", "write", "verify", "start"];
  let file = null;
  let current = null;
  let uploading = false;

  /* Maps the updater's messages (pi_flash.py) to a step. */
  function stepOf(fw) {
    const m = (fw.message || "") + " " + (fw.log || []).map((l) => l.text).join(" ");
    if (fw.status === "done" || /App is running/.test(m)) return 5;
    if (/Starting the app|Verified/.test(m)) return 4;
    if (fw.progress > 0 || /Writing/.test(m)) return 2;
    if (/Erasing/.test(m)) return 1;
    return 0;
  }

  function renderJob(fw) {
    const status = fw.status || "idle";
    const tag = $("fw-status");
    tag.textContent = { idle: "Idle", running: "In progress", done: "Completed", failed: "Failed" }[status];
    tag.className = "tag " + ({ running: "tone-info", done: "tone-ok", failed: "tone-bad" }[status] || "");

    if (fw.filename) {
      const size = fw.size ? ` · ${fw.size.toLocaleString()} bytes` : "";
      const when = fw.started ? ` · started ${clock(fw.started)}` : "";
      $("fw-file-info").textContent = `${fw.filename}${size}${fw.recover ? " · recovery mode" : ""}${when}`;
    }

    const step = status === "idle" ? -1 : stepOf(fw);
    document.querySelectorAll("#stepper li").forEach((li, i) => {
      li.className = "";
      if (status === "idle") return;
      if (i < step || status === "done") li.className = "done";
      else if (i === step) li.className = status === "failed" ? "failed" : "active";
    });

    const bar = $("fw-bar");
    bar.style.width = (status === "done" ? 100 : status === "idle" ? 0 : Math.max(fw.progress || 0, step >= 1 ? 3 : 1)) + "%";
    bar.className = "progress-bar" + (status === "done" ? " ok" : status === "failed" ? " bad" : "");
    $("fw-message").textContent = status === "idle" ? "Select a firmware file to begin." : fw.message || "";
    $("fw-message").classList.toggle("muted", status === "idle");

    const log = $("fw-log");
    const lines = fw.log || [];
    if (log.childElementCount !== lines.length) {
      log.replaceChildren(...lines.map((l) => {
        const li = document.createElement("li");
        const t = document.createElement("span"); t.className = "t"; t.textContent = clock(l.t);
        li.append(t, document.createTextNode(l.text));
        return li;
      }));
      log.scrollTop = log.scrollHeight;
    }
  }

  function render(s, d) {
    current = { s, d };
    const fw = s.firmware || {};
    renderJob(fw);
    const recover = $("fw-recover").checked;
    const unlocked = NCPad.isUnlocked();
    const ready = recover || d.canService;
    const checks = { file: !!file, unlocked, ready };
    document.querySelectorAll("#fw-checks li").forEach((li) => {
      li.className = checks[li.dataset.check] ? "pass" : "fail";
      if (li.dataset.check === "ready") li.textContent = recover ? "Recovery mode: live status not required" : "Controller IDLE with the pad empty";
    });
    $("fw-start").disabled = uploading || d.fwBusy || !(file && unlocked && ready);
  }

  function pick(f) {
    if (!f) return;
    if (!/\.(elf|bin)$/i.test(f.name)) { toast("Choose an .elf or .bin firmware file.", "warn"); return; }
    file = f;
    $("dropzone").classList.add("has-file");
    $("dz-title").textContent = f.name;
    $("dz-sub").textContent = `${f.size.toLocaleString()} bytes · modified ${new Date(f.lastModified).toLocaleString()}`;
    if (current) render(current.s, current.d);
  }

  const dz = $("dropzone");
  $("fw-file").addEventListener("change", (e) => pick(e.target.files[0]));
  ["dragenter", "dragover"].forEach((ev) => dz.addEventListener(ev, (e) => { e.preventDefault(); dz.classList.add("drag"); }));
  ["dragleave", "drop"].forEach((ev) => dz.addEventListener(ev, (e) => { e.preventDefault(); dz.classList.remove("drag"); }));
  dz.addEventListener("drop", (e) => pick(e.dataTransfer.files[0]));
  $("fw-recover").addEventListener("change", () => current && render(current.s, current.d));

  $("fw-start").addEventListener("click", async () => {
    const recover = $("fw-recover").checked;
    const ok = await NCPad.confirm(recover ? "Recovery flash" : "Flash firmware",
      `Write ${file.name} to the controller? The pad is offline for about a minute.` +
      (recover ? " Press RESET on the Nucleo right after starting." : ""), "Flash firmware");
    if (!ok) return;
    const form = new FormData();
    form.append("file", file);
    form.append("recover", recover ? "1" : "0");
    const btn = $("fw-start");
    uploading = true; btn.classList.add("busy"); btn.disabled = true;
    try {
      const r = await api("/api/firmware", { method: "POST", form });
      toast(r.message, recover ? "warn" : "info", 8000);
    } catch (e) {
      toast(e.message, "bad", 9000);
    } finally {
      uploading = false; btn.classList.remove("busy");
      if (current) render(current.s, current.d);
    }
  });

  NCPad.onState(render);
})();
