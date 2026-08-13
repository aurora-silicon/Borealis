#!/usr/bin/env python3
"""Live GUI for every J813 debug stream at once, in a browser.

WHY THIS EXISTS: the logs that answer a question during bring-up are spread
across four files that scroll independently -- Mu's UART console, m1n1's
hypervisor log for the current boot, AuroraDbg's event journal, and whatever
the WinPE serial shell is saying -- and the interesting moment is usually a
correlation between two of them a second apart. Tailing them in four terminals
loses that ordering; this interleaves them on one timeline with the source
colour-coded, so "Mu published NTAS2003" and "guest enabled SPI 996" line up.

Rotation-aware: the m1n1 boot log is a NEW FILE per boot, so this re-scans for
the newest boot-*.log and follows it without a restart. Truncation and
replacement are both handled (inode + size check), which matters because a
reboot mid-session is the normal case here, not an edge case.

    python3 tools/aurora-logview.py            # opens a browser
    python3 tools/aurora-logview.py --port 8765 --no-open

Read-only. Never writes to, locks, or opens the serial devices themselves --
AuroraDbg owns those, and a second reader on the vUART silently steals bytes
from the agent. It only follows files that something else is already writing.
"""
from __future__ import annotations

import argparse
import json
import os
import queue
import subprocess
import sys
import threading
import time
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

LOG_DIR = Path.home() / "Library/Application Support/AuroraDbg/logs"
SCREENSHOT_TOOL = Path(__file__).resolve().with_name("aurora-screenshot.py")
CAPTURE_MODULE = Path(__file__).resolve().with_name("aurora_fb_capture.py")


class DaemonSession:
    """Speaks AuroraDbg's JSON-RPC directly instead of spawning `abg`.

    WHY: the sampler used to run TWO subprocesses per frame -- one to ask who
    owned the proxy, one to capture -- and each paid a fresh interpreter start
    plus the auroradbg/m1n1 imports. Measured on J813 2026-08-12: ~0.2 s per
    subprocess against 0.039 s for a direct RPC, on a frame whose actual
    framebuffer read was 4160 bytes and 0.00 s. The transport, not the pixels,
    was the frame rate.

    The protocol is newline-delimited JSON-RPC on a unix socket, so this is
    reimplemented here in a few lines rather than importing auroradbg: the
    viewer runs under whatever python3 is on PATH (3.10 here) while the daemon
    needs 3.11+ for tomllib, and importing it would couple the two.

    Falls back to the `abg` CLI when the socket is unavailable, so a viewer
    started before the daemon still works.
    """

    def __init__(self, abg: str):
        self.abg = abg
        self.socket_path = os.environ.get(
            "AURORADBG_SOCKET", f"/tmp/auroradbg-{os.getuid()}.sock")
        self._owner_is_guest = None  # probed lazily, invalidated on error

    def _rpc(self, method: str, params: dict, timeout: float) -> dict:
        import socket as _socket
        import uuid as _uuid
        sock = _socket.socket(_socket.AF_UNIX, _socket.SOCK_STREAM)
        sock.settimeout(timeout)
        try:
            sock.connect(self.socket_path)
            sock.sendall(json.dumps({
                "jsonrpc": "2.0", "id": str(_uuid.uuid4()),
                "method": method, "params": params,
            }).encode() + b"\n")
            with sock.makefile("rb", buffering=0) as stream:
                reply = json.loads(stream.readline())
        finally:
            sock.close()
        if "error" in reply:
            raise RuntimeError(reply["error"].get("message", "rpc error"))
        return reply.get("result") or {}

    def owner_is_guest(self, refresh: bool = False) -> bool:
        """Cached: ownership changes only when a guest starts or exits.

        Re-probed on any capture failure, which is exactly when it can have
        gone stale, so a boot or a guest exit self-corrects on the next frame
        instead of needing a probe on every single one.
        """
        if self._owner_is_guest is None or refresh:
            state = self._rpc("m1n1.status", {}, 30)
            self._owner_is_guest = bool(state.get("external_owners"))
        return self._owner_is_guest

    def capture(self, path: Path, *, timeout: float) -> dict:
        """Incremental capture only.

        The decimated full-frame path stays on aurora-screenshot.py because it
        takes its geometry from the boot log rather than the descriptor; it is
        also the path that moves megabytes, so a subprocess is not what bounds
        it.
        """
        call = (f"_mod.capture_incremental_cached(iface, p, {str(path)!r}, "
                f"want='auto', scan_rows=26)")
        payload = (
            "import importlib.util as _ilu, json as _json\n"
            f"_spec = _ilu.spec_from_file_location('aurora_fb_capture', {str(CAPTURE_MODULE)!r})\n"
            "_mod = _ilu.module_from_spec(_spec)\n"
            "_spec.loader.exec_module(_mod)\n"
            f"print(_json.dumps({call}))\n"
        )
        try:
            via_guest = self.owner_is_guest()
            result = self._call_eval(payload, via_guest, timeout)
        except Exception:
            # Ownership is the thing most likely to have moved under us.
            via_guest = self.owner_is_guest(refresh=True)
            result = self._call_eval(payload, via_guest, timeout)
        text = (result.get("output") or "").strip()
        brace, end = text.index("{"), text.rindex("}") + 1
        return json.loads(text[brace:end])

    def _call_eval(self, payload: str, via_guest: bool, timeout: float) -> dict:
        if via_guest:
            return self._rpc("hv.eval", {"code": payload, "timeout": timeout},
                             timeout + 30)
        return self._rpc("m1n1.eval", {"code": payload}, timeout + 30)

