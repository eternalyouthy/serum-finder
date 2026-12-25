"""Continuous render queue, retries and the indexer process of the backend."""

from __future__ import annotations

import json
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from typing import Any
from unittest import mock

import numpy as np

import config as cfg_mod
from config import PROJECT_ROOT, AppConfig, PresetLibraryConfig
from src import index_job
from src import indexer as indexer_mod
from src.indexer import PresetIndexer

GB = 1024**3


class _NoModel:
    def load(self) -> None:  # pragma: no cover
        raise AssertionError("models must not load when nothing is rendered")


def _indexer(root: Path, serum1: int = 0, serum2: int = 0, workers: int = 4, chunk: int = 10) -> PresetIndexer:
    lib = root / "lib"
    lib.mkdir()
    for i in range(serum1):
        (lib / f"A{i:03d}.fxp").write_bytes(f"one-{i}".encode())
    for i in range(serum2):
        (lib / f"B{i:03d}.SerumPreset").write_bytes(f"two-{i}".encode())
    plugin = root / "Serum.vst3"
    plugin.write_bytes(b"x")
    cfg = AppConfig(
        serum1_plugin_path=plugin,
        serum2_plugin_path=plugin,
        preset_libraries=[PresetLibraryConfig(name="L", synth="serum1", path=lib, enabled=True)],
        cache_dir=root / "cache",
        index_dir=root / "index",
        batch_size_per_worker=chunk,
        render_workers=workers,
    )
    return PresetIndexer(config=cfg, embedder=_NoModel(), timbre=_NoModel())


def _rows(idx: PresetIndexer) -> dict[str, tuple[str, str]]:
    with idx._connect() as conn:
        return {
            Path(r["preset_path"]).name: (r["status"], r["error"])
            for r in conn.execute("SELECT preset_path, status, error FROM presets")
        }


class _Run:
    """idx.run() with a fake renderer, plenty of RAM and the "high" speed."""

    def __init__(self, idx: PresetIndexer, render: Any) -> None:
        self.logs: list[str] = []
        with (
            mock.patch.object(idx, "_run_render_batch", side_effect=render),
            mock.patch.object(cfg_mod, "available_memory_bytes", return_value=64 * GB),
            mock.patch.object(indexer_mod, "read_indexing_speed", return_value="high"),
            mock.patch.object(indexer_mod, "_OOM_BACKOFF_SEC", 0.0),
        ):
            self.counts = idx.run(progress_cb=lambda info: self.logs.append(str(info.get("log", ""))))


class TestContinuousQueue(unittest.TestCase):
    def test_a_slow_chunk_does_not_hold_up_the_others(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=12, workers=2, chunk=1)
            others_done = threading.Event()
            lock = threading.Lock()
            seen: list[int] = []
            waited: list[bool] = []

            def render(_s: str, items: list[dict[str, Any]], _stop: Any, _cb: Any) -> None:
                with lock:
                    first = not seen
                    seen.append(items[0]["id"])
                if first:
                    waited.append(others_done.wait(timeout=20.0))
                idx._update_row(items[0]["id"], "failed", error="x")
                with lock:
                    if len(seen) == 12:
                        others_done.set()

            run = _Run(idx, render)
            self.assertEqual(waited, [True])  # with rounds it would wait for the timeout
            self.assertEqual(sorted(seen), sorted(set(seen)))
            self.assertEqual(run.counts["pending"], 0)

    def test_an_error_ends_the_run_and_its_workers(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=8, workers=4, chunk=1)
            stopped: list[bool] = []
            lock = threading.Lock()
            n = [0]

            def render(_s: str, _items: list[dict[str, Any]], stop: Any, _cb: Any) -> None:
                with lock:
                    n[0] += 1
                    mine = n[0]
                if mine == 1:
                    time.sleep(0.2)
                    raise OSError("disk full")
                end = time.monotonic() + 20
                while not stop.is_set() and time.monotonic() < end:
                    time.sleep(0.02)
                stopped.append(stop.is_set())

            with self.assertRaises(OSError):
                _Run(idx, render)
            self.assertTrue(stopped and all(stopped))
            self.assertEqual(idx.get_counts()["pending"], 8)


