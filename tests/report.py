#!/usr/bin/env python3
"""
Turn pytest's JUnit XML into a readable report.

    python3 tests/report.py logs/test_results.xml logs/test_report.md logs/test_report.html

A test is listed as PASS only if JUnit recorded neither failure, error nor
skip for it. Durations are pytest's wall-clock measurements on the machine
that ran the suite.
"""
import html
import sys
import xml.etree.ElementTree as ET
from collections import OrderedDict
from datetime import datetime, timezone

SUITE_NAMES = OrderedDict([
    ("rtl", "M2  RTL (lint, Icarus, Yosys, Verilator, header sync, mutation)"),
    ("qemu", "M3  QEMU device + Verilator bridge (qtest)"),
    ("boot", "M4  ARM64 boot chain (incl. GDB exception-level check)"),
    ("linux", "M5-7 Linux driver + user space (in guest)"),
    ("faultlab", "M8  Fault lab (faulty vs. correct driver)"),
])


def load(path):
    root = ET.parse(path).getroot()
    rows = []
    for tc in root.iter("testcase"):
        cls = tc.get("classname", "")
        group = next((k for k in SUITE_NAMES if f".{k}." in f".{cls}." or cls.startswith(k + ".")), "other")
        status = "PASS"
        msg = ""
        for tag, st in (("failure", "FAIL"), ("error", "ERROR"), ("skipped", "SKIP")):
            e = tc.find(tag)
            if e is not None:
                status = st
                msg = (e.get("message") or "").splitlines()[0][:160] if e.get("message") else ""
                break
        rows.append(dict(group=group, name=tc.get("name"), cls=cls, time=float(tc.get("time", 0)),
                         status=status, msg=msg))
    return rows


def main(xml, md, htmlf):
    rows = load(xml)
    now = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    tot = {s: sum(r["status"] == s for r in rows) for s in ("PASS", "FAIL", "ERROR", "SKIP")}
    verdict = "PASS" if tot["FAIL"] == tot["ERROR"] == 0 and rows else "FAIL"

    out = [f"# vSoC-Bringup regression report", "",
           f"Generated {now} from `{xml}`.", "",
           f"**Result: {verdict}** — {tot['PASS']} passed, {tot['FAIL']} failed, "
           f"{tot['ERROR']} errors, {tot['SKIP']} skipped, {len(rows)} total "
           f"({sum(r['time'] for r in rows):.0f} s).", "",
           "| Suite | Passed | Failed | Errors | Skipped | Time (s) |", "|---|---|---|---|---|---|"]
    groups = list(SUITE_NAMES) + ["other"]
    for g in groups:
        gr = [r for r in rows if r["group"] == g]
        if not gr:
            continue
        c = {s: sum(r["status"] == s for r in gr) for s in ("PASS", "FAIL", "ERROR", "SKIP")}
        out.append(f"| {SUITE_NAMES.get(g, g)} | {c['PASS']} | {c['FAIL']} | {c['ERROR']} | {c['SKIP']} | "
                   f"{sum(r['time'] for r in gr):.1f} |")
    for g in groups:
        gr = [r for r in rows if r["group"] == g]
        if not gr:
            continue
        out += ["", f"## {SUITE_NAMES.get(g, g)}", "", "| Test | Result | Time (s) | Note |", "|---|---|---|---|"]
        for r in gr:
            out.append(f"| `{r['name']}` | {r['status']} | {r['time']:.2f} | {r['msg'].replace('|', '/')} |")
    open(md, "w").write("\n".join(out) + "\n")

    color = {"PASS": "#1e7d32", "FAIL": "#b71c1c", "ERROR": "#b71c1c", "SKIP": "#8a6d00"}
    h = [f"<!doctype html><meta charset=utf-8><title>vSoC-Bringup regression</title>",
         "<style>body{font:14px/1.45 system-ui,sans-serif;margin:2em;max-width:1100px;color:#222}"
         "table{border-collapse:collapse;margin:.6em 0 1.6em}td,th{border:1px solid #ddd;padding:3px 8px;text-align:left}"
         "th{background:#f3f5f8}code{font-size:12.5px}</style>",
         f"<h1>vSoC-Bringup regression report</h1><p>Generated {now}.</p>",
         f"<p><b style='color:{color[verdict]}'>Result: {verdict}</b> &mdash; {tot['PASS']} passed, "
         f"{tot['FAIL']} failed, {tot['ERROR']} errors, {tot['SKIP']} skipped.</p>"]
    for g in groups:
        gr = [r for r in rows if r["group"] == g]
        if not gr:
            continue
        h.append(f"<h2>{html.escape(SUITE_NAMES.get(g, g))}</h2><table><tr><th>Test<th>Result<th>Time (s)<th>Note")
        for r in gr:
            h.append(f"<tr><td><code>{html.escape(r['name'])}</code><td style='color:{color[r['status']]}'>"
                     f"{r['status']}<td>{r['time']:.2f}<td>{html.escape(r['msg'])}")
        h.append("</table>")
    open(htmlf, "w").write("\n".join(h))
    print(f"REPORT {verdict}: {tot['PASS']} passed, {tot['FAIL']} failed, {tot['ERROR']} errors, "
          f"{tot['SKIP']} skipped -> {md}")
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:4]))
