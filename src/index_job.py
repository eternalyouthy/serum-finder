"""Runs the indexer for the backend as a process of its own, as Setup always did.

In a thread of the HTTP server it took the interpreter from the server for seconds at a time
(database reads, embedding, writing and reloading a large index), so the plugin saw a backend
that did not answer. The process also runs at low priority without slowing searches down.
"""

from __future__ import annotations

import collections
import json
import os
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Callable

from config import PROJECT_ROOT

RESTART_DELAY_SEC = 10.0
MAX_FRUITLESS_RESTARTS = 3
STOP_GRACE_SEC = 180.0  # after a stop it still saves the index; far more than that takes


def _command(stop_file: Path, limit: int | None, retry_failed: bool) -> list[str]:
    cmd = [sys.executable, "-X", "utf8", "-u", str(PROJECT_ROOT / "index_library.py"), "--json-progress"]
    cmd += ["--stop-file", str(stop_file)]
    if limit is not None:
        cmd += ["--limit", str(int(limit))]
    if retry_failed:
        cmd.append("--retry-failed")
    return cmd


def _run_once(
    cmd: list[str], stop_file: Path, stop_event: threading.Event, on_info: Callable[[dict[str, Any]], None]
) -> tuple[int, str]:
    """(exit code, last lines of stderr)."""
    proc = subprocess.Popen(
        cmd,
        cwd=str(PROJECT_ROOT),
        # It ends with this server: it waits on our process handle (Windows) or on this pipe (POSIX)
        stdin=subprocess.DEVNULL if sys.platform == "win32" else subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        env={
            **os.environ,
            "PYTHONUTF8": "1",
            "PYTHONIOENCODING": "utf-8",
            "SERUM_FINDER_PARENT_PID": str(os.getpid()),
            "SERUM_FINDER_PARENT_PIPE": "1",
        },
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)
        | getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0),
    )
    tail: collections.deque[str] = collections.deque(maxlen=20)
    finished = threading.Event()

    def _drain_stderr() -> None:
        assert proc.stderr is not None
        for line in proc.stderr:
            if line.strip():
                tail.append(line.rstrip())

    def _pass_on_stop() -> None:
        while not finished.is_set():
            if stop_event.wait(0.3):
                try:
                    stop_file.touch()
                except OSError:
                    proc.kill()
                    return
                if not finished.wait(STOP_GRACE_SEC):
                    proc.kill()
                return

    threads = [threading.Thread(target=t, daemon=True) for t in (_drain_stderr, _pass_on_stop)]
    for t in threads:
        t.start()
    try:
        assert proc.stdout is not None
        for line in proc.stdout:
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                info = json.loads(line)
            except ValueError:
                continue
            if isinstance(info, dict):
                on_info(info)
        code = proc.wait()
    finally:
        finished.set()
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        for t in threads:
            t.join(timeout=2.0)
        for pipe in (proc.stdin, proc.stdout, proc.stderr):
            if pipe is not None:
                try:
                    pipe.close()
                except OSError:
                    pass
    return code, " | ".join(list(tail)[-3:])


def run_index_job(
    index_dir: Path,
    limit: int | None,
    retry_failed: bool,
    stop_event: threading.Event,
    on_info: Callable[[dict[str, Any]], None],
) -> bool:
    """Index until done or stopped (blocking). True when the indexer ended cleanly.

    An indexer that dies is started again; it goes on where it was. After a few starts in a row
    that indexed nothing it is left alone.
    """
    index_dir.mkdir(parents=True, exist_ok=True)
    stop_file = index_dir / f"indexer.{os.getpid()}.stop"
    done = [0]
    fruitless = 0

    def _count(info: dict[str, Any]) -> None:
        if "indexed" in info:
            done[0] = max(done[0], int(info["indexed"] or 0))
        on_info(info)

    try:
        while True:
            stop_file.unlink(missing_ok=True)
            before = done[0]
            code, err = _run_once(_command(stop_file, limit, retry_failed), stop_file, stop_event, _count)
            if code == 0 or stop_event.is_set():
                return code == 0
            print(f"[server] indexer exited {code}: {err}", file=sys.stderr, flush=True)
            fruitless = 0 if before > 0 and done[0] > before else fruitless + 1
            if limit is not None or fruitless >= MAX_FRUITLESS_RESTARTS:
                on_info({"log": f"Indexer stopped (exit code {code}): {err or 'no details'}"})
                return False
            on_info({"log": f"The indexer stopped unexpectedly (exit code {code}); starting it again..."})
            retry_failed = False
            if stop_event.wait(RESTART_DELAY_SEC):
                return False
    finally:
        stop_file.unlink(missing_ok=True)