# Latest captured frame, served at /screen.png.  `step` and `interval` live
# here rather than in argv so the browser can retune the stream without a
# restart -- the right scale depends on what you are looking at (a whole boot
# screen vs a line of text), and that changes minute to minute.
_screen: dict = {
    "png": None, "at": 0.0, "info": "", "error": "",
    "step": 6, "interval": 3.0, "running": False,
    # Source-pixel region being sampled, or None for the whole screen, plus the
    # full frame size.  Both are needed by the browser to turn a click on the
    # displayed image back into a coordinate in the guest's framebuffer.
    "crop": None, "source": None,
    # Bumped ONLY when the published PNG actually changed, which is what the
    # browser keys its reload on.  `at` cannot serve that purpose: it moves on
    # every successful capture, so on a still screen the page would re-fetch a
    # quarter-megabyte per tick to receive the identical image -- far more
    # traffic than the 4 KiB the capture itself costs.
    "frame": 0,
}
# A zoom window big enough to hold a dialog's worth of text and small enough to
# stay sub-second on the wire (1200x600 px = 2.7 MiB ~= 0.5 s at 6 MiB/s).
ZOOM_W, ZOOM_H = 1200, 600
_screen_lock = threading.Lock()

# name -> (colour class, how to find the file)
SOURCES: dict[str, str] = {
    "mu-uart": "Mu / firmware console (serial-console.log)",
    "m1n1-hv": "m1n1 hypervisor, current boot (boot-*.log)",
    "events": "AuroraDbg event journal (events.jsonl)",
    "shell": "WinPE serial shell transcript",
}

_subscribers: list[queue.Queue] = []
_subs_lock = threading.Lock()
_history: list[dict] = []
_HISTORY_MAX = 4000


def publish(source: str, text: str) -> None:
    for line in text.splitlines():
        line = line.rstrip("\r")
        if not line:
            continue
        rec = {"t": time.time(), "src": source, "line": line}
        _history.append(rec)
        del _history[:-_HISTORY_MAX]
        with _subs_lock:
            for q in list(_subscribers):
                try:
                    q.put_nowait(rec)
                except queue.Full:
                    pass


def newest_boot_log() -> Path | None:
    try:
        logs = sorted(LOG_DIR.glob("boot-*.log"), key=lambda p: p.stat().st_mtime)
    except OSError:
        return None
    return logs[-1] if logs else None


def follow(source: str, resolve, from_end: bool = True) -> None:
    """Tail whatever `resolve()` currently points at, surviving rotation."""
    handle = None
    ident = None
    while True:
        try:
            path = resolve()
            if path is None or not path.exists():
                if handle:
                    handle.close()
                    handle = None
                    ident = None
                time.sleep(1.0)
                continue
            st = path.stat()
            key = (path, st.st_ino)
            if key != ident:
                if handle:
                    handle.close()
                handle = path.open("r", errors="replace")
                # A freshly-rotated file is read whole; the long-lived console
                # is not, or every restart would replay 100 MB of history.
                if from_end and ident is None:
                    handle.seek(0, os.SEEK_END)
                ident = key
                publish(source, f"--- following {path.name} ---")
            elif handle and st.st_size < handle.tell():
                handle.seek(0)  # truncated in place
            chunk = handle.read() if handle else ""
            if chunk:
                publish(source, chunk)
            else:
                time.sleep(0.25)
        except Exception as exc:  # a tailer must never take the server down
            publish(source, f"--- tail error: {exc!r} ---")
            time.sleep(2.0)


