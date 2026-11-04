/* Charge history page: sessions and saved events from the Pi's history file. */
(function () {
  "use strict";
  const { api, toast, fmt } = NCPad;
  const $ = (id) => document.getElementById(id);
  const REFRESH_MS = 10000;
  const SOURCE_LABEL = { mcu: "Controller", web: "Dashboard", pi: "Charge" };

  function when(t) {
    if (!t) return "—";
    const d = new Date(t * 1000);
    return d.toLocaleDateString([], { day: "2-digit", month: "short" }) + " " + d.toLocaleTimeString([], { hour12: false });
  }

  function span(from, to) {
    if (!from || !to) return "—";
    const m = Math.round((to - from) / 60);
    return m < 60 ? `${m} min` : `${Math.floor(m / 60)} h ${m % 60} min`;
  }

  function cell(tr, text, cls) {
    const td = document.createElement("td");
    td.textContent = text;
    if (cls) td.className = cls;
    tr.appendChild(td);
  }

  function renderSessions(rows) {
    const body = $("sessions");
    if (!rows.length) return;
    body.replaceChildren(...rows.map((r) => {
      const tr = document.createElement("tr");
      cell(tr, when(r.started));
      cell(tr, when(r.full_at), r.full_at ? "good" : "");
      cell(tr, r.stopped ? when(r.stopped) : "Charging now");
      cell(tr, span(r.started, r.full_at));
      cell(tr, span(r.started, r.stopped));
      cell(tr, `${fmt(r.start_v, 1)} → ${fmt(r.end_v, 1)} V`);
      cell(tr, fmt(r.peak_a, 2, "A"));
      cell(tr, `${fmt(r.cv, 2, "V")} / ${fmt(r.cc, 2, "A")}`);
      cell(tr, r.stop_reason || "—");
      return tr;
    }));
  }

  function renderEvents(rows) {
    const ul = $("hist-events");
    if (!rows.length) return;
    ul.replaceChildren(...rows.map((e) => {
      const li = document.createElement("li");
      li.className = "events-wide";
      const t = document.createElement("span"); t.className = "t"; t.textContent = when(e.t);
      const src = document.createElement("span"); src.className = "src src-" + e.source;
      src.textContent = SOURCE_LABEL[e.source] || e.source;
      const msg = document.createElement("span"); msg.className = "msg"; msg.textContent = e.text; msg.title = e.text;
      li.append(t, src, msg);
      return li;
    }));
  }

  async function load() {
    try {
      const h = await api("/api/history");
      renderSessions(h.sessions);
      renderEvents(h.events);
      const kb = Math.max(1, Math.round(h.size_bytes / 1024));
      $("hist-meta").textContent = h.error
        ? `History is not being saved: ${h.error}`
        : `Saved permanently on the Pi · ${h.sessions.length} session${h.sessions.length === 1 ? "" : "s"} shown · ${kb.toLocaleString()} KB used`;
    } catch (e) { /* the top bar already reports connectivity */ }
    setTimeout(load, REFRESH_MS);
  }

  document.querySelectorAll("[data-csv]").forEach((btn) => btn.addEventListener("click", async () => {
    const name = `ncpad-${btn.dataset.csv}.csv`;
    try {
      const res = await fetch(`/api/history/${btn.dataset.csv}.csv`, { cache: "no-store" });
      const text = await res.text();
      if (window.NCPadAndroid) { window.NCPadAndroid.saveText(name, text); return; }  // Android app saves it
      const a = document.createElement("a");
      a.href = URL.createObjectURL(new Blob([text], { type: "text/csv" }));
      a.download = name;
      a.click(); setTimeout(() => URL.revokeObjectURL(a.href), 1000);
    } catch (e) { toast("Could not download the file.", "bad"); }
  }));

  load();
})();