class TestWorkerLimitOfASynth(unittest.TestCase):
    def test_name_collision_lowers_the_worker_count_and_fails_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum2=30, workers=8, chunk=1)
            lock = threading.Lock()
            active, peak_after = [0], [0]
            collided = threading.Event()

            def render(_s: str, items: list[dict[str, Any]], _stop: Any, _cb: Any) -> None:
                with lock:
                    active[0] += 1
                    now = active[0]
                    if collided.is_set():
                        peak_after[0] = max(peak_after[0], now)
                try:
                    if now > 4:
                        collided.set()
                        raise indexer_mod._TooManyWorkersError("worker exit code 0xC0000035")
                    time.sleep(0.05)
                    idx._update_row(items[0]["id"], "failed", error="rendered")
                finally:
                    with lock:
                        active[0] -= 1

            run = _Run(idx, render)
            self.assertTrue(collided.is_set())
            self.assertTrue(all(err == "rendered" for _st, err in _rows(idx).values()))
            self.assertTrue(any("could not run 8 workers at once" in m for m in run.logs), run.logs)
            self.assertEqual(idx._load_worker_limits("high"), {"serum2": 4})  # the next run starts there
            self.assertEqual(idx._load_worker_limits("max"), {})

    def test_exit_code_raises_only_beside_other_workers(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            for peers, expect in ((3, indexer_mod._TooManyWorkersError), (1, None)):
                root = Path(td) / str(peers)
                root.mkdir()
                idx = _indexer(root, serum2=1)
                idx.scan_libraries()
                idx._running_workers = peers
                with idx._connect() as conn:
                    rid = conn.execute("SELECT id, preset_path FROM presets").fetchone()
                item = {"id": rid["id"], "preset_path": rid["preset_path"], "output_wav": "", "output_low_wav": ""}
                script = "import json,os;print(json.dumps({'event':'ready'}),flush=True);os._exit(0x35)"
                real = subprocess.Popen

                def popen(_cmd: Any, **kw: Any) -> Any:
                    return real([sys.executable, "-c", script], **kw)

                with (
                    mock.patch.object(indexer_mod.subprocess, "Popen", side_effect=popen),
                    mock.patch.object(indexer_mod, "_WORKER_LIMIT_EXIT_CODES", {0x35}),
                ):
                    if expect is not None:
                        with self.assertRaises(expect):
                            idx._run_render_batch("serum2", [item], None, None)
                        self.assertEqual(next(iter(_rows(idx).values()))[0], "pending")
                    else:
                        idx._run_render_batch("serum2", [item], None, None)  # one retry, then failed
                        self.assertEqual(next(iter(_rows(idx).values()))[0], "failed")


class TestMissingAndBrokenSynths(unittest.TestCase):
    def test_presets_of_a_synth_that_is_not_installed_stay_pending(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=2, serum2=3)
            idx.config.serum2_plugin_path = None
            idx.scan_libraries()
            with idx._connect() as conn:  # what older versions left behind
                conn.execute(
                    "UPDATE presets SET status = 'failed', error = 'Plugin not configured or missing for serum2: None' "
                    "WHERE synth = 'serum2'"
                )
                conn.commit()

            def render(synth: str, items: list[dict[str, Any]], _stop: Any, _cb: Any) -> None:
                self.assertEqual(synth, "serum1")
                for it in items:
                    idx._update_row(it["id"], "failed", error="x")

            run = _Run(idx, render)
            self.assertEqual(sum("Serum 2 not installed" in m for m in run.logs), 1)
            self.assertEqual(run.counts["pending"], 0)
            self.assertEqual(sum(st == "pending" for st, _e in _rows(idx).values()), 3)

    def test_a_synth_that_does_not_start_is_left_out(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=2, serum2=40, workers=2)
            calls: list[str] = []

            def render(synth: str, items: list[dict[str, Any]], _stop: Any, _cb: Any) -> None:
                calls.append(synth)
                if synth == "serum2":
                    raise indexer_mod._HostStartError("no licence")
                for it in items:
                    idx._update_row(it["id"], "failed", error="x")

            run = _Run(idx, render)
            self.assertLessEqual(calls.count("serum2"), 4)
            self.assertEqual(run.counts["pending"], 40)
            self.assertEqual(sum("does not start" in m for m in run.logs), 1)

    def test_a_synth_left_out_is_not_in_the_time_left(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=60, serum2=20, workers=1)
            infos: list[dict[str, Any]] = []

            def render(synth: str, items: list[dict[str, Any]], _stop: Any, cb: Any) -> None:
                if synth == "serum1":
                    raise indexer_mod._HostStartError("no licence")
                for it in items:
                    idx._update_row(it["id"], "failed", error="x")
                    cb({**idx.get_counts(), "log": "rendered"})

            with (
                mock.patch.object(idx, "_run_render_batch", side_effect=render),
                mock.patch.object(cfg_mod, "available_memory_bytes", return_value=64 * GB),
                mock.patch.object(indexer_mod, "read_indexing_speed", return_value="high"),
            ):
                idx.run(progress_cb=infos.append)
            after = [i for i in infos if i.get("log") == "rendered"]
            self.assertEqual({i["eta_work"]["serum1"][0] for i in after}, {0})
            self.assertEqual(after[-1]["pending"], 60)  # still shown as waiting

    def test_deferred_presets_are_rendered_alone_at_the_end(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=6, workers=3, chunk=2)
            alone: list[int] = []

            def render(_s: str, items: list[dict[str, Any]], _stop: Any, _cb: Any) -> None:
                for it in items:
                    name = Path(it["preset_path"]).name
                    if name == "A003.fxp" and len(items) > 1:
                        idx._defer_preset(it["id"], "Render timed out")
                    else:
                        if len(items) == 1:
                            alone.append(idx._running_workers)
                        idx._update_row(it["id"], "failed", error="done")

            _Run(idx, render)
            self.assertEqual(alone, [1])
            self.assertTrue(all(err == "done" for _st, err in _rows(idx).values()))


class TestTimeLeft(unittest.TestCase):
    def test_progress_carries_the_work_left_per_synth(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=30, serum2=30, workers=2)
            infos: list[dict[str, Any]] = []

            def render(_s: str, items: list[dict[str, Any]], _stop: Any, cb: Any) -> None:
                time.sleep(0.05)
                for it in items:
                    idx._update_row(it["id"], "failed", error="x")
                    cb({**idx.get_counts(), "log": "x"})

            with (
                mock.patch.object(idx, "_run_render_batch", side_effect=render),
                mock.patch.object(cfg_mod, "available_memory_bytes", return_value=64 * GB),
                mock.patch.object(indexer_mod, "read_indexing_speed", return_value="high"),
            ):
                idx.run(progress_cb=infos.append)
            work = [i["eta_work"] for i in infos if "eta_work" in i]
            self.assertEqual({s: w[0] for s, w in work[0].items()}, {"serum1": 30, "serum2": 30})
            self.assertEqual({s: w[:2] for s, w in work[-1].items()}, {"serum1": [0, 30], "serum2": [0, 30]})
            self.assertTrue(all(w[2] > 0 and w[3] >= 1 for w in work[-1].values()))
            again = PresetIndexer(config=idx.config, embedder=_NoModel(), timbre=_NoModel())
            again._load_render_seconds()
            self.assertEqual(set(again._render_sec), {"serum1", "serum2"})  # the next run starts with them


    def test_a_moment_without_free_memory_does_not_change_the_plan_much(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=1, workers=1)
            with mock.patch.object(indexer_mod.time, "monotonic", side_effect=[0.0, 1.0, 301.0]):
                idx._plan_workers("serum1", 8)
                idx._plan_workers("serum1", 1)
                self.assertGreater(idx._planned_workers["serum1"], 7.5)
                idx._plan_workers("serum1", 1)
                self.assertLess(idx._planned_workers["serum1"], 1.1)


class TestScanBesideWorkers(unittest.TestCase):
    def test_workers_can_write_while_the_folders_are_read(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=5)
            idx.scan_libraries()
            lib = idx.config.preset_libraries[0].path
            (lib / "A000.fxp").unlink()
            (lib / "A001.fxp").write_bytes(b"changed on disk")
            for i in range(3):
                (lib / f"New{i}.fxp").write_bytes(b"n")
            real = PresetIndexer._match_library_entry
            blocked: list[str] = []

            def slow_disk(path: str, entries: Any) -> Any:
                conn = sqlite3.connect(str(idx.db_path), timeout=0.0)
                try:
                    conn.execute("INSERT OR REPLACE INTO meta (key, value) VALUES ('probe', '1')")
                    conn.commit()
                except sqlite3.OperationalError:
                    blocked.append(path)
                finally:
                    conn.close()
                return real(path, entries)

            with (
                mock.patch.object(idx, "_match_library_entry", side_effect=slow_disk),
                mock.patch.object(indexer_mod, "_SCAN_COMMIT_ROWS", 2),
            ):
                self.assertEqual(idx.scan_libraries(), 3)
            self.assertEqual(blocked, [])
            self.assertEqual(idx._last_scan_stats, {"added": 3, "modified": 1, "removed": 1, "renamed": 0})
            self.assertEqual(len(_rows(idx)), 7)


class TestBackendExportBesideSetup(unittest.TestCase):
    """The backend must not write the index files while Setup's indexer owns the index."""

    def test_refresh_waits_for_the_index_lock(self) -> None:
        import server as srv

        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td), serum1=1)
            exports: list[dict[str, Any]] = []
            fake = mock.Mock()
            fake.export_index.side_effect = lambda **kw: exports.append(kw)
            lock = indexer_mod.IndexLock(idx.config.index_dir)
            self.assertTrue(lock.acquire())
            try:
                with (
                    mock.patch.object(srv, "_config", idx.config),
                    mock.patch.object(srv, "_search_engine", mock.Mock()),
                    mock.patch.object(srv, "PresetIndexer", return_value=fake),
                    mock.patch.object(srv, "_REFRESH_RETRY_SEC", 0.05, create=True),
                ):
                    with srv._refresh_cond:
                        gen = srv._request_refresh_locked(statistics=True)
                        thread = srv._refresh_thread
                    time.sleep(0.5)
                    self.assertEqual(exports, [])
                    lock.release()
                    assert thread is not None
                    thread.join(timeout=10.0)
                    self.assertFalse(thread.is_alive())
                    self.assertGreaterEqual(srv._refresh_completed_gen, gen)
                    self.assertEqual(len(exports), 2)  # quick, then with the statistics
                    stop = exports[1]["stop_event"]
                    self.assertFalse(stop.is_set())
                    self.assertTrue(lock.acquire())  # the refresh gave it back: Setup can start ...
                    time.sleep(srv._LOCK_PROBE_SEC + 0.05)
                    self.assertTrue(stop.is_set())  # ... and the statistics give way to it
            finally:
                lock.release()