def follow_events() -> None:
    path = LOG_DIR / "events.jsonl"
    handle = None
    while True:
        try:
            if handle is None:
                if not path.exists():
                    time.sleep(1.0)
                    continue
                handle = path.open("r", errors="replace")
                handle.seek(0, os.SEEK_END)
            line = handle.readline()
            if not line:
                time.sleep(0.25)
                continue
            try:
                obj = json.loads(line)
                name = obj.get("event") or obj.get("name") or "?"
                data = {k: v for k, v in obj.items()
                        if k not in ("event", "name", "ts", "time")}
                publish("events", f"{name}  {json.dumps(data)[:400]}")
            except json.JSONDecodeError:
                publish("events", line.rstrip())
        except Exception as exc:
            publish("events", f"--- tail error: {exc!r} ---")
            time.sleep(2.0)


def screen_loop(step: int, interval: float, abg: str,
                incremental: bool = False) -> None:
    """Periodically pull a decimated frame and publish it at /screen.png.

    THIS IS A SAMPLER, NOT A VIDEO ENCODER, and the difference is bandwidth.
    A full 2560x1664 BGRA frame is 17 MiB across the USB proxy; `step` reads
    only every Nth row, so the wire cost falls by N and the column decimation
    is free.  Even so the ceiling here is on the order of one frame every few
    seconds -- enough to watch a boot advance or confirm which screen is up,
    not enough to interact with.

    Each capture briefly pauses the guest (AuroraDbg's transient-hv-call
    contract resumes it afterwards), so the interval is a real courtesy to the
    guest and not just to the link.  Off by default for that reason.

    In incremental mode the interval is NOT a frame-rate control -- it is an
    interference budget. The capture itself costs ~0.1 s and 4 KiB when the
    screen is still; what the interval buys is guest time, because each pass
    holds the guest at EL2 for 0.4-1.0 s regardless of payload.  With no guest
    running there is nothing to be courteous to and it is pure throttle.
    """
    tmp = Path("/tmp/aurora-logview-screen.png")
    session = DaemonSession(abg)
    with _screen_lock:
        _screen["step"], _screen["interval"] = step, interval
    while True:
        # Re-read every pass: the browser may have retuned it since the last
        # frame, and a stale local copy would ignore that until restart.
        with _screen_lock:
            step = int(_screen["step"])
            interval = float(_screen["interval"])
            crop = _screen["crop"]
            _screen["running"] = True
        started = time.time()
        try:
            if incremental:
                # Only the tiles that changed cross the link, so a still screen
                # costs nothing and a live guest is not stalled.
                summary = session.capture(tmp, timeout=max(60.0, interval * 4))
                elapsed = time.time() - started
                with _screen_lock:
                    # Re-reading the PNG is only worth it when one was written;
                    # an unchanged frame leaves the previous bytes valid.
                    if summary.get("png_written", True) or _screen.get("png") is None:
                        _screen["png"] = tmp.read_bytes()
                        _screen["frame"] += 1
                    if summary.get("source"):
                        _screen["source"] = summary["source"]
                    _screen.update(
                        at=time.time(), error="",
                        # Wire bytes, not PNG bytes. The PNG is what it happens
                        # to compress to; only bytes_read crossed the proxy,
                        # and conflating them overstates a static frame ~60x.
                        info=f"delta {summary['tiles_sent']}/"
                             f"{summary['tiles_total']} tiles, "
                             f"{summary['bytes_read'] // 1024} KiB wire in "
                             f"{elapsed:.2f}s")
            else:
                command = [sys.executable, str(SCREENSHOT_TOOL),
                           "--step", str(step), "-o", str(tmp), "--abg", abg]
                if crop:
                    command += ["--crop", ",".join(str(int(v)) for v in crop)]
                completed = subprocess.run(
                    command, capture_output=True, text=True,
                    timeout=max(120.0, interval * 4),
                )
                if completed.returncode != 0 or not tmp.exists():
                    message = (completed.stderr or completed.stdout).strip()
                    with _screen_lock:
                        _screen["error"] = message[-400:] or "capture failed"
                    publish("events", f"screen capture failed: {message[-200:]}")
                    time.sleep(max(0.05, interval))
                    continue
                data = tmp.read_bytes()
                # The tool prints its summary as JSON; `source` is the only way
                # the browser learns the full frame size, which it needs to map
                # a click back to guest coordinates.
                source = None
                try:
                    brace = completed.stdout.index("{")
                    end = completed.stdout.rindex("}") + 1
                    source = json.loads(completed.stdout[brace:end]).get("source")
                except (ValueError, json.JSONDecodeError):
                    pass
                label = f"1/{step}" if not crop else f"1/{step} crop"
                with _screen_lock:
                    _screen.update(png=data, at=time.time(), error="",
                                   frame=_screen["frame"] + 1,
                                   info=f"{label}, {len(data) // 1024} KiB in "
                                        f"{time.time() - started:.1f}s")
                    if source:
                        _screen["source"] = source
        except Exception as exc:
            with _screen_lock:
                _screen["error"] = repr(exc)
        # Measure from the START of the capture so a slow frame does not
        # compound into an ever-growing gap.  The floor is only there to stop a
        # zero-length sleep from busy-looping -- it must stay well below the
        # smallest interval the UI offers, or the control would silently do
        # nothing at the fast end.
        time.sleep(max(0.05, interval - (time.time() - started)))


