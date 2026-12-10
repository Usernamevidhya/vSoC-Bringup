"""Fault-lab reports may only quote log lines that exist in the frozen evidence."""
import os
import subprocess

from lib.vsoc_env import ROOT


def test_report_quotes_exist_in_evidence():
    r = subprocess.run(["python3", os.path.join(ROOT, "tests", "faultlab", "check_report_quotes.py")],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stdout
