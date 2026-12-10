"""Boot the ARM64 guest through scripts/run_qemu.sh and parse its console."""
import os
import re
import subprocess

from lib.vsoc_env import LOGS, ROOT

RUN_QEMU = os.path.join(ROOT, "scripts", "run_qemu.sh")


class GuestRun:
    def __init__(self, mode, run, log_name=None, append="", timeout=180, bridge_log=None,
                 vcd=None, trace=None):
        self.log = os.path.join(LOGS, log_name or f"boot_{mode}_{run}.log")
        os.makedirs(os.path.dirname(self.log), exist_ok=True)
        # Never read a previous run's console log: if this run fails before
        # writing anything, the log must not exist rather than look like a pass.
        if os.path.exists(self.log):
            os.remove(self.log)
        cmd = [RUN_QEMU, "--mode", mode, "--run", run, "--log", self.log, "--timeout", str(timeout)]
        if append:
            cmd += ["--append", append]
        if bridge_log:
            cmd += ["--bridge-log", bridge_log]
        if vcd:
            cmd += ["--vcd", vcd]
        if trace:
            cmd += ["--trace", trace]
        p = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
                           timeout=timeout + 60)
        self.rc = p.returncode
        self.text = open(self.log, errors="replace").read() if os.path.exists(self.log) else ""

    @property
    def ok(self):
        return self.rc == 0

    def tagged(self, tag):
        """Lines 'TAG key=value ...' -> dict (later keys win)."""
        out = {}
        for line in self.text.splitlines():
            if line.startswith(tag + " "):
                for k, v in re.findall(r"(\w+)=(\S*(?: \S+)*?)(?= \w+=|$)", line[len(tag) + 1:]):
                    out[k] = v
        return out

    def assert_ok(self):
        assert self.ok, f"guest run failed (rc={self.rc}); see {self.log}\n" + self.text[-3000:]