class TestExports(unittest.TestCase):
    def test_quick_export_keeps_the_known_statistics(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _indexer(Path(td))
            d = idx.config.index_dir
            d.mkdir(parents=True, exist_ok=True)
            np.save(d / "hub_mean.npy", np.asarray([0.1, 0.2, 0.6], dtype=np.float32))
            meta = {
                "presets": [{"preset_path": "a"}, {"preset_path": "b"}],
                "anchor_to_preset": [0, 0, 1],
                "anchor_slots": [0, 1, 0],
            }
            (d / "metadata.json").write_text(json.dumps(meta), encoding="utf-8")
            got = idx._carry_hub_mean([("b", 0), ("new", 0), ("a", 1)])
            np.testing.assert_allclose(got, [0.6, 0.3, 0.2], atol=1e-6)
            np.save(d / "hub_mean.npy", np.zeros(3, dtype=np.float32))
            self.assertFalse(np.any(idx._carry_hub_mean([("a", 0)])))


class TestWorkerProcess(unittest.TestCase):
    def test_worker_does_not_load_torch(self) -> None:
        code = "import sys, src.render_worker, src.renderer; print([m for m in ('torch','transformers') if m in sys.modules])"
        out = subprocess.run(
            [sys.executable, "-X", "utf8", "-c", code], cwd=str(PROJECT_ROOT), capture_output=True, text=True, timeout=60
        )
        self.assertEqual(out.stdout.strip().splitlines()[-1:], ["[]"], out.stderr)

    def test_cached_cqt_filters_change_nothing(self) -> None:
        code = """
import numpy as np, sys
import src.features as F
y = np.random.default_rng(3).standard_normal(22050).astype(np.float32) * 0.1
if sys.argv[1] == "plain":
    F._cache_cqt_filters = lambda: None
a = F.spectrogram(y); b = F.spectrogram(y)
assert np.array_equal(a, b)
import hashlib; print(hashlib.sha256(np.ascontiguousarray(a).tobytes()).hexdigest())
"""
        outs = []
        for mode in ("plain", "cached"):
            r = subprocess.run(
                [sys.executable, "-X", "utf8", "-c", code, mode],
                cwd=str(PROJECT_ROOT), capture_output=True, text=True, timeout=90,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            outs.append(r.stdout.strip())
        self.assertEqual(outs[0], outs[1])

    def test_own_priority_is_really_lowered(self) -> None:
        code = (
            "from src.proc_priority import lower_process_priority, process_memory_bytes; import os;"
            "print(lower_process_priority(), process_memory_bytes(os.getpid()) > 1 << 20)"
        )
        r = subprocess.run([sys.executable, "-c", code], cwd=str(PROJECT_ROOT), capture_output=True, text=True, timeout=60)
        self.assertTrue(r.stdout.startswith("True"), r.stderr)
        if sys.platform != "darwin":
            self.assertEqual(r.stdout.split(), ["True", "True"])


class TestIndexJob(unittest.TestCase):
    def _job(self, code: str, stop_after: float | None = None, limit: int | None = None) -> tuple[bool, list[Any], int]:
        infos: list[Any] = []
        starts = [0]
        stop = threading.Event()

        def command(stop_file: Path, _limit: Any, _retry: Any) -> list[str]:
            starts[0] += 1
            return [sys.executable, "-u", "-c", code, str(stop_file), str(starts[0])]

        if stop_after is not None:
            threading.Timer(stop_after, stop.set).start()
        with (
            tempfile.TemporaryDirectory() as td,
            mock.patch.object(index_job, "_command", command),
            mock.patch.object(index_job, "RESTART_DELAY_SEC", 0.05),
        ):
            ok = index_job.run_index_job(Path(td), limit, False, stop, infos.append)
            self.assertEqual(list(Path(td).glob("*.stop")), [])
        return ok, infos, starts[0]

    def test_progress_and_clean_stop(self) -> None:
        code = (
            "import json,os,sys,time\nprint(json.dumps({'indexed':3}));print('noise')\n"
            "t=time.time()\nwhile not os.path.exists(sys.argv[1]) and time.time()-t<20: time.sleep(.05)\n"
            "print(json.dumps({'log':'Indexing stopped.'}))"
        )
        t0 = time.monotonic()
        ok, infos, starts = self._job(code, stop_after=1.0)
        self.assertTrue(ok)
        self.assertEqual((infos, starts), ([{"indexed": 3}, {"log": "Indexing stopped."}], 1))
        self.assertLess(time.monotonic() - t0, 15)

    def test_a_dead_indexer_is_restarted_then_given_up(self) -> None:
        ok, infos, starts = self._job("import sys; print('boom', file=sys.stderr); sys.exit(7)")
        self.assertFalse(ok)
        self.assertEqual(starts, index_job.MAX_FRUITLESS_RESTARTS)
        self.assertIn("boom", infos[-1]["log"])
        ok, _infos, starts = self._job("import sys; sys.exit(0 if sys.argv[2] == '2' else 7)")
        self.assertTrue(ok)
        self.assertEqual(starts, 2)


class TestIndexLock(unittest.TestCase):
    def test_only_one_indexer_per_index(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            a, b = indexer_mod.IndexLock(Path(td)), indexer_mod.IndexLock(Path(td))
            self.assertTrue(a.acquire())
            self.assertFalse(b.acquire())
            a.release()
            self.assertTrue(b.acquire())
            b.release()


if __name__ == "__main__":
    unittest.main()
