"""
Milestone 2: RTL verification as pytest results.
  * Verilator -Wall lint (with and without assertions)
  * Icarus self-checking testbench
  * Yosys synthesis: no latches, check -assert clean
  * each Verilator C++ test (sim/main.cpp) as its own pytest case
  * mutation check (marked slow)
"""
import os
import re
import subprocess

import pytest

from lib.vsoc_env import ROOT, SIM

_cache = {}


def make(target, d):
    r = subprocess.run(["make", "-C", os.path.join(ROOT, d)] + ([target] if target else []),
                       capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def test_lint():
    rc, out = make("lint", "rtl")
    assert rc == 0 and "LINT: PASS" in out, out[-3000:]
    assert "%Warning" not in out


def test_icarus_testbench():
    rc, out = make("tb", "rtl")
    assert rc == 0 and re.search(r"TB RESULT: PASS \(\d+ checks\)", out), out[-3000:]


def test_yosys_synthesis():
    rc, out = make("synth", "rtl")
    assert rc == 0 and "SYNTH: PASS" in out, out[-3000:]


def sim_results():
    if "res" not in _cache:
        rc, out = make("", "sim")
        assert rc == 0, out[-3000:]
        os.makedirs(os.path.join(ROOT, "waveforms"), exist_ok=True)
        r = subprocess.run([SIM], cwd=ROOT, capture_output=True, text=True, timeout=600)
        with open(os.path.join(ROOT, "logs", "rtl_tests.log"), "w") as f:
            f.write(r.stdout)
        _cache["res"] = (dict(re.findall(r"^TEST (\S+) (PASS|FAIL)", r.stdout, re.M)), r.stdout)
    return _cache["res"]


def sim_names():
    if not os.path.exists(SIM):
        make("", "sim")
    return subprocess.run([SIM, "--list"], capture_output=True, text=True).stdout.split()


@pytest.mark.parametrize("name", sim_names())
def test_verilator(name):
    res, out = sim_results()
    assert "ASSERTION FAILED" not in out, out[-2000:]
    assert res.get(name) == "PASS", re.findall(rf"RUN  {name}\n(.*?)TEST", out, re.S)


@pytest.mark.slow
def test_mutation_check():
    r = subprocess.run(["python3", os.path.join(ROOT, "tests", "rtl", "mutation_check.py")],
                       capture_output=True, text=True, timeout=1800)
    with open(os.path.join(ROOT, "logs", "mutation_check.log"), "w") as f:
        f.write(r.stdout)
    assert r.returncode == 0 and "SURVIVED" not in r.stdout, r.stdout
