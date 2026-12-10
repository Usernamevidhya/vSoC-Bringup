#!/usr/bin/env python3
"""Every log line quoted in a fault-lab report must exist in the frozen evidence logs."""
import glob
import re
import sys

ROOT = __file__.rsplit("/tests/", 1)[0]
ev = re.sub(r"\s+", " ", "\n".join(open(f, errors="replace").read()
                                    for f in glob.glob(f"{ROOT}/logs/faultlab/evidence/*.log")))
LOGLINE = re.compile(r"^\[\s*\d+\]|^\[\s*\d+\.\d+\]|vsoc_\w+: |DMA-API|^WARNING|^ERROR|^BATCH|^FL |^\s*len=|^\s*0x[0-9a-f]{2} \w")
bad = checked = 0
for doc in sorted(glob.glob(f"{ROOT}/docs/fault-lab/*.md")):
    in_block = False
    for line in open(doc):
        if line.startswith("```"):
            in_block = not in_block
            continue
        if not in_block or not LOGLINE.search(line):
            continue
        core = line.strip()
        if re.search(r"\[\s*\d+\.\.\d+\]", core) or core.startswith("..."):
            continue                                   # elision markers in the docs
        core = re.split(r"\s{3,}(?=[A-Za-z<(./])", core)[0]  # drop trailing annotations
        core = re.sub(r"\s+", " ", core)
        m = re.search(r"(vsoc_\w+: .*)$", core)       # trace lines: process names abbreviated
        key = m.group(1) if m else core
        key = re.sub(r"\s*<-\s*\d+ s later.*$", "", key)
        checked += 1
        if key not in ev:
            bad += 1
            print(f"NOT IN EVIDENCE ({doc.rsplit('/', 1)[1]}): {key}")
print(f"QUOTES checked={checked} missing={bad}")
sys.exit(1 if bad else 0)
