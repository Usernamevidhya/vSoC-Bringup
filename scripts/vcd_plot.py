#!/usr/bin/env python3
"""
Render selected signals of a VCD file to a PNG timing diagram.

This exists because GTKWave needs a display; the images in docs/ are drawn
from the real VCD files produced by the simulations, with the source file
and cycle window printed in the figure title.

    scripts/vcd_plot.py waveforms/s1a_bug.vcd docs/img/s1a_bug.png \
        --signals clk_en_r pll_lock rst_done eng_ok gated_access csr_req_addr \
        --from 0 --to 400 --mark 11:CLK_EN --mark 268:SOFT_RST

Signals are matched by name inside the DUT scope (vsoc_dma_accel); a
name may also be given as scope.name. Time is converted to clock cycles
(the testbenches dump at 10 time units per cycle).
"""
import argparse
import gzip
import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

TIME_PER_CYCLE = 10


def parse_vcd(path, wanted):
    ids, widths, scope = {}, {}, []
    changes = {}
    t = 0
    opener = gzip.open if path.endswith(".gz") else open
    with opener(path, "rt") as f:
        in_defs = True
        for line in f:
            tok = line.split()
            if not tok:
                continue
            if in_defs:
                if tok[0] == "$scope":
                    scope.append(tok[2])
                elif tok[0] == "$upscope":
                    scope.pop()
                elif tok[0] == "$var":
                    width, code, name = int(tok[2]), tok[3], tok[4]
                    full = ".".join(scope + [name])
                    for w in wanted:
                        if ("vsoc_dma_accel" in scope and name == w) or full.endswith("." + w):
                            if w not in ids.values() or "vsoc_dma_accel" in scope:
                                ids[code] = w
                                widths[w] = width
                elif tok[0] == "$enddefinitions":
                    in_defs = False
                continue
            c = tok[0][0]
            if c == "#":
                t = int(tok[0][1:])
            elif c in "01xzXZ" and len(tok) == 1:
                code = tok[0][1:]
                if code in ids:
                    changes.setdefault(ids[code], []).append((t, tok[0][0]))
            elif c == "b":
                code = tok[1]
                if code in ids:
                    changes.setdefault(ids[code], []).append((t, tok[0][1:]))
    return changes, widths


def to_int(v):
    try:
        return int(v, 2)
    except ValueError:
        return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("vcd")
    ap.add_argument("png")
    ap.add_argument("--signals", nargs="+", required=True)
    ap.add_argument("--from", dest="t0", type=int, default=0, help="first cycle")
    ap.add_argument("--to", dest="t1", type=int, default=None, help="last cycle")
    ap.add_argument("--mark", action="append", default=[], help="CYCLE:label vertical marker")
    ap.add_argument("--title", default="")
    args = ap.parse_args()

    changes, widths = parse_vcd(args.vcd, args.signals)
    missing = [s for s in args.signals if s not in widths]
    if missing:
        sys.exit(f"signals not found in {args.vcd}: {missing}")
    t_end = max(t for ch in changes.values() for t, _ in ch) // TIME_PER_CYCLE
    t1 = args.t1 if args.t1 is not None else t_end
    t0 = args.t0

    n = len(args.signals)
    fig, ax = plt.subplots(figsize=(13, 0.62 * n + 2.0))
    ax.set_xlim(t0, t1)
    ax.set_ylim(-0.6, n - 0.2)
    ax.set_yticks([n - 1 - i for i in range(n)])
    ax.set_yticklabels(args.signals, fontsize=9, family="monospace")
    ax.set_xlabel("RTL clock cycle")
    for side in ("top", "right", "left"):
        ax.spines[side].set_visible(False)
    ax.tick_params(axis="y", length=0)
    ax.grid(axis="x", color="#e4e4e4", linewidth=0.6)

    for i, sig in enumerate(args.signals):
        y = n - 1 - i
        ch = sorted(changes.get(sig, []))
        # value at t0 and every change inside the window
        pts, cur = [], None
        for t, v in ch:
            c = t / TIME_PER_CYCLE
            if c <= t0:
                cur = v
                continue
            if c > t1:
                break
            pts.append((c, v))
        seq = [(t0, cur)] + pts + [(t1, None)]
        if widths[sig] == 1:
            xs, ys = [], []
            for (a, v), (b, _) in zip(seq[:-1], seq[1:]):
                level = 1 if v == "1" else 0
                xs += [a, b]
                ys += [y - 0.3 + 0.6 * level] * 2
            ax.plot(xs, ys, color="#1f5fa8", linewidth=1.4, drawstyle="default")
        else:
            for (a, v), (b, _) in zip(seq[:-1], seq[1:]):
                if v is None:
                    continue
                val = to_int(v)
                ax.fill_between([a, b], y - 0.28, y + 0.28, color="#eef3fa", edgecolor="#1f5fa8",
                                linewidth=0.9)
                digits = max(1, (widths[sig] + 3) // 4)
                px = (b - a) / max(1, (t1 - t0)) * 1150          # plot area is ~1150 px wide
                if val is not None and px > 7.2 * digits + 6:     # only label where the text fits
                    ax.text((a + b) / 2, y, f"{val:0{digits}x}", ha="center", va="center",
                            fontsize=7.5, family="monospace", color="#173b66")

    for k, m in enumerate(args.mark):
        c, _, label = m.partition(":")
        c = float(c)
        ax.axvline(c, color="#c0392b", linewidth=1, linestyle="--")
        # stagger labels so markers close together stay readable
        ax.text(c, n - 0.25 + 0.42 * (k % 3), " " + label, color="#c0392b", fontsize=8.5,
                va="bottom", rotation=0, clip_on=False)

    title = args.title or os.path.basename(args.vcd)
    ax.set_title(f"{title}\nrendered from {os.path.relpath(args.vcd)}, cycles {t0}-{t1}",
                 fontsize=10, loc="left", pad=46 if args.mark else 6)
    fig.tight_layout()
    os.makedirs(os.path.dirname(os.path.abspath(args.png)), exist_ok=True)
    fig.savefig(args.png, dpi=110)
    print(f"wrote {args.png}")


if __name__ == "__main__":
    main()
