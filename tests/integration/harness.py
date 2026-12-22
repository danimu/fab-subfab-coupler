import copy
import json
import os
import re
import signal
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]  # repo root (tests/integration/ -> up 2)
COUPLER_BIN = ROOT / "build/Release/src/coupler"

TIMEOUTS = {
    "simulator": 10,
    "feed": 15,
    "control": 25,
    "shutdown": 10,
    "unit_boot": 6,
}


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]  # return port (on localhost)


def load_shipped(name: str) -> dict:
    return yaml.safe_load((ROOT / "config" / name).read_text())


def deep_merge(base: dict, *overrides: dict) -> dict:
    result = copy.deepcopy(base)
    for overrides_ in overrides:
        for key, value in overrides_.items():
            if isinstance(value, dict) and isinstance(result.get(key), dict):
                result[key] = deep_merge(result[key], value)
            else:
                result[key] = value
    return result


def wait_until(predicate, timeout: float, message: str = "condition not met") -> None:
    deadline = time.monotonic() + timeout
    while not predicate():
        if time.monotonic() > deadline:
            raise AssertionError(f"{message} within {timeout}s")
        time.sleep(0.05)


class ProcessWrapper:
    def __init__(self, name: str, argv: list[str], env: dict | None = None):
        self._name: str = name
        self._lines: list[str] = []
        self._lock: threading.Lock = threading.Lock()
        self._proc = subprocess.Popen(
            argv, cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1
        )
        self._reader = threading.Thread(target=self._read_pipe, name=self._name + "_reader_thread", daemon=True)
        self._reader.start()

    def text(self) -> str:
        with self._lock:
            return "\n".join(self._lines)

    def count_lines(self) -> int:
        with self._lock:
            return len(self._lines)

    def mark(self) -> int:
        with self._lock:
            return len(self._lines)

    def count_pattern(self, pattern: str) -> int:
        regx = re.compile(pattern)
        with self._lock:
            return sum(1 for line in self._lines if regx.search(line))

    def _read_pipe(self):
        for line in self._proc.stdout:  # a stream with a cursor, read blocks until child writes more
            with self._lock:
                self._lines.append(line.rstrip("\n"))

    def wait_for(self, pattern: str, timeout: float, after: int = 0) -> str:
        regx = re.compile(pattern)
        deadline = time.monotonic() + timeout
        while True:
            with self._lock:
                for line in self._lines[after:]:
                    if regx.search(line):
                        return line
                seen = len(self._lines)

            if time.monotonic() > deadline:
                tail = "\n".join(self._lines[-15:])
                raise AssertionError(f"{self._name}: no {pattern!r} within {timeout}s; tail:\n{tail}")

            if self._proc.poll() is not None and len(self._lines) == seen:
                self._reader.join(2)
                raise AssertionError(
                    f"{self._name}: exited ({self._proc.returncode}) without {pattern!r}:\n{self.text()}"
                )
            time.sleep(0.05)

    def alive(self) -> bool:
        return self._proc.poll() is None

    def stop(self, sig: int = signal.SIGINT, timeout: float = 10.0) -> int:
        if self._proc.poll() is None:
            self._proc.send_signal(sig)
        try:
            code = self._proc.wait(timeout)
        except subprocess.TimeoutExpired:
            self._proc.kill()
            self._proc.wait()
            raise AssertionError(f"{self._name}: ignored signal {sig} for {timeout}s:\n{self.text()[-2000:]}")
        self._reader.join(2)
        return code

    def kill(self):
        if self._proc.poll() is None:
            self._proc.kill()
            self._proc.wait()
        self._reader.join(2)


class Scenario:
    def __init__(
        self, directory: Path, fab: dict | None = None, subfab: dict | None = None, coupler: dict | None = None
    ):
        self._dir = directory
        self._eda_port = free_port()
        self._modbus_port = free_port()
        self._control_port = free_port()
        self._interlock_port = free_port()
        self._procs: list[ProcessWrapper] = []
        self._coupler: ProcessWrapper | None = None

        self.fab_cfg = deep_merge(
            load_shipped("fab_sim.yaml"),
            {"network": {"eda_port": self._eda_port}, "interlock": {"port": self._interlock_port}},
            fab or {},
        )
        self.subfab_cfg = deep_merge(
            load_shipped("subfab_sim_demo.yaml"),
            {
                "network": {"modbus_port": self._modbus_port, "control_port": self._control_port},
                "interlock": {"target_port": self._interlock_port},
            },
            subfab or {},
        )
        self.coupler_cfg = deep_merge(
            load_shipped("coupler.yaml"),
            {
                "tool_feed": {"eda": {"target": f"127.0.0.1:{self._eda_port}"}},
                "devices": {"abatement": {"port": self._modbus_port}},
            },
            coupler or {},
        )

    def _store_test_cfg(self, name: str, cfg: dict) -> Path:
        path = self._dir / name
        path.write_text(yaml.safe_dump(cfg, sort_keys=False))
        return path

    def _spawn(self, name: str, argv: list[str], env: dict | None = None) -> ProcessWrapper:
        p = ProcessWrapper(name, argv, env)
        self._procs.append(p)
        return p

    def start_fab(self) -> ProcessWrapper:
        cfg_path = self._store_test_cfg("fab.yaml", self.fab_cfg)
        return self._spawn("fab", [sys.executable, "-u", "simulation/fab.py", str(cfg_path)])

    def start_subfab(self) -> ProcessWrapper:
        cfg_path = self._store_test_cfg("subfab.yaml", self.subfab_cfg)
        return self._spawn("subfab", [sys.executable, "-u", "simulation/subfab.py", str(cfg_path)])

    def start_coupler(self, env: dict | None = None) -> ProcessWrapper:
        cfg_path = self._store_test_cfg("coupler.yaml", self.coupler_cfg)
        proc = self._spawn("coupler", [str(COUPLER_BIN), str(cfg_path)], env={**os.environ, **(env or {})})
        self._coupler = proc
        return proc

    def subfab_ctl(self, **command) -> dict:
        with socket.create_connection(("127.0.0.1", self._control_port), timeout=3) as s:
            s.sendall((json.dumps(command) + "\n").encode())
            return json.loads(s.makefile().readline())

    def stop_all(self, timeout: float = 10.0) -> None:
        failures = []
        for p in reversed(self._procs):
            if not p.alive():
                continue
            try:
                sig = signal.SIGINT if p is self._coupler else signal.SIGTERM
                p.stop(sig=sig, timeout=timeout)
            except AssertionError as error:
                failures.append(str(error))
        self.close()
        if failures:
            raise AssertionError("\n".join(failures))

    def close(self) -> None:
        for p in reversed(self._procs):
            p.kill()

    def merged_log(self) -> str:
        pattern = re.compile(r"^[A-Z][a-z]{2} [ \d]\d \d\d:\d\d:\d\d\.\d{6}")
        lines = [line for proc in self._procs for line in proc.text().splitlines()]
        return "\n".join(sorted(lines, key=lambda l: pattern.match(l).group(0) if pattern.match(l) else ""))

    def save_merged_log(self) -> Path:
        path = self._dir / "merged.log"
        path.write_text(self.merged_log())
        return path
