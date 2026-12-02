#!/usr/bin/env python3

#chmod +xultrascan_json_ui.py
#./ultrascan_json_ui.py ./ultrascan_json

import sys
import json
import subprocess
import signal

# Codes couleurs ANSI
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

    if val < 30:
        col = GREEN
    elif val < 100:
        col = YELLOW
    else:
        col = RED

    return f"{col}{'█' * filled}{DIM}{'░' * empty}{RESET}"

def render_frame(data: dict):
    cycle = data.get("cycle", 0)
    mode = data.get("mode", "?")
    elapsed = data.get("elapsed_ms", 0)
    best_ch = data.get("best_ch", 0)
    top5 = data.get("top5", [])
    channels = data.get("channels", [])

    # Échelle dynamique douce pour garder une bonne lisibilité
    peak = max([max(c["score"], c["ema"]) for c in channels] + [120.0])

    out = ["\033[H"]  # Positionnement en haut à gauche sans scintillement
    out.append(
        f"{BOLD}{CYAN}=== OPENIPC ULTRASCAN 20 MHz ==={RESET}  "
        f"Cycle: {BOLD}#{cycle}{RESET} ({mode}) | "
        f"Temps: {BOLD}{elapsed} ms{RESET} | "
        f"Meilleur: {BOLD}{GREEN}CH{best_ch}{RESET}\033[K\n"
    )

    # Bandeau Top 5
    top_str = "  ".join(
        f"{color_for_cost(t['cost'])}{BOLD}CH{t['ch']}{RESET}(c={t['cost']:.0f},s={t['score']})"
        for t in top5
    )
    out.append(f"Top 5 : {top_str}\033[K\n")
    out.append(f"{DIM}{'─' * 94}{RESET}\033[K\n")

    ch_2g = [c for c in channels if c["ch"] <= 14]
    ch_5g = [c for c in channels if c["ch"] > 14]

    # Largeur visuelle strictement fixe de 40 caractères pour la colonne de gauche
    LEFT_WIDTH = 40
    rows = max(len(ch_2g), len(ch_5g))
    out.append(f"{BOLD}{'2.4 GHz (CH 1-13)':<{LEFT_WIDTH}} │ {'5 GHz (CH 36-165)'}{RESET}\033[K\n")

    for i in range(rows):
        # Colonne gauche : 2.4 GHz (toujours exactement 40 caractères visibles)
        if i < len(ch_2g):
            c2 = ch_2g[i]
            star2 = f"{GREEN}★{RESET}" if c2["ch"] == best_ch else " "
            bar2 = render_bar(c2["score"], c2["ema"], max_val=peak, width=18)
            col2 = color_for_cost(c2["cost"])
            # 1 (star) + 5 (CHxx ) + 1 + 18 (bar) + 1 + 6 (c=xxxx) + 1 + 7 (s=xxxxx) = 40
            left = f"{star2}CH{c2['ch']:<3} {bar2} {col2}c={c2['cost']:>4.0f}{RESET} s={c2['score']:<5}"
        else:
            left = " " * LEFT_WIDTH

        # Colonne droite : 5 GHz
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
    cmd = sys.argv[1:] if len(sys.argv) > 1 else ["./ultrascan"]
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        bufsize=1
    )

    def cleanup(sig=None, frame=None):
        sys.stdout.write(SHOW_CURSOR + "\n")
        sys.stdout.flush()
        if proc.poll() is None:
            proc.send_signal(signal.SIGINT)
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                proc.kill()
        sys.exit(0)

    signal.signal(signal.SIGINT, cleanup)
    signal.signal(signal.SIGTERM, cleanup)

    sys.stdout.write(CLEAR_SCREEN + HIDE_CURSOR)
    sys.stdout.flush()

    try:
        for line in proc.stdout:
            line = line.strip()
            if not line:
                continue
            try:
                data = json.loads(line)
                render_frame(data)
            except json.JSONDecodeError:
                pass
    finally:
        cleanup()

if __name__ == "__main__":
    main()

