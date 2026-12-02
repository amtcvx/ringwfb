#!/usr/bin/env python3

#chmod +x ultrascan_json_ui_web.py
#./ultrascan_json_ui_web.py ./ultrascan_json
#./ultrascan_json_ui_web.py --web ./ultrascan_json

import sys
import json
import subprocess
import signal
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# Codes couleurs ANSI pour le mode terminal
RESET = "\033[0m"
BOLD = "\033[1m"
DIM = "\033[2m"
GREEN = "\033[92m"
YELLOW = "\033[93m"
RED = "\033[91m"
CYAN = "\033[96m"
CLEAR_SCREEN = "\033[2J\033[H"
HIDE_CURSOR = "\033[?25l"
SHOW_CURSOR = "\033[?25h"

# État partagé pour le serveur Web SSE
latest_json_line = "{}"
data_cond = threading.Condition()
running = True

HTML_PAGE = """<!DOCTYPE html>
<html lang="fr">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>OpenIPC UltraScan 20 MHz</title>
<style>
  :root { --bg: #0f172a; --card: #1e293b; --text: #f8fafc; --muted: #94a3b8;
          --green: #22c55e; --yellow: #eab308; --red: #ef4444; --cyan: #38bdf8; }
  body { font-family: system-ui, -apple-system, sans-serif; background: var(--bg);
         color: var(--text); margin: 0; padding: 16px; }
  .header { display: flex; flex-wrap: wrap; justify-content: space-between;
            align-items: center; background: var(--card); padding: 14px 18px;
            border-radius: 10px; margin-bottom: 14px; gap: 10px; }
  .title { font-size: 1.2rem; font-weight: 700; color: var(--cyan); }
  .stats { font-size: 0.95rem; color: var(--muted); }
  .stats b { color: var(--text); }
  .best-badge { background: rgba(34,197,94,0.18); color: var(--green);
                border: 1px solid var(--green); padding: 4px 10px;
                border-radius: 6px; font-weight: 700; }
  .top5 { display: flex; flex-wrap: wrap; gap: 8px; margin-bottom: 16px; }
  .pill { background: var(--card); padding: 6px 12px; border-radius: 8px;
          font-size: 0.9rem; border-left: 4px solid var(--green); }
  .grid { display: grid; grid-template-columns: 1fr 1.3fr; gap: 16px; }
  @media (max-width: 850px) { .grid { grid-template-columns: 1fr; } }
  .panel { background: var(--card); padding: 14px; border-radius: 10px; }
  .panel h2 { margin: 0 0 12px 0; font-size: 1rem; color: var(--cyan); }
  .row { display: grid; grid-template-columns: 95px 1fr 110px;
         align-items: center; gap: 10px; margin-bottom: 6px; font-size: 0.85rem; }
  .ch-label { font-family: monospace; font-weight: 600; }
  .star { color: var(--green); }
  .bar-bg { background: #0f172a; height: 14px; border-radius: 4px;
            overflow: hidden; position: relative; }
  .bar-fill { height: 100%; transition: width 0.12s ease-out, background 0.12s; }
  .metrics { font-family: monospace; text-align: right; color: var(--muted); }
  .legend { margin-top: 14px; font-size: 0.8rem; color: var(--muted); text-align: center; }
</style>
</head>
<body>
  <div class="header">
    <div class="title">OPENIPC ULTRASCAN 20 MHz</div>
    <div class="stats" id="stats">Connexion au flux radio...</div>
    <div class="best-badge" id="best">CH--</div>
  </div>
  <div class="top5" id="top5"></div>
  <div class="grid">
    <div class="panel">
      <h2>Bande 2.4 GHz (Canaux 1 – 13)</h2>
      <div id="band2g"></div>
    </div>
    <div class="panel">
      <h2>Bande 5 GHz (Canaux 36 – 165)</h2>
      <div id="band5g"></div>
    </div>
  </div>
  <div class="legend">
    Vert : Libre (c &lt; 30) &nbsp;|&nbsp; Jaune : Modéré (30–100) &nbsp;|&nbsp;
    Rouge : Saturé (&gt; 100) &nbsp;|&nbsp; c = Coût global, s = Score instantané
  </div>

<script>
function colorFor(v) {
  if (v < 30) return '#22c55e';
  if (v < 100) return '#eab308';
  return '#ef4444';
}

function renderBand(containerId, list, bestCh, peak) {
  const el = document.getElementById(containerId);
  el.innerHTML = list.map(c => {
    const val = Math.max(c.score, c.ema);
    const pct = Math.min(100, (val / peak) * 100).toFixed(1);
    const col = colorFor(c.cost);
    const isBest = c.ch === bestCh;
    const freqTxt = c.ch > 14 ? ` <span style="color:#64748b">${c.freq}</span>` : '';
    return `<div class="row">
      <div class="ch-label">${isBest ? '<span class="star">★</span>' : '&nbsp;'}CH${c.ch}${freqTxt}</div>
      <div class="bar-bg"><div class="bar-fill" style="width:${pct}%;background:${col}"></div></div>
      <div class="metrics" style="color:${col}">c=${Math.round(c.cost)} <span style="color:#94a3b8">s=${c.score}</span></div>
    </div>`;
  }).join('');
}

const evtSource = new EventSource('/stream');
evtSource.onmessage = (e) => {
  const d = JSON.parse(e.data);
  if (!d.channels) return;
  document.getElementById('stats').innerHTML =
    `Cycle <b>#${d.cycle}</b> (${d.mode}) &bull; Balayage <b>${d.elapsed_ms} ms</b>`;
  document.getElementById('best').textContent = `MEILLEUR : CH${d.best_ch}`;

  document.getElementById('top5').innerHTML = (d.top5 || []).map(t =>
    `<div class="pill" style="border-color:${colorFor(t.cost)}">
      <b>CH${t.ch}</b> (${t.freq} MHz) &mdash; c=${Math.round(t.cost)}, s=${t.score}
    </div>`
  ).join('');

  const peak = Math.max(120, ...d.channels.map(c => Math.max(c.score, c.ema)));
  renderBand('band2g', d.channels.filter(c => c.ch <= 14), d.best_ch, peak);
  renderBand('band5g', d.channels.filter(c => c.ch > 14), d.best_ch, peak);
};
</script>
</body>
</html>
"""
class WebHandler(BaseHTTPRequestHandler):
    def log_message(self, format, *args):
        pass  # Coupe les logs HTTP dans le terminal

    def do_GET(self):
        if self.path == "/":
            body = HTML_PAGE.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == "/stream":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            last_sent = ""
            try:
                while running:
                    with data_cond:
                        data_cond.wait(timeout=1.0)
                        msg = latest_json_line
                    if msg and msg != last_sent:
                        self.wfile.write(f"data: {msg}\n\n".encode("utf-8"))
                        self.wfile.flush()
                        last_sent = msg
            except (BrokenPipeError, ConnectionResetError):
                pass
        else:
            self.send_error(404)