PAGE = """<!doctype html><html><head><meta charset=utf-8>
<title>Aurora J813 log view</title>
<style>
:root{--bg:#0e1116;--fg:#d7dde5;--dim:#7c8798;--line:#1e242e;}
*{box-sizing:border-box}
/* The PAGE must not scroll -- the log does.
 *
 * With the window as the scroll container, auto-scrolling to the newest line
 * dragged the whole document up and the screen panel (which sits above the
 * log) went off the top of the viewport: present in the DOM, visible in
 * devtools, and completely unreachable while lines were arriving. Only the
 * sticky header survived. Making #log its own overflow container keeps the
 * panel pinned no matter how fast the log moves. */
html,body{height:100%}
body{margin:0;background:var(--bg);color:var(--fg);overflow:hidden;
     display:flex;flex-direction:column;
     font:13px/1.45 ui-monospace,SFMono-Regular,Menlo,monospace}
header{flex:none;background:#141922;border-bottom:1px solid var(--line);
       padding:8px 12px;display:flex;gap:10px;align-items:center;flex-wrap:wrap}
h1{font-size:13px;margin:0 12px 0 0;font-weight:600;letter-spacing:.02em}
label{display:inline-flex;gap:5px;align-items:center;cursor:pointer;
      padding:2px 8px;border:1px solid var(--line);border-radius:999px}
input[type=search]{background:#0b0e13;border:1px solid var(--line);color:var(--fg);
      padding:4px 9px;border-radius:6px;min-width:220px;font:inherit}
button{background:#1d2531;border:1px solid var(--line);color:var(--fg);
      padding:4px 11px;border-radius:6px;cursor:pointer;font:inherit}
/* Split view: log on the left, guest screen on the right, each scrolling
 * independently.  #main is the row; both children are overflow containers so
 * neither can push the other off-screen. */
#main{flex:1;display:flex;min-height:0}
#log{padding:8px 12px;flex:1;min-width:0;overflow-y:auto;overflow-x:hidden}
.row{display:flex;gap:9px;white-space:pre-wrap;word-break:break-word;
     border-left:2px solid transparent;padding-left:7px}
.row:hover{background:#141922}
.ts{color:#4d5666;flex:none}
.src{flex:none;width:74px;text-align:right;font-weight:600}
.mu-uart{color:#7fd1b9}     .mu-uart-b{border-left-color:#7fd1b9}
.m1n1-hv{color:#9db4ff}     .m1n1-hv-b{border-left-color:#9db4ff}
.events{color:#c9a4ff}      .events-b{border-left-color:#c9a4ff}
.shell{color:#ffd479}       .shell-b{border-left-color:#ffd479}
.hit{background:#3a2f00}
#status{color:var(--dim);margin-left:auto}
/* Draggable divider. Wide enough to grab, invisible until hovered so it does
 * not read as a UI element competing with the panes. */
#gutter{display:none;flex:none;width:6px;cursor:col-resize;background:var(--line)}
#gutter.on{display:block}
#gutter:hover,#gutter.dragging{background:#3d5a8a}
body.dragging{cursor:col-resize;user-select:none}
#screenwrap{display:none;background:#0b0e13;
     padding:8px 12px;flex-direction:column;align-items:center;gap:6px;
     min-width:0;overflow:auto}
/* flex-none + an explicit width, not flex:1 -- the divider sets the width, and
 * a flex-grown pane would fight it. */
#screenwrap.on{display:flex;width:50%}
/* flex:1 + min-height:0 + object-fit is what makes the frame track the pane as
 * it is dragged, instead of only shrinking once it overflows. */
#screen{flex:1;min-height:0;max-width:100%;width:100%;object-fit:contain;
     object-position:top;border:1px solid var(--line);border-radius:4px;
     image-rendering:pixelated}
#screenmeta{color:var(--dim);font-size:11px;padding-top:4px}
#screenctl{display:flex;gap:12px;justify-content:center;align-items:center;
     padding-bottom:6px;color:var(--dim);font-size:11px}
#screenctl select,#screenctl input{background:#0b0e13;color:var(--fg);
     border:1px solid var(--line);border-radius:4px;font:inherit;padding:1px 4px}
#screenctl input{width:56px}
#screenctl button{padding:1px 8px;font-size:11px}
#screen{cursor:zoom-in}
/* A zoom must render 1:1, never fitted.
 * Fitting a 1200px region into a ~980px pane re-downscales it and undoes the
 * whole point of zooming -- the text goes soft again. object-fit:none plus
 * object-position keeps it exactly as sharp as the source pixels.
 *
 * The region is chosen CLIENT-SIDE. It used to be a server-side --crop, back
 * when a full frame cost 17 MiB and could not be held locally. The delta path
 * publishes the whole 2560x1664 frame anyway, so the browser already has every
 * pixel: zooming is now framing an image we have, not a new capture. That is
 * why it is instant, costs nothing on the wire, and -- the part that was
 * actually broken -- can always be undone, because no server state is
 * involved. */
 * The element keeps its pane size (inherited above); only object-fit changes,
 * so the natural-size image is CLIPPED to the pane and object-position pans it.
 * Letting the element grow to natural size instead -- which is what it used to
 * do, back when the server sent a small pre-cropped PNG -- now overflows the
 * pane with a 2560x1664 image and pushes the controls out of reach. That is
 * the other half of why zooming out felt impossible. */
#screen.zoomed{cursor:zoom-out;object-fit:none}
#zoomlabel{color:var(--dim);font-size:11px;min-width:9em}
</style></head><body>
<header>
  <h1>Aurora J813 &mdash; live log</h1>
  <span id=filters></span>
  <input type=search id=q placeholder="filter (plain substring)">
  <button id=pause>Pause</button>
  <button id=clear>Clear</button>
  <button id=screentoggle>Screen</button>
  <span id=status>connecting&hellip;</span>
</header>
<div id=main>
  <div id=log></div>
  <div id=gutter title="drag to resize"></div>
  <div id=screenwrap>
    <div id=screenctl>
      <label title="Seconds between captures. With a guest running this is an
interference budget, not a frame rate: each pass holds the guest at EL2 for
0.4-1.0s whatever the payload. With no guest it is pure throttle.">
        every <input type=number id=interval min=0.1 max=60 step=0.1 value=1>s
      </label>
      <button id=unzoom title="Back to the whole screen (or press Esc)"
              disabled>whole screen</button>
      <span id=zoomlabel></span>
    </div>
    <img id=screen alt="guest framebuffer" title="click to magnify this spot; click again to zoom out">
    <div id=screenmeta>waiting for the first frame&hellip;</div>
  </div>
</div>
<script>
const SRC = __SOURCES__;
const log = document.getElementById('log'), q = document.getElementById('q');
const filters = document.getElementById('filters'), status = document.getElementById('status');
let paused = false, on = {};
for (const [k, desc] of Object.entries(SRC)) {
  on[k] = true;
  const l = document.createElement('label');
  l.title = desc;
  l.innerHTML = `<input type=checkbox checked data-k="${k}"><span class="${k}">${k}</span>`;
  l.querySelector('input').onchange = e => { on[k] = e.target.checked; apply(); };
  filters.appendChild(l);
}
function visible(row){
  if (!on[row.dataset.src]) return false;
  const t = q.value.trim().toLowerCase();
  if (!t) return true;
  return row.dataset.text.toLowerCase().includes(t);
}
function apply(){ for (const r of log.children) r.style.display = visible(r) ? '' : 'none'; }
q.oninput = apply;
document.getElementById('pause').onclick = e => {
  paused = !paused; e.target.textContent = paused ? 'Resume' : 'Pause';
};
document.getElementById('clear').onclick = () => log.replaceChildren();
function add(rec){
  const d = new Date(rec.t * 1000);
  const ts = d.toTimeString().slice(0,8) + '.' +
             String(d.getMilliseconds()).padStart(3,'0');
  const row = document.createElement('div');
  row.className = 'row ' + rec.src + '-b';
  row.dataset.src = rec.src; row.dataset.text = rec.line;
  row.innerHTML = `<span class=ts>${ts}</span>` +
                  `<span class="src ${rec.src}">${rec.src}</span>` +
                  `<span class=msg></span>`;
  row.lastChild.textContent = rec.line;
  log.appendChild(row);
  while (log.children.length > 6000) log.removeChild(log.firstChild);
  row.style.display = visible(row) ? '' : 'none';
  // Scroll the LOG, never the window -- see the #log/body comment in the CSS.
  if (!paused) log.scrollTop = log.scrollHeight;
}
// Guest screen. Polls /screen.png, which the server refreshes on its own
// cadence; the cache-buster is the capture timestamp, so the browser refetches
// only when there is genuinely a new frame.
const screenwrap = document.getElementById('screenwrap');
const screenimg = document.getElementById('screen');
const screenmeta = document.getElementById('screenmeta');
let screenOn = __SCREEN_ON__, lastFrame = 0;
const gutter = document.getElementById('gutter');
function applyScreen(){
  screenwrap.className = screenOn ? 'on' : '';
  gutter.className = screenOn ? 'on' : '';
  if (screenOn) screenwrap.style.width = splitWidth + 'px';
  document.getElementById('screentoggle').textContent =
    screenOn ? 'Hide screen' : 'Screen';
}

// Draggable split. The stored value is the SCREEN pane's width in px, because
// that is what the frame scales against; the log simply takes what is left.
const MIN_PANE = 220;
let splitWidth = (() => {
  const saved = parseInt(localStorage.getItem('aurora.splitWidth') || '', 10);
  const half = Math.round(window.innerWidth / 2);
  if (!Number.isFinite(saved)) return half;
  return Math.max(MIN_PANE, Math.min(window.innerWidth - MIN_PANE, saved));
})();
function setSplit(px){
  splitWidth = Math.max(MIN_PANE,
                        Math.min(window.innerWidth - MIN_PANE, Math.round(px)));
  screenwrap.style.width = splitWidth + 'px';
  localStorage.setItem('aurora.splitWidth', String(splitWidth));
}
gutter.addEventListener('mousedown', (ev) => {
  ev.preventDefault();  // or the drag turns into a text selection
  document.body.classList.add('dragging');
  gutter.classList.add('dragging');
  const move = (e) => setSplit(window.innerWidth - e.clientX);
  const up = () => {
    document.body.classList.remove('dragging');
    gutter.classList.remove('dragging');
    window.removeEventListener('mousemove', move);
    window.removeEventListener('mouseup', up);
  };
  window.addEventListener('mousemove', move);
  window.addEventListener('mouseup', up);
});
// Double-click the divider for an even split.
gutter.addEventListener('dblclick', () => setSplit(window.innerWidth / 2));
// Keep both panes usable when the window itself changes size.
window.addEventListener('resize', () => setSplit(splitWidth));
document.getElementById('screentoggle').onclick = () => {
  screenOn = !screenOn; applyScreen();
};
applyScreen();
// A retune is sent with the NEXT poll rather than immediately, so the two can
// never race into two different views of step/interval.
let pendingTune = null, tuneInitialised = false;
const intervalInput = document.getElementById('interval');
intervalInput.onchange = () => { pendingTune = {interval: intervalInput.value}; };

// CLICK TO READ.
//
// The pane fits a 2560x1664 frame into ~980px, which is far too coarse for
// text. A click magnifies that spot to 1:1 so it reads exactly as sharp as the
// guest drew it.
//
// The `scale` control that used to live here is gone: it decimated the capture
// (1/6 read every 6th row) back when a full frame was 17 MiB. The delta path
// transfers only changed tiles at full resolution, so decimation no longer
// saves anything worth the lost detail, and the dropdown did nothing at all in
// that mode.
//
// Zoom is client-side and stateless on the server: `zoomAt` is either null
// (fit the whole frame) or a source-pixel point to centre at 1:1.
let screenState = {source: null};
let zoomAt = null;
const unzoomBtn = document.getElementById('unzoom');
const zoomLabel = document.getElementById('zoomlabel');

function applyZoom(){
  const src = screenState.source;
  unzoomBtn.disabled = !zoomAt;
  if (!zoomAt || !src) {
    screenimg.className = '';
    screenimg.style.objectPosition = '';
    zoomLabel.textContent = '';
    return;
  }
  const box = screenimg.parentElement.getBoundingClientRect();
  // object-position places the natural-size image inside the element box: we
  // want the clicked point centred, so offset by half the visible pane.
  const vw = Math.min(box.width, src[0]), vh = Math.min(box.height, src[1]);
  const x = Math.max(0, Math.min(src[0] - vw, Math.round(zoomAt[0] - vw / 2)));
  const y = Math.max(0, Math.min(src[1] - vh, Math.round(zoomAt[1] - vh / 2)));
  screenimg.className = 'zoomed';
  screenimg.style.objectPosition = `-${x}px -${y}px`;
  zoomLabel.textContent = `1:1 @ ${x},${y}`;
}

function zoomOut(){ zoomAt = null; applyZoom(); }

screenimg.onclick = (ev) => {
  const src = screenState.source;
  if (!src) return;
  // Second click anywhere on a zoomed view goes back out. This is the escape
  // hatch that was missing: the old click handler always zoomed IN, so a
  // mis-click could only ever take you further in.
  if (zoomAt) { zoomOut(); return; }
  const box = screenimg.getBoundingClientRect();
  if (!box.width || !box.height) return;
  zoomAt = [((ev.clientX - box.left) / box.width) * src[0],
            ((ev.clientY - box.top) / box.height) * src[1]];
  applyZoom();
};
unzoomBtn.onclick = zoomOut;
// Belt and braces: Esc always returns to the whole screen, even if the pane is
// scrolled somewhere the button is not visible.
document.addEventListener('keydown', (ev) => {
  if (ev.key === 'Escape') zoomOut();
});
window.addEventListener('resize', applyZoom);
async function pollScreen(){
  if (screenOn) {
    try {
      let url = '/screen.json';
      if (pendingTune) {
        url += '?' + new URLSearchParams(pendingTune).toString();
        pendingTune = null;
      }
      const r = await fetch(url, {cache: 'no-store'});
      const s = await r.json();
      if (!tuneInitialised) {
        intervalInput.value = s.interval;
        tuneInitialised = true;
      }
      const hadSource = screenState.source;
      screenState = {source: s.source};
      // Geometry can only appear (first frame) or change (guest starts with a
      // different mode). Re-frame rather than leaving a zoom pointing at
      // coordinates that no longer exist.
      if (!hadSource || (s.source && hadSource &&
          (hadSource[0] !== s.source[0] || hadSource[1] !== s.source[1]))) {
        applyZoom();
      }
      // Key on the content counter, not the capture time: a still screen
      // captures continuously but publishes the same image, and re-fetching it
      // would cost far more than the capture does.
      if (s.frame && s.frame !== lastFrame) {
        lastFrame = s.frame;
        screenimg.src = '/screen.png?t=' + s.frame;
      }
      screenmeta.textContent = s.error
        ? 'capture error: ' + s.error
        : (s.at ? new Date(s.at * 1000).toTimeString().slice(0,8) + '  ' + s.info
                : 'waiting for the first frame…');
    } catch (e) { /* server restarting; try again next tick */ }
  }
  setTimeout(pollScreen, 1000);
}
pollScreen();

const es = new EventSource('/stream');
es.onopen = () => status.textContent = 'live';
es.onerror = () => status.textContent = 'disconnected — retrying';
es.onmessage = e => { if (!paused) add(JSON.parse(e.data)); };
</script></body></html>"""


