#!/usr/bin/env python3
"""Zero-dependency browser helper & live telemetry UI for ProsperoSunshine's control socket (TCP 47995).

Usage:
  python3 scripts/ps5_control_ui.py --ps5-host 192.168.1.10 --bind 0.0.0.0 --port 47996
"""

import argparse
import collections
import json
import os
import re
import socket
import threading
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HTML_PAGE = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ps5disp · ProsperoSunshine Control &amp; Live Stats</title>
<style>
  :root {
    --bg: #0b0e13;
    --card: #131822;
    --card-alt: #0f131b;
    --border: #232c3b;
    --text: #e6ebf2;
    --muted: #8b95a7;
    --accent: #3b82f6;
    --accent-hover: #2563eb;
    --ok: #22c55e;
    --warn: #f59e0b;
    --err: #ef4444;
    --mono: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    padding: 20px 14px 48px;
    background: var(--bg);
    color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
    line-height: 1.45;
  }
  .wrap { max-width: 860px; margin: 0 auto; display: grid; gap: 14px; }
  header { display: flex; align-items: center; justify-content: space-between; gap: 12px; flex-wrap: wrap; }
  h1 { margin: 0; font-size: 1.25rem; font-weight: 650; letter-spacing: -0.015em; }
  .sub { color: var(--muted); font-size: 0.82rem; }
  .header-right { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
  .card {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 16px 18px;
  }
  .card h2 {
    margin: 0 0 12px;
    font-size: 0.92rem;
    font-weight: 600;
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 8px;
    flex-wrap: wrap;
  }
  .kpi-grid {
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(135px, 1fr));
    gap: 10px;
  }
  .kpi {
    background: var(--card-alt);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 10px 12px;
  }
  .kpi .k { color: var(--muted); font-size: 0.69rem; text-transform: uppercase; letter-spacing: 0.05em; }
  .kpi .v { font-family: var(--mono); font-size: 1.15rem; font-weight: 650; margin-top: 3px; }
  .kpi .s { color: var(--muted); font-size: 0.72rem; margin-top: 2px; font-family: var(--mono); }
  .grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(150px, 1fr)); gap: 10px 14px; }
  .kv { font-size: 0.82rem; }
  .kv .k { color: var(--muted); font-size: 0.7rem; text-transform: uppercase; letter-spacing: 0.04em; }
  .kv .v { font-family: var(--mono); margin-top: 2px; word-break: break-all; }
  .badge {
    display: inline-flex; align-items: center; gap: 6px;
    padding: 3px 10px; border-radius: 999px; font-size: 0.73rem; font-weight: 600;
    border: 1px solid var(--border); background: var(--card-alt);
  }
  .badge.usb { border-color: rgba(34,197,94,0.45); color: #86efac; }
  .badge.live { border-color: rgba(59,130,246,0.45); color: #93c5fd; }
  .dot { width: 7px; height: 7px; border-radius: 50%; background: var(--muted); }
  .dot.ok { background: var(--ok); }
  .dot.warn { background: var(--warn); }
  .dot.err { background: var(--err); }
  .chart-wrap {
    margin-top: 12px;
    background: var(--card-alt);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 10px 12px 8px;
  }
  .chart-head {
    display: flex; justify-content: space-between; align-items: center;
    font-size: 0.74rem; color: var(--muted); margin-bottom: 6px; flex-wrap: wrap; gap: 8px;
  }
  .legend { display: flex; gap: 12px; align-items: center; font-family: var(--mono); }
  .swatch { display: inline-block; width: 10px; height: 3px; border-radius: 2px; margin-right: 4px; vertical-align: middle; }
  canvas { width: 100%; height: 140px; display: block; }
  table { width: 100%; border-collapse: collapse; font-size: 0.82rem; }
  th, td { text-align: left; padding: 8px 6px; border-bottom: 1px solid var(--border); font-family: var(--mono); }
  th { color: var(--muted); font-size: 0.7rem; text-transform: uppercase; letter-spacing: 0.04em; font-family: inherit; }
  tr:last-child td { border-bottom: 0; }
  .empty { color: var(--muted); font-size: 0.82rem; font-style: italic; }
  .two-col { display: grid; grid-template-columns: repeat(auto-fit, minmax(290px, 1fr)); gap: 14px; }
  form { display: flex; gap: 8px; flex-wrap: wrap; }
  input {
    flex: 1 1 130px;
    background: var(--bg);
    border: 1px solid var(--border);
    border-radius: 8px;
    color: var(--text);
    padding: 9px 11px;
    font-size: 0.9rem;
    font-family: var(--mono);
    outline: none;
  }
  input:focus { border-color: var(--accent); }
  input.pin {
    font-size: 1.35rem;
    letter-spacing: 0.35em;
    text-align: center;
    max-width: 170px;
  }
  button {
    background: var(--accent);
    color: #fff;
    border: 0;
    border-radius: 8px;
    padding: 9px 14px;
    font-size: 0.86rem;
    font-weight: 600;
    cursor: pointer;
    white-space: nowrap;
  }
  button:hover { background: var(--accent-hover); }
  button.secondary {
    background: #1d2432;
    border: 1px solid var(--border);
    color: var(--text);
    padding: 5px 10px;
    font-size: 0.76rem;
  }
  button.secondary:hover { background: #273042; }
  button.danger {
    background: rgba(239,68,68,0.16);
    border: 1px solid rgba(239,68,68,0.45);
    color: #fca5a5;
    padding: 4px 9px;
    font-size: 0.75rem;
  }
  button.danger:hover { background: rgba(239,68,68,0.28); }
  .out {
    margin-top: 8px;
    font-family: var(--mono);
    font-size: 0.8rem;
    padding: 7px 10px;
    border-radius: 8px;
    background: var(--bg);
    border: 1px solid var(--border);
    white-space: pre-wrap;
    display: none;
  }
  .out.show { display: block; }
  .out.ok { border-color: rgba(34,197,94,0.45); color: #86efac; }
  .out.err { border-color: rgba(239,68,68,0.45); color: #fca5a5; }
  .tip { margin-top: 8px; font-size: 0.78rem; color: var(--muted); }
  a { color: #60a5fa; text-decoration: none; }
  a:hover { text-decoration: underline; }
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div>
      <h1>ps5disp · ProsperoSunshine Control &amp; Stats</h1>
      <div class="sub">Live telemetry &amp; pairing bridge for PS5 (<span id="target-label">…</span>)</div>
    </div>
    <div class="header-right">
      <span class="badge" id="transport-badge"><span class="dot" id="transport-dot"></span><span id="transport-text">idle</span></span>
      <span class="badge"><span id="ctrl-dot" class="dot"></span><span id="ctrl-badge">checking…</span></span>
      <button type="button" class="secondary" id="pause-btn" onclick="togglePause()">Pause</button>
    </div>
  </header>

  <section class="card">
    <h2>
      <span>Live Stream Telemetry <span class="badge live" id="stream-app-badge" style="margin-left:6px;display:none"></span></span>
      <span class="sub" id="last-poll">—</span>
    </h2>
    <div class="kpi-grid">
      <div class="kpi"><div class="k">Sent Bitrate</div><div class="v" id="k-sent">—</div><div class="s" id="k-target">target —</div></div>
      <div class="kpi"><div class="k">ENet RTT</div><div class="v" id="k-rtt">—</div><div class="s" id="k-rtt-note">USB-C target &lt;5 ms</div></div>
      <div class="kpi"><div class="k">Codec &amp; Mode</div><div class="v" id="k-mode">—</div><div class="s" id="k-codec">—</div></div>
      <div class="kpi"><div class="k">Virtual Pads</div><div class="v" id="k-pads">—</div><div class="s" id="k-role">—</div></div>
      <div class="kpi"><div class="k">Recoveries</div><div class="v" id="k-rec">—</div><div class="s" id="k-uptime">uptime —</div></div>
    </div>
    <div class="chart-wrap">
      <div class="chart-head">
        <span>60 s rolling bitrate &amp; ENet RTT</span>
        <div class="legend">
          <span><span class="swatch" style="background:#3b82f6"></span>sent Mbps</span>
          <span><span class="swatch" style="background:#475569"></span>target Mbps</span>
          <span><span class="swatch" style="background:#22c55e"></span>RTT ms</span>
        </div>
      </div>
      <canvas id="telemetry-chart" width="800" height="140"></canvas>
    </div>
  </section>

  <section class="card">
    <h2><span>Paired Devices &amp; Active Streams</span></h2>
    <div id="devices-wrap" class="empty">Waiting for data…</div>
    <div class="tip">When <code>address</code> is <code>127.0.0.1</code>, Moonlight is running strictly over the <strong>USB-C Mux</strong> (zero Wi-Fi required).</div>
  </section>

  <div class="two-col">
    <section class="card">
      <h2>Pair Moonlight PIN</h2>
      <form onsubmit="return submitPin(event)">
        <input id="pin-input" class="pin" inputmode="numeric" maxlength="4" pattern="\d{4}" placeholder="0000" autocomplete="off" required>
        <button type="submit">Approve PIN</button>
      </form>
      <div id="pin-out" class="out"></div>
      <div class="tip">Keep the 4-digit PIN popup open in Moonlight while clicking <strong>Approve PIN</strong>.</div>
    </section>

    <section class="card">
      <h2>Built-in HTTPS Web UI (47990)</h2>
      <form onsubmit="return submitWebLogin(event)">
        <input id="wl-user" placeholder="username" autocomplete="off" required>
        <input id="wl-pass" type="password" placeholder="password" autocomplete="new-password" required>
        <button type="submit">Set Login</button>
      </form>
      <div id="wl-out" class="out"></div>
      <div class="tip">Enables <code>https://&lt;ps5-ip&gt;:47990</code> (set <code>take_over_at_console</code>, profiles, bitrate/codec prefs).</div>
    </section>
  </div>

  <div class="two-col">
    <section class="card">
      <h2>PS5 Host Identity</h2>
      <div class="grid">
        <div class="kv"><div class="k">Hostname</div><div class="v" id="st-host">—</div></div>
        <div class="kv"><div class="k">State</div><div class="v" id="st-state">—</div></div>
        <div class="kv"><div class="k">LAN Ctrl</div><div class="v" id="st-lan">—</div></div>
        <div class="kv"><div class="k">LocalIP</div><div class="v" id="st-ip">—</div></div>
        <div class="kv" style="grid-column:1/-1"><div class="k">Unique ID</div><div class="v" id="st-uid">—</div></div>
      </div>
      <div class="tip">If <code>127.0.0.1</code> looks greyed out after a restart before pairing, delete the card in Moonlight and re-add <code>127.0.0.1</code>.</div>
    </section>

    <section class="card">
      <h2>Raw Control Command</h2>
      <form onsubmit="return submitCmd(event)">
        <input id="cmd-input" placeholder="STATUS, STREAMS, DEVICES, PAIRINGS" autocomplete="off" required>
        <button type="submit">Send</button>
      </form>
      <div id="cmd-out" class="out"></div>
    </section>
  </div>
</div>

<script>
let paused = false;
let timer = null;

function showOut(id, ok, text) {
  const el = document.getElementById(id);
  el.textContent = text;
  el.className = "out show " + (ok ? "ok" : "err");
}

function fmtDur(secs) {
  const s = Number(secs || 0);
  const h = Math.floor(s / 3600);
  const m = Math.floor((s % 3600) / 60);
  const r = Math.floor(s % 60);
  return h > 0 ? `${h}h ${m}m ${r}s` : (m > 0 ? `${m}m ${r}s` : `${r}s`);
}

function togglePause() {
  paused = !paused;
  document.getElementById("pause-btn").textContent = paused ? "Resume" : "Pause";
  if (!paused) refreshStatus();
}

function drawChart(history) {
  const canvas = document.getElementById("telemetry-chart");
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth || 760;
  const h = 140;
  if (canvas.width !== Math.round(w * dpr) || canvas.height !== Math.round(h * dpr)) {
    canvas.width = Math.round(w * dpr);
    canvas.height = Math.round(h * dpr);
  }
  const ctx = canvas.getContext("2d");
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);

  const padL = 38, padR = 36, padT = 10, padB = 20;
  const pw = w - padL - padR, ph = h - padT - padB;

  ctx.strokeStyle = "#1f2735";
  ctx.lineWidth = 1;
  for (let i = 0; i <= 3; i++) {
    const y = padT + (ph * i) / 3;
    ctx.beginPath(); ctx.moveTo(padL, y); ctx.lineTo(w - padR, y); ctx.stroke();
  }

  if (!history || history.length < 2) {
    ctx.fillStyle = "#64748b";
    ctx.font = "12px ui-monospace, monospace";
    ctx.fillText("collecting samples…", padL + 8, padT + ph / 2);
    return;
  }

  const maxMbps = Math.max(10, ...history.map(p => Math.max(p.sent_kbps || 0, p.kbps || 0) / 1000)) * 1.15;
  const maxRtt = Math.max(10, ...history.map(p => p.rtt_ms || 0)) * 1.25;

  const xAt = i => padL + (i / Math.max(1, history.length - 1)) * pw;
  const yMbps = v => padT + ph - (Math.max(0, v) / maxMbps) * ph;
  const yRtt = v => padT + ph - (Math.max(0, v) / maxRtt) * ph;

  ctx.fillStyle = "#64748b";
  ctx.font = "10px ui-monospace, monospace";
  ctx.textAlign = "right";
  ctx.fillText(maxMbps.toFixed(0) + "M", padL - 5, padT + 8);
  ctx.fillText("0M", padL - 5, padT + ph + 3);
  ctx.textAlign = "left";
  ctx.fillStyle = "#4ade80";
  ctx.fillText(maxRtt.toFixed(0) + "ms", w - padR + 5, padT + 8);
  ctx.fillText("0ms", w - padR + 5, padT + ph + 3);

  function line(vals, yFn, color, width) {
    ctx.strokeStyle = color;
    ctx.lineWidth = width;
    ctx.beginPath();
    vals.forEach((v, i) => {
      const x = xAt(i), y = yFn(v);
      if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
    });
    ctx.stroke();
  }

  line(history.map(p => (p.kbps || 0) / 1000), yMbps, "#475569", 1.25);
  line(history.map(p => (p.sent_kbps || 0) / 1000), yMbps, "#3b82f6", 2);
  line(history.map(p => p.rtt_ms || 0), yRtt, "#22c55e", 1.75);
}

async function endStream(uuid) {
  if (!confirm("End active stream " + uuid + "?")) return;
  try {
    const r = await fetch("/api/cmd", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ cmd: "ENDSTREAM " + uuid }),
    });
    const d = await r.json();
    showOut("cmd-out", d.ok, d.reply || JSON.stringify(d));
    setTimeout(refreshStatus, 400);
  } catch (err) {
    showOut("cmd-out", false, String(err));
  }
}

async function refreshStatus() {
  if (paused) return;
  try {
    const r = await fetch("/api/status", { cache: "no-store" });
    const d = await r.json();
    document.getElementById("target-label").textContent = d.ps5_host + ":" + d.ctrl_port;
    document.getElementById("last-poll").textContent = "updated " + new Date().toLocaleTimeString();

    const dot = document.getElementById("ctrl-dot");
    const badge = document.getElementById("ctrl-badge");
    if (d.ctrl_reachable) {
      dot.className = "dot ok";
      badge.textContent = "ctrl " + d.ctrl_port + " open";
    } else {
      dot.className = "dot err";
      badge.textContent = "ctrl unreachable";
    }

    const si = d.serverinfo || {};
    const cs = d.ctrl_status || {};
    document.getElementById("st-host").textContent = si.hostname || "—";
    document.getElementById("st-state").textContent = si.state || d.serverinfo_error || "—";
    document.getElementById("st-lan").textContent = cs.lan === "1" ? "enabled (47995)" : (cs.lan || "—");
    document.getElementById("st-ip").textContent = si.LocalIP || "—";
    document.getElementById("st-uid").textContent = si.uniqueid || "—";

    const streams = d.streams || [];
    const active = streams[0];
    const tb = document.getElementById("transport-badge");
    const td = document.getElementById("transport-dot");
    const tt = document.getElementById("transport-text");
    const appBadge = document.getElementById("stream-app-badge");

    if (active) {
      const isUsb = active.address === "127.0.0.1";
      tb.className = "badge " + (isUsb ? "usb" : "live");
      td.className = "dot ok";
      tt.textContent = isUsb ? "USB-C Mux (127.0.0.1)" : ("LAN (" + active.address + ")");
      appBadge.style.display = "inline-flex";
      appBadge.textContent = cs.app || "streaming";

      document.getElementById("k-sent").textContent = ((Number(active.sent_kbps || 0)) / 1000).toFixed(2) + " Mbps";
      document.getElementById("k-target").textContent = "target " + ((Number(active.kbps || 0)) / 1000).toFixed(1) + " Mbps";
      const rtt = Number(active.rtt_ms || 0);
      document.getElementById("k-rtt").textContent = rtt + " ms";
      document.getElementById("k-rtt").style.color = rtt <= 5 ? "#86efac" : (rtt <= 12 ? "#fde68a" : "#fca5a5");
      document.getElementById("k-mode").textContent = active.mode || "—";
      document.getElementById("k-codec").textContent = (active.codec || "—") + (active.hdr === "1" ? " HDR" : " SDR");
      document.getElementById("k-pads").textContent = active.pads ?? "0";
      document.getElementById("k-role").textContent = "role: " + (active.role || "—");
      document.getElementById("k-rec").textContent = active.recoveries ?? "0";
      document.getElementById("k-uptime").textContent = "uptime " + fmtDur(active.secs);
    } else {
      tb.className = "badge";
      td.className = "dot";
      tt.textContent = "no active stream";
      appBadge.style.display = "none";
      document.getElementById("k-sent").textContent = "0.00 Mbps";
      document.getElementById("k-target").textContent = "idle";
      document.getElementById("k-rtt").textContent = "—";
      document.getElementById("k-rtt").style.color = "";
      document.getElementById("k-mode").textContent = "—";
      document.getElementById("k-codec").textContent = "—";
      document.getElementById("k-pads").textContent = "0";
      document.getElementById("k-role").textContent = "—";
      document.getElementById("k-rec").textContent = "—";
      document.getElementById("k-uptime").textContent = "uptime —";
    }

    const activeByUuid = {};
    streams.forEach(s => { activeByUuid[s.uuid] = s; });
    const devices = d.devices || [];
    const dw = document.getElementById("devices-wrap");
    if (!devices.length) {
      dw.className = "empty";
      dw.textContent = "No paired devices yet.";
    } else {
      dw.className = "";
      let html = "<table><thead><tr><th>Name</th><th>UUID</th><th>Last Mode</th><th>Status</th><th></th></tr></thead><tbody>";
      devices.forEach(dev => {
        const s = activeByUuid[dev.uuid];
        const status = s ? `${s.address === "127.0.0.1" ? "USB-C" : s.address} · ${s.mode} · ${s.rtt_ms}ms` : "idle";
        const btn = s ? `<button type="button" class="danger" onclick="endStream('${dev.uuid}')">End Stream</button>` : "";
        html += `<tr><td>${dev.name}</td><td>${dev.uuid}</td><td>${dev.mode}</td><td>${status}</td><td style="text-align:right">${btn}</td></tr>`;
      });
      html += "</tbody></table>";
      dw.innerHTML = html;
    }

    drawChart(d.history || []);
  } catch (e) {
    document.getElementById("ctrl-dot").className = "dot err";
    document.getElementById("ctrl-badge").textContent = "helper error";
  }
}

async function submitPin(e) {
  e.preventDefault();
  const pin = document.getElementById("pin-input").value.trim();
  try {
    const r = await fetch("/api/pin", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ pin }),
    });
    const d = await r.json();
    showOut("pin-out", d.ok, d.reply || JSON.stringify(d));
    if (d.ok) document.getElementById("pin-input").value = "";
    setTimeout(refreshStatus, 500);
  } catch (err) {
    showOut("pin-out", false, String(err));
  }
  return false;
}