def color_for_cost(cost: float) -> str:
    if cost < 30:
        return GREEN
    elif cost < 100:
        return YELLOW
    return RED

def render_bar(score: float, ema: float, max_val: float = 250.0, width: int = 20) -> str:
    val = max(score, ema)
    filled = int(min(width, round((val / max_val) * width)))
    empty = width - filled
    col = GREEN if val < 30 else (YELLOW if val < 100 else RED)
    return f"{col}{'█' * filled}{DIM}{'░' * empty}{RESET}"

def render_terminal(data: dict):
    cycle = data.get("cycle", 0)
    mode = data.get("mode", "?")
    elapsed = data.get("elapsed_ms", 0)
    best_ch = data.get("best_ch", 0)
    top5 = data.get("top5", [])
    channels = data.get("channels", [])
    peak = max([max(c["score"], c["ema"]) for c in channels] + [120.0])

    out = ["\033[H"]
    out.append(
        f"{BOLD}{CYAN}=== OPENIPC ULTRASCAN 20 MHz ==={RESET}  "
        f"Cycle: {BOLD}#{cycle}{RESET} ({mode}) | "
        f"Temps: {BOLD}{elapsed} ms{RESET} | "
        f"Meilleur: {BOLD}{GREEN}CH{best_ch}{RESET}\033[K\n"
    )
    top_str = "  ".join(
        f"{color_for_cost(t['cost'])}{BOLD}CH{t['ch']}{RESET}(c={t['cost']:.0f},s={t['score']})"
        for t in top5
    )
    out.append(f"Top 5 : {top_str}\033[K\n")
    out.append(f"{DIM}{'─' * 94}{RESET}\033[K\n")

    ch_2g = [c for c in channels if c["ch"] <= 14]
    ch_5g = [c for c in channels if c["ch"] > 14]
    LEFT_WIDTH = 40
    rows = max(len(ch_2g), len(ch_5g))
    out.append(f"{BOLD}{'2.4 GHz (CH 1-13)':<{LEFT_WIDTH}} │ {'5 GHz (CH 36-165)'}{RESET}\033[K\n")

    for i in range(rows):
        if i < len(ch_2g):
            c2 = ch_2g[i]
            star2 = f"{GREEN}★{RESET}" if c2["ch"] == best_ch else " "
            bar2 = render_bar(c2["score"], c2["ema"], max_val=peak, width=18)
            col2 = color_for_cost(c2["cost"])
            left = f"{star2}CH{c2['ch']:<3} {bar2} {col2}c={c2['cost']:>4.0f}{RESET} s={c2['score']:<5}"
        else:
            left = " " * LEFT_WIDTH

        if i < len(ch_5g):
            c5 = ch_5g[i]
            star5 = f"{GREEN}★{RESET}" if c5["ch"] == best_ch else " "
            bar5 = render_bar(c5["score"], c5["ema"], max_val=peak, width=22)
            col5 = color_for_cost(c5["cost"])
            right = f"{star5}CH{c5['ch']:<3} ({c5['freq']}) {bar5} {col5}c={c5['cost']:>4.0f}{RESET} s={c5['score']:<5}"
        else:
            right = ""
        out.append(f"{left} │ {right}\033[K\n")

    out.append(
        f"{DIM}{'─' * 94}\n"
        f"Légende : {GREEN}█ Libre (c<30){RESET}  {YELLOW}█ Modéré (30-100){RESET}  "
        f"{RED}█ Saturé (>100){RESET}  |  Ctrl+C pour quitter{RESET}\033[K"
    )
    sys.stdout.write("".join(out))
    sys.stdout.flush()

