// Self-contained HTML page for durablekv_inspect. The tool substitutes __DKV_DATA__ with a
// JSON snapshot (and __DKV_REFRESH__ with a meta-refresh tag in --watch mode). No network,
// no external scripts or fonts.
#pragma once

namespace durablekv {

constexpr const char* kViewerTemplate = R"DKVHTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
__DKV_REFRESH__
<title>DurableKV Inspector</title>
<style>
:root {
  --bg: #fafaf8; --panel: #ffffff; --ink: #1c1c1a; --muted: #6b6a64; --line: #e3e1da;
  --flush: #2a7ab0; --compact: #b8641b; --move: #8a8a82; --wal: #3d8b5f; --warn: #c0392b;
  --file: #3a5ba9;
}
@media (prefers-color-scheme: dark) {
  :root:not([data-theme="light"]) {
    --bg: #14150f; --panel: #1d1e17; --ink: #ecebe4; --muted: #9b9a90; --line: #33342b;
    --flush: #5aa9de; --compact: #e08a3c; --move: #7d7d74; --wal: #5fbf8a; --warn: #ff7a66;
    --file: #7f9bef;
  }
}
:root[data-theme="dark"] {
  --bg: #14150f; --panel: #1d1e17; --ink: #ecebe4; --muted: #9b9a90; --line: #33342b;
  --flush: #5aa9de; --compact: #e08a3c; --move: #7d7d74; --wal: #5fbf8a; --warn: #ff7a66;
  --file: #7f9bef;
}
* { box-sizing: border-box; }
body { margin: 0; background: var(--bg); color: var(--ink);
  font: 14px/1.45 system-ui, -apple-system, "Segoe UI", sans-serif; }
main { max-width: 1100px; margin: 0 auto; padding: 20px 16px 48px; }
h1 { font-size: 20px; margin: 0 0 2px; }
h2 { font-size: 13px; text-transform: uppercase; letter-spacing: .06em; color: var(--muted);
  margin: 28px 0 10px; font-weight: 600; }
.sub { color: var(--muted); font-size: 12px; word-break: break-all; }
.cards { display: grid; grid-template-columns: repeat(auto-fit, minmax(150px, 1fr)); gap: 10px; margin-top: 16px; }
.card, .panel { background: var(--panel); border: 1px solid var(--line); border-radius: 10px; padding: 12px 14px; }
.card .v { font-size: 20px; font-weight: 600; font-variant-numeric: tabular-nums; }
.card .k { color: var(--muted); font-size: 12px; }
svg { width: 100%; height: auto; display: block; }
svg text { fill: var(--muted); font: 11px system-ui, sans-serif; }
.file { fill: var(--file); stroke: var(--panel); stroke-width: 1; cursor: pointer; }
.file:hover, .file.sel { stroke: var(--ink); stroke-width: 1.5; }
.lane-line { stroke: var(--line); stroke-width: 1; }
.bar { height: 10px; background: var(--line); border-radius: 5px; position: relative; overflow: hidden; }
.bar > i { position: absolute; inset: 0 auto 0 0; background: var(--file); border-radius: 5px; }
.bar.due > i { background: var(--warn); }
.bar.wal > i { background: var(--wal); }
.row { display: grid; grid-template-columns: 70px 1fr 170px; gap: 12px; align-items: center; padding: 5px 0; }
.row .r { text-align: right; color: var(--muted); font-variant-numeric: tabular-nums; font-size: 12px; }
.due-note { color: var(--warn); font-weight: 600; }
table { width: 100%; border-collapse: collapse; font-size: 13px; }
th, td { text-align: left; padding: 6px 8px; border-bottom: 1px solid var(--line); vertical-align: top; }
th { color: var(--muted); font-weight: 500; font-size: 12px; }
td.n { font-variant-numeric: tabular-nums; }
.pill { display: inline-block; padding: 1px 8px; border-radius: 10px; font-size: 11px; font-weight: 600; color: #fff; }
.pill.flush { background: var(--flush); } .pill.compaction { background: var(--compact); }
.pill.trivial { background: var(--move); } .pill.open { background: var(--wal); }
#detail { min-height: 44px; font-size: 13px; color: var(--muted); }
#detail b { color: var(--ink); }
code { background: var(--line); padding: 1px 5px; border-radius: 4px; font-size: 12px; }
.legend { display: flex; gap: 14px; flex-wrap: wrap; font-size: 12px; color: var(--muted); margin-top: 6px; }
.legend i { display: inline-block; width: 10px; height: 10px; border-radius: 2px; margin-right: 5px; }
@media (max-width: 560px) { .row { grid-template-columns: 54px 1fr; } .row .r { grid-column: 1 / -1; text-align: left; } }
</style>
</head>
<body>
<main>
  <h1>DurableKV Inspector</h1>
  <div class="sub" id="meta"></div>
  <div class="cards" id="cards"></div>

  <h2>Write path</h2>
  <div class="panel" id="writepath"></div>

  <h2>LSM tree</h2>
  <div class="panel">
    <div id="tree"></div>
    <div id="detail">Click a table to see its details.</div>
    <div class="legend">
      <span><i style="background:var(--file)"></i>SSTable (x-span = its key range, shade = size)</span>
      <span>L0 tables may overlap and are stacked; L1+ tile without overlap</span>
    </div>
  </div>

  <h2>Levels vs compaction triggers</h2>
  <div class="panel" id="levels"></div>

  <h2>Flush and compaction timeline</h2>
  <div class="panel" id="timeline"></div>
</main>

<script id="data" type="application/json">__DKV_DATA__</script>
<script>
"use strict";
const D = JSON.parse(document.getElementById("data").textContent);
const SVGNS = "http://www.w3.org/2000/svg";

function el(tag, attrs, kids, ns) {
  const e = ns ? document.createElementNS(SVGNS, tag) : document.createElement(tag);
  for (const k in (attrs || {})) {
    if (k === "text") e.textContent = attrs[k]; else e.setAttribute(k, attrs[k]);
  }
  for (const c of (kids || [])) e.appendChild(c);
  return e;
}
const svg = (t, a, k) => el(t, a, k, true);
const fmtNum = n => Math.round(n).toLocaleString("en-US");
function fmtBytes(b) {
  if (b >= 1048576) return (b / 1048576).toFixed(1) + " MiB";
  if (b >= 1024) return (b / 1024).toFixed(1) + " KiB";
  return b + " B";
}
function showKey(k) {
  let s = "";
  for (const ch of k) { const c = ch.charCodeAt(0); s += (c < 32 || c > 126) ? "·" : ch; }
  return s.length > 28 ? s.slice(0, 27) + "…" : s;
}
function setText(id, nodes) {
  const root = document.getElementById(id);
  root.replaceChildren(...nodes);
  return root;
}

const events = D.events || [];
const flushes = events.filter(e => e.kind === "flush");
const compactions = events.filter(e => e.kind === "compaction" && !e.trivial);
const allFiles = D.levels.flatMap(l => l.files);
const sstBytes = D.levels.reduce((s, l) => s + l.bytes, 0);

// ---- header
document.getElementById("meta").textContent =
  D.dir + "  ·  snapshot " + new Date(D.generated_ms).toLocaleTimeString();
const written = flushes.reduce((s, e) => s + e.bytes, 0) + compactions.reduce((s, e) => s + e.out_bytes, 0);
const cards = [
  ["Entries in tables", fmtNum(allFiles.reduce((s, f) => s + f.entries, 0))],
  ["Tables on disk", fmtNum(allFiles.length)],
  ["Table bytes", fmtBytes(sstBytes)],
  ["Last sequence", fmtNum(D.last_seq)],
  ["Flushes / compactions", events.length ? flushes.length + " / " + compactions.length : "—"],
  ["Flushed + compacted", events.length ? fmtBytes(written) : "—"],
];
setText("cards", cards.map(([k, v]) =>
  el("div", { class: "card" }, [el("div", { class: "v", text: v }), el("div", { class: "k", text: k })])));

// ---- write path
(function () {
  const live = D.wals.filter(w => w.live);
  const bytes = live.reduce((s, w) => s + w.valid_bytes, 0);
  const recs = live.reduce((s, w) => s + w.records, 0);
  const torn = live.reduce((s, w) => s + (w.file_bytes - w.valid_bytes), 0);
  const fill = Math.min(1, bytes / D.config.memtable_bytes);
  const kids = [];
  kids.push(el("div", { text: "put() → append to WAL + fdatasync (acknowledged) → memtable → flush to an L0 SSTable" }));
  kids.push(el("div", { class: "row" }, [
    el("div", { text: "WAL" }),
    el("div", { class: "bar wal" }, [el("i", { style: "width:" + (fill * 100).toFixed(1) + "%" })]),
    el("div", { class: "r", text: fmtNum(recs) + " records · " + fmtBytes(bytes) }),
  ]));
  kids.push(el("div", { class: "sub", text:
    "Unflushed data ≈ the live WAL (" + live.length + " file" + (live.length === 1 ? "" : "s") +
    "); the memtable flushes at ~" + fmtBytes(D.config.memtable_bytes) + " of memtable memory." +
    (torn ? " " + torn + " torn-tail bytes would be discarded on recovery." : "") }));
  setText("writepath", kids);
})();

// ---- LSM tree diagram
const sel = { node: null };
(function () {
  const W = 1000, PAD = 90, RIGHT = 12, ROW_GAP = 14, LANE_H = 15;
  const keys = [...new Set(allFiles.flatMap(f => [f.smallest, f.largest]))].sort();
  const rank = new Map(keys.map((k, i) => [k, i]));
  const span = Math.max(1, keys.length - 1);
  const x = k => PAD + (rank.get(k) / span) * (W - PAD - RIGHT);

  // Lay out rows: L0 gets one lane per overlapping table, deeper levels a single lane.
  let y = 6;
  // Hide empty levels below the deepest populated one so the diagram stays compact.
  const deepest = Math.max(1, ...D.levels.filter(l => l.files.length).map(l => l.level));
  const rows = D.levels.filter(l => l.level <= deepest).map(l => {
    const files = [...l.files].sort((a, b) => a.smallest < b.smallest ? -1 : a.smallest > b.smallest ? 1 : 0);
    const laneEnd = [];
    const placed = files.map(f => {
      const x1 = x(f.smallest), x2 = Math.max(x(f.largest), x1 + 3);
      let lane = laneEnd.findIndex(end => end + 1 < x1);
      if (lane < 0) { lane = laneEnd.length; laneEnd.push(0); }
      laneEnd[lane] = x2;
      return { f, x1, x2, lane };
    });
    const lanes = Math.max(1, laneEnd.length);
    const row = { l, placed, y, h: lanes * LANE_H };
    y += row.h + ROW_GAP;
    return row;
  });
  const H = y;
  const maxSize = Math.max(1, ...allFiles.map(f => f.size));
  const root = svg("svg", { viewBox: "0 0 " + W + " " + H, role: "img", "aria-label": "LSM tree levels and tables" });
  for (const r of rows) {
    root.appendChild(svg("text", { x: 4, y: r.y + 11, text: "L" + r.l.level }));
    root.appendChild(svg("text", { x: 4, y: r.y + 24, text: r.l.files.length + " tbl" }));
    root.appendChild(svg("line", { class: "lane-line", x1: PAD, x2: W - RIGHT, y1: r.y + r.h + 6, y2: r.y + r.h + 6 }));
    for (const p of r.placed) {
      const rect = svg("rect", {
        class: "file", x: p.x1.toFixed(1), y: r.y + p.lane * LANE_H,
        width: (p.x2 - p.x1).toFixed(1), height: LANE_H - 3, rx: 2,
        "fill-opacity": (0.3 + 0.7 * p.f.size / maxSize).toFixed(2),
      });
      rect.appendChild(svg("title", { text: "#" + p.f.n + " · " + fmtBytes(p.f.size) }));
      rect.addEventListener("click", () => {
        if (sel.node) sel.node.classList.remove("sel");
        sel.node = rect; rect.classList.add("sel");
        const d = document.getElementById("detail");
        const b = t => el("b", { text: t });
        d.replaceChildren(
          b("table #" + p.f.n), document.createTextNode(" in L" + r.l.level + " · "),
          b(fmtNum(p.f.entries)), document.createTextNode(" entries · "),
          b(fmtBytes(p.f.size)), document.createTextNode(" · keys "),
          b(showKey(p.f.smallest)), document.createTextNode(" … "), b(showKey(p.f.largest)));
      });
      root.appendChild(rect);
    }
  }
  if (!allFiles.length) {
    root.appendChild(svg("text", { x: PAD, y: 20, text: "No SSTables yet: all data is still in the WAL / memtable." }));
  }
  setText("tree", [root]);
})();

// ---- level bars
(function () {
  const kids = [];
  for (const l of D.levels) {
    if (!l.files.length && l.level > 0) continue;
    const due = l.score >= 1;
    const pct = Math.min(1, l.score) * 100;
    kids.push(el("div", { class: "row" }, [
      el("div", { text: "L" + l.level }),
      el("div", { class: "bar" + (due ? " due" : "") }, [el("i", { style: "width:" + pct.toFixed(1) + "%" })]),
      el("div", { class: "r" }, [
        el("span", { class: due ? "due-note" : "", text: l.level === 0
          ? l.files.length + " / " + D.config.l0_trigger + " files"
          : fmtBytes(l.bytes) + " / " + fmtBytes(l.target) }),
        document.createTextNode(due ? " — compaction due" : ""),
      ]),
    ]));
  }
  setText("levels", kids);
})();

// ---- timeline
(function () {
  const root = document.getElementById("timeline");
  if (!events.length) {
    setText("timeline", [el("div", { class: "sub" }, [
      document.createTextNode("No event log. Open the database with "),
      el("code", { text: "Options::event_log_path" }),
      document.createTextNode(" and pass "), el("code", { text: "--events <file>" }),
      document.createTextNode(" to see flushes and compactions over time."),
    ])]);
    return;
  }
  const W = 1000, H = 130, PAD = 8, BASE = H - 20;
  const t0 = events[0].t, t1 = Math.max(events[events.length - 1].t, t0 + 1);
  const x = t => PAD + ((t - t0) / (t1 - t0)) * (W - 2 * PAD);
  const maxB = Math.max(1, ...events.map(e => e.bytes || e.out_bytes || e.in_bytes || 0));
  const chart = svg("svg", { viewBox: "0 0 " + W + " " + H, role: "img", "aria-label": "Event timeline" });
  chart.appendChild(svg("line", { class: "lane-line", x1: PAD, x2: W - PAD, y1: BASE, y2: BASE }));
  for (const e of events) {
    const b = e.bytes || e.out_bytes || e.in_bytes || 0;
    const h = e.kind === "open" ? 14 : 6 + Math.sqrt(b / maxB) * (BASE - 14);
    const color = e.kind === "flush" ? "var(--flush)" : e.kind === "open" ? "var(--wal)"
      : e.trivial ? "var(--move)" : "var(--compact)";
    const bar = svg("rect", { x: (x(e.t) - 1.5).toFixed(1), y: (BASE - h).toFixed(1), width: 3, height: h.toFixed(1), fill: color, rx: 1 });
    bar.appendChild(svg("title", { text: describe(e) }));
    chart.appendChild(bar);
  }
  chart.appendChild(svg("text", { x: PAD, y: H - 4, text: new Date(t0).toLocaleTimeString() }));
  const endLabel = svg("text", { x: W - PAD, y: H - 4, "text-anchor": "end", text: new Date(t1).toLocaleTimeString() });
  chart.appendChild(endLabel);

  const recent = events.slice(-14).reverse();
  const table = el("table", {}, [
    el("thead", {}, [el("tr", {}, ["time", "event", "details"].map(h => el("th", { text: h })))]),
    el("tbody", {}, recent.map(e => el("tr", {}, [
      el("td", { class: "n", text: new Date(e.t).toLocaleTimeString() }),
      el("td", {}, [el("span", { class: "pill " + (e.kind === "compaction" && e.trivial ? "trivial" : e.kind), text: e.kind === "compaction" && e.trivial ? "move" : e.kind })]),
      el("td", { text: describe(e) }),
    ]))),
  ]);
  const legend = el("div", { class: "legend" }, [
    el("span", {}, [el("i", { style: "background:var(--flush)" }), document.createTextNode("flush")]),
    el("span", {}, [el("i", { style: "background:var(--compact)" }), document.createTextNode("compaction")]),
    el("span", {}, [el("i", { style: "background:var(--move)" }), document.createTextNode("trivial move")]),
    el("span", { text: "bar height ∝ √bytes" }),
  ]);
  setText("timeline", [chart, legend, el("div", { style: "height:10px" }), table]);

  function describe(e) {
    if (e.kind === "flush")
      return "table #" + e.files.join(", #") + " · " + fmtNum(e.entries) + " entries · " + fmtBytes(e.bytes) + " · " + e.ms.toFixed(1) + " ms";
    if (e.kind === "compaction") {
      const from = e.inputs.map(i => "L" + i.level + "×" + i.files.length).join(" + ");
      if (e.trivial) return from + " → L" + e.output_level + " (file moved, no I/O)";
      return from + " → L" + e.output_level + " · " + fmtBytes(e.in_bytes) + " → " + fmtBytes(e.out_bytes) +
        (e.drop_tombstones ? " · tombstones dropped" : "") + " · " + e.ms.toFixed(1) + " ms";
    }
    if (e.kind === "open")
      return "recovered " + fmtNum(e.wal_records_recovered) + " WAL records" +
        (e.wal_bytes_discarded ? ", discarded " + e.wal_bytes_discarded + " torn bytes" : "") + " · " + e.tables + " tables";
    return e.kind;
  }
})();
</script>
</body>
</html>
)DKVHTML";

}  // namespace durablekv