async function submitWebLogin(e) {
  e.preventDefault();
  const username = document.getElementById("wl-user").value.trim();
  const password = document.getElementById("wl-pass").value;
  try {
    const r = await fetch("/api/weblogin", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ username, password }),
    });
    const d = await r.json();
    const out = document.getElementById("wl-out");
    out.textContent = d.reply || JSON.stringify(d);
    if (d.ok && d.url) {
      out.appendChild(document.createTextNode("  → "));
      const a = document.createElement("a");
      a.href = d.url;
      a.target = "_blank";
      a.rel = "noopener";
      a.textContent = d.url;
      out.appendChild(a);
    }
    out.className = "out show " + (d.ok ? "ok" : "err");
  } catch (err) {
    showOut("wl-out", false, String(err));
  }
  return false;
}

async function submitCmd(e) {
  e.preventDefault();
  const cmd = document.getElementById("cmd-input").value.trim();
  try {
    const r = await fetch("/api/cmd", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ cmd }),
    });
    const d = await r.json();
    showOut("cmd-out", d.ok, d.reply || JSON.stringify(d));
    setTimeout(refreshStatus, 400);
  } catch (err) {
    showOut("cmd-out", false, String(err));
  }
  return false;
}

refreshStatus();
timer = setInterval(refreshStatus, 1000);
</script>
</body>
</html>
"""


def send_ctrl_cmd(host: str, port: int, line: str, timeout: float = 3.0) -> tuple[bool, str]:
    try:
        with socket.create_connection((host, port), timeout=timeout) as s:
            s.settimeout(timeout)
            s.sendall((line + "\n").encode("utf-8"))
            chunks = []
            while True:
                data = s.recv(4096)
                if not data:
                    break
                chunks.append(data)
                if b"\n" in data:
                    break
            reply = b"".join(chunks).decode("utf-8", errors="replace").strip()
            return (not reply.startswith("ERR")), (reply or "(empty reply)")
    except OSError as exc:
        return False, f"ERR connect {host}:{port}: {exc}"


def send_ctrl_multiline(host: str, port: int, line: str, timeout: float = 3.0) -> tuple[bool, list[str]]:
    try:
        with socket.create_connection((host, port), timeout=timeout) as s:
            s.settimeout(timeout)
            s.sendall((line + "\n").encode("utf-8"))
            buf = b""
            while True:
                data = s.recv(4096)
                if not data:
                    break
                buf += data
                lines = [ln.strip() for ln in buf.decode("utf-8", errors="replace").splitlines() if ln.strip()]
                if lines and (lines[-1] == "END" or lines[0].startswith("ERR")):
                    return (not lines[0].startswith("ERR")), lines
            lines = [ln.strip() for ln in buf.decode("utf-8", errors="replace").splitlines() if ln.strip()]
            return bool(lines) and (not lines[0].startswith("ERR")), lines
    except OSError as exc:
        return False, [f"ERR connect {host}:{port}: {exc}"]


def parse_kv_line(line: str) -> dict:
    """Parse 'OK key=val key=val ...' while preserving multi-word values like app=PS5 Screen."""
    if line.startswith("OK "):
        line = line[3:]
    elif line == "OK":
        return {}
    matches = list(re.finditer(r"(?:^|\s)([a-zA-Z_][a-zA-Z0-9_]*)=", line))
    out = {}
    for i, m in enumerate(matches):
        key = m.group(1)
        val_start = m.end()
        val_end = matches[i + 1].start() if i + 1 < len(matches) else len(line)
        out[key] = line[val_start:val_end].strip()
    return out


def parse_streams(lines: list[str]) -> list[dict]:
    streams = []
    for ln in lines:
        if ln == "END" or ln.startswith("ERR") or ln == "OK":
            continue
        kv = parse_kv_line(ln)
        if kv.get("uuid"):
            streams.append(kv)
    return streams


def parse_devices(lines: list[str]) -> list[dict]:
    devices = []
    for ln in lines:
        if ln == "END" or ln.startswith("ERR") or ln == "OK":
            continue
        if ln.startswith("OK "):
            ln = ln[3:]
        parts = ln.split(None, 3)
        if len(parts) >= 4:
            devices.append({"uuid": parts[0], "flag": parts[1], "mode": parts[2], "name": parts[3]})
        elif len(parts) >= 2:
            devices.append({"uuid": parts[0], "flag": parts[1], "mode": "", "name": ""})
    return devices


def check_tcp(host: str, port: int, timeout: float = 1.0) -> bool:
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return True
    except OSError:
        return False


def fetch_serverinfo(host: str, port: int, timeout: float = 1.5) -> tuple[dict, str]:
    url = f"http://{host}:{port}/serverinfo"
    try:
        with urllib.request.urlopen(url, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", errors="replace")
        root = ET.fromstring(raw)
        keys = ("hostname", "state", "uniqueid", "PairStatus", "LocalIP", "HttpsPort", "ExternalPort", "currentgame")
        return {k: (root.findtext(k) or "") for k in keys}, ""
    except (urllib.error.URLError, ET.ParseError, OSError) as exc:
        return {}, str(exc)


def make_handler(cfg, history: collections.deque, hist_lock: threading.Lock):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            if "/api/status" not in (fmt % args):
                print(f"[ps5-ctrl-ui] {self.address_string()} - {fmt % args}", flush=True)

        def _send_json(self, code: int, obj: dict):
            body = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _read_json(self) -> dict:
            length = int(self.headers.get("Content-Length", "0") or "0")
            if length <= 0 or length > 16384:
                return {}
            return json.loads(self.rfile.read(length).decode("utf-8"))

        def do_HEAD(self):
            if self.path == "/" or self.path.startswith("/?"):
                body = HTML_PAGE.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
            else:
                self.send_response(404)
                self.end_headers()

        def do_GET(self):
            if self.path == "/" or self.path.startswith("/?"):
                body = HTML_PAGE.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            if self.path == "/api/status":
                info, err = fetch_serverinfo(cfg.ps5_host, cfg.http_port)
                ok_st, st_line = send_ctrl_cmd(cfg.ps5_host, cfg.ctrl_port, "STATUS", timeout=1.5)
                ctrl_status = parse_kv_line(st_line) if ok_st else {}
                ok_str, str_lines = send_ctrl_multiline(cfg.ps5_host, cfg.ctrl_port, "STREAMS", timeout=1.5)
                streams = parse_streams(str_lines) if ok_str else []
                ok_dev, dev_lines = send_ctrl_multiline(cfg.ps5_host, cfg.ctrl_port, "DEVICES", timeout=1.5)
                devices = parse_devices(dev_lines) if ok_dev else []

                with hist_lock:
                    if streams:
                        s0 = streams[0]
                        history.append(
                            {
                                "ts": round(time.time(), 1),
                                "sent_kbps": int(s0.get("sent_kbps") or 0),
                                "kbps": int(s0.get("kbps") or 0),
                                "rtt_ms": int(s0.get("rtt_ms") or 0),
                            }
                        )
                    else:
                        history.append({"ts": round(time.time(), 1), "sent_kbps": 0, "kbps": 0, "rtt_ms": 0})
                    hist_copy = list(history)

                self._send_json(
                    200,
                    {
                        "ps5_host": cfg.ps5_host,
                        "ctrl_port": cfg.ctrl_port,
                        "http_port": cfg.http_port,
                        "ctrl_reachable": ok_st,
                        "ctrl_status": ctrl_status,
                        "streams": streams,
                        "devices": devices,
                        "history": hist_copy,
                        "serverinfo": info,
                        "serverinfo_error": err,
                    },
                )
                return

            self._send_json(404, {"ok": False, "reply": "not found"})

        def do_POST(self):
            try:
                data = self._read_json()
            except (ValueError, json.JSONDecodeError):
                self._send_json(400, {"ok": False, "reply": "ERR invalid JSON"})
                return

            if self.path == "/api/pin":
                pin = str(data.get("pin", "")).strip()
                if not re.fullmatch(r"\d{4}", pin):
                    self._send_json(400, {"ok": False, "reply": "ERR PIN must be exactly 4 digits"})
                    return
                ok, reply = send_ctrl_cmd(cfg.ps5_host, cfg.ctrl_port, f"PIN {pin}")
                self._send_json(200, {"ok": ok, "reply": reply})
                return

            if self.path == "/api/weblogin":
                user = str(data.get("username", "")).strip()
                pw = str(data.get("password", ""))
                if not user or not pw or any(ch.isspace() for ch in user) or any(ch.isspace() for ch in pw):
                    self._send_json(
                        400,
                        {"ok": False, "reply": "ERR username and password must be non-empty with no whitespace"},
                    )
                    return
                ok, reply = send_ctrl_cmd(cfg.ps5_host, cfg.ctrl_port, f"WEBLOGIN SET {user} {pw}")
                self._send_json(
                    200,
                    {
                        "ok": ok,
                        "reply": reply,
                        "url": f"https://{cfg.ps5_host}:47990" if ok else "",
                    },
                )
                return

            if self.path == "/api/cmd":
                cmd = str(data.get("cmd", "")).strip()
                if not cmd or "\n" in cmd or "\r" in cmd:
                    self._send_json(400, {"ok": False, "reply": "ERR single-line command required"})
                    return
                if cmd.upper() in ("STREAMS", "DEVICES", "PAIRINGS"):
                    ok, lines = send_ctrl_multiline(cfg.ps5_host, cfg.ctrl_port, cmd)
                    self._send_json(200, {"ok": ok, "reply": "\n".join(lines)})
                else:
                    ok, reply = send_ctrl_cmd(cfg.ps5_host, cfg.ctrl_port, cmd)
                    self._send_json(200, {"ok": ok, "reply": reply})
                return

            self._send_json(404, {"ok": False, "reply": "not found"})

    return Handler


def main():
    p = argparse.ArgumentParser(description="Browser helper & live stats UI for ProsperoSunshine control socket")
    p.add_argument("--ps5-host", default=os.environ.get("PS5_HOST", "192.168.1.10"))
    p.add_argument("--ctrl-port", type=int, default=47995)
    p.add_argument("--http-port", type=int, default=47989)
    p.add_argument("--bind", default="0.0.0.0")
    p.add_argument("--port", type=int, default=47996)
    args = p.parse_args()

    history = collections.deque(maxlen=60)
    hist_lock = threading.Lock()
    server = ThreadingHTTPServer((args.bind, args.port), make_handler(args, history, hist_lock))
    print(
        f"ps5disp control helper listening on http://{args.bind}:{args.port} "
        f"(PS5 {args.ps5_host} ctrl:{args.ctrl_port} http:{args.http_port})",
        flush=True,
    )
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