def main():
    global latest_json_line, running

    args = sys.argv[1:]
    web_mode = "--web" in args
    args = [a for a in args if a != "--web"]

    port = 8080
    for a in list(args):
        if a.startswith("--port="):
            port = int(a.split("=", 1)[1])
            args.remove(a)

    cmd = args if args else ["./ultrascan"]
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        bufsize=1
    )

    server = None
    if web_mode:
        server = ThreadingHTTPServer(("0.0.0.0", port), WebHandler)
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        print(f"Interface Web UltraScan disponible sur : http://0.0.0:{port} (Ctrl+C pour quitter)")
    else:
        sys.stdout.write(CLEAR_SCREEN + HIDE_CURSOR)
        sys.stdout.flush()

    def cleanup(sig=None, frame=None):
        global running
        running = False
        with data_cond:
            data_cond.notify_all()
        if not web_mode:
            sys.stdout.write(SHOW_CURSOR + "\n")
            sys.stdout.flush()
        if server:
            server.shutdown()
        if proc.poll() is None:
            proc.send_signal(signal.SIGINT)
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                proc.kill()
        sys.exit(0)

    signal.signal(signal.SIGINT, cleanup)
    signal.signal(signal.SIGTERM, cleanup)

    try:
        for line in proc.stdout:
            line = line.strip()
            if not line:
                continue
            if web_mode:
                with data_cond:
                    latest_json_line = line
                    data_cond.notify_all()
            else:
                try:
                    render_terminal(json.loads(line))
                except json.JSONDecodeError:
                    pass
    finally:
        cleanup()

if __name__ == "__main__":
    main()