class Handler(BaseHTTPRequestHandler):
    def log_message(self, format, *args):  # keep the console clean
        pass

    screen_enabled = False

    def _send_bytes(self, body: bytes, content_type: str) -> None:
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/":
            body = (PAGE.replace("__SOURCES__", json.dumps(SOURCES))
                        .replace("__SCREEN_ON__",
                                 "true" if self.screen_enabled else "false")
                    ).encode()
            self._send_bytes(body, "text/html; charset=utf-8")
            return
        if self.path.startswith("/screen.json"):
            query = parse_qs(urlparse(self.path).query)
            with _screen_lock:
                # Clamp rather than reject: these arrive from a <select> and a
                # number box, and a silently ignored retune is worse than a
                # coerced one.
                if "step" in query:
                    try:
                        _screen["step"] = max(1, min(32, int(query["step"][0])))
                    except ValueError:
                        pass
                if "interval" in query:
                    try:
                        _screen["interval"] = max(
                            0.5, min(60.0, float(query["interval"][0])))
                    except ValueError:
                        pass
                if "crop" in query:
                    # "x,y,w,h" zooms; an empty value returns to the overview.
                    raw = query["crop"][0]
                    if not raw:
                        _screen["crop"] = None
                    else:
                        try:
                            box = [int(v) for v in raw.split(",")]
                            _screen["crop"] = box if len(box) == 4 else None
                        except ValueError:
                            pass
                meta = {"at": _screen["at"], "info": _screen["info"],
                        "error": _screen["error"], "step": _screen["step"],
                        "interval": _screen["interval"],
                        "running": _screen["running"],
                        "crop": _screen["crop"], "source": _screen["source"],
                        "frame": _screen["frame"],
                        "zoom": [ZOOM_W, ZOOM_H],
                        "enabled": self.screen_enabled}
            self._send_bytes(json.dumps(meta).encode(), "application/json")
            return
        if self.path.startswith("/screen.png"):
            with _screen_lock:
                png = _screen["png"]
            if not png:
                self.send_error(404, "no frame captured yet")
                return
            self._send_bytes(png, "image/png")
            return
        if self.path != "/stream":
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        q: queue.Queue = queue.Queue(maxsize=8000)
        with _subs_lock:
            _subscribers.append(q)
        try:
            for rec in _history[-800:]:
                self.wfile.write(b"data: " + json.dumps(rec).encode() + b"\n\n")
            self.wfile.flush()
            while True:
                try:
                    rec = q.get(timeout=15)
                    payload = b"data: " + json.dumps(rec).encode() + b"\n\n"
                except queue.Empty:
                    payload = b": keepalive\n\n"
                self.wfile.write(payload)
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            with _subs_lock:
                if q in _subscribers:
                    _subscribers.remove(q)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8770)
    ap.add_argument("--no-open", action="store_true")
    ap.add_argument("--shell-log", default="/tmp/aurora-winpe-shell.log",
                    help="transcript written by the WinPE serial shell client")
    ap.add_argument("--screen-incremental", action="store_true",
                    help="use m1n1's change detector instead of re-reading the "
                         "whole frame: a still screen costs no bandwidth and a "
                         "running guest is not stalled (needs src/fb_capture.c)")
    ap.add_argument("--screen", action="store_true",
                    help="also sample the guest framebuffer into the page "
                         "(each frame briefly pauses the guest, so this is "
                         "opt-in)")
    ap.add_argument("--screen-step", type=int, default=4,
                    help="framebuffer decimation; 4 is ~0.8s per frame at "
                         "6 MiB/s, 8 is ~0.4s (default 4)")
    ap.add_argument("--screen-interval", type=float, default=3.0,
                    help="seconds between captures, measured from the start "
                         "of each (default 3)")
    ap.add_argument("--abg", default=os.environ.get("ABG", "abg"),
                    help="path to the abg CLI, used only for --screen")
    args = ap.parse_args()

    threads = [
        threading.Thread(target=follow, args=("mu-uart",
                         lambda: LOG_DIR / "serial-console.log"), daemon=True),
        threading.Thread(target=follow, args=("m1n1-hv", newest_boot_log),
                         daemon=True),
        threading.Thread(target=follow_events, daemon=True),
        threading.Thread(target=follow, args=("shell",
                         lambda: Path(args.shell_log)), daemon=True),
    ]
    if args.screen:
        threads.append(threading.Thread(
            target=screen_loop,
            args=(args.screen_step, args.screen_interval, args.abg,
                  args.screen_incremental),
            daemon=True))
    Handler.screen_enabled = args.screen
    for t in threads:
        t.start()

    url = f"http://127.0.0.1:{args.port}/"
    server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    print(f"aurora-logview on {url}  (ctrl-c to stop)")
    for name, desc in SOURCES.items():
        print(f"  {name:9s} {desc}")
    if not args.no_open:
        threading.Timer(0.6, webbrowser.open, args=(url,)).start()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
