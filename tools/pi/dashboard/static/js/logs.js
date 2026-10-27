/* Event log page: full controller + dashboard log with filtering and export. */
(function () {
  "use strict";
  const { api, clock } = NCPad;
  const $ = (id) => document.getElementById(id);
  const STATUS_LINE = /^(ADC raw:|Output Current:)/;
  let lines = [];
  let source = "all";

  function level(text) {
    if (/fault|error|fail|cancelled|refused|not confirmed/i.test(text)) return "lvl-bad";
    if (/warn|retry|timeout|abort/i.test(text)) return "lvl-warn";
    return "";
  }

  function visible() {
    const q = $("log-search").value.trim().toLowerCase();
    const showStatus = $("log-status").checked;
    return lines.filter((l) =>
      (source === "all" || l.source === source) &&
      (showStatus || !STATUS_LINE.test(l.text)) &&
      (!q || l.text.toLowerCase().includes(q)));
  }

  function render() {
    const view = $("log-view");
    const rows = visible();
    const atBottom = view.scrollHeight - view.scrollTop - view.clientHeight < 40;
    const frag = document.createDocumentFragment();
    for (const l of rows) {
      const row = document.createElement("div");
      row.className = "log-row " + level(l.text);
      const t = document.createElement("span"); t.className = "t"; t.textContent = clock(l.t);
      const src = document.createElement("span"); src.className = "src src-" + l.source;
      src.textContent = l.source === "web" ? "Dashboard" : "Controller";
      const msg = document.createElement("span"); msg.className = "msg"; msg.textContent = l.text;
      row.append(t, src, msg); frag.appendChild(row);
    }
    view.replaceChildren(frag);
    $("log-meta").textContent = `Showing ${rows.length.toLocaleString()} of ${lines.length.toLocaleString()} entries (the Pi keeps the latest 1,000).`;
    if ($("log-follow").checked && (atBottom || view.dataset.first !== "0")) view.scrollTop = view.scrollHeight;
    view.dataset.first = "0";
  }

  async function load() {
    try {
      const data = await api("/api/logs");
      const changed = data.lines.length !== lines.length ||
        (data.lines.length && lines.length && data.lines[data.lines.length - 1].t !== lines[lines.length - 1].t);
      lines = data.lines;
      if (changed) render();
    } catch (e) { /* the top bar already reports connectivity */ }
    setTimeout(load, 2000);
  }

  $("log-search").addEventListener("input", render);
  $("log-status").addEventListener("change", render);
  document.querySelectorAll(".seg").forEach((b) => b.addEventListener("click", () => {
    document.querySelectorAll(".seg").forEach((x) => x.classList.toggle("active", x === b));
    source = b.dataset.source; render();
  }));
  $("log-download").addEventListener("click", () => {
    const text = visible().map((l) => `${new Date(l.t * 1000).toISOString()}\t${l.source}\t${l.text}`).join("\n") + "\n";
    const name = `ncpad-log-${new Date().toISOString().slice(0, 19).replace(/[:T]/g, "-")}.txt`;
    if (window.NCPadAndroid) { window.NCPadAndroid.saveText(name, text); return; }  // Android app: save via the app
    const a = document.createElement("a");
    a.href = URL.createObjectURL(new Blob([text], { type: "text/plain" }));
    a.download = name;
    a.click(); setTimeout(() => URL.revokeObjectURL(a.href), 1000);
  });

  load();
})();
