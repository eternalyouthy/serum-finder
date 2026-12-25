"""Indexer behaviour when the machine runs low on memory (MemoryError on Windows)."""

from __future__ import annotations

import tempfile
import threading
import unittest
from pathlib import Path
from typing import Any
from unittest import mock

import config as cfg_mod
from config import AppConfig, PresetLibraryConfig
from src import indexer as indexer_mod
from src.indexer import PresetIndexer

GB = 1024**3


class _NoModel:
    def load(self) -> None:  # pragma: no cover - never reached without rendered rows
        raise AssertionError("models must not load when nothing is rendered")


def _make_indexer(root: Path, n_presets: int, render_workers: int) -> PresetIndexer:
    lib_dir = root / "lib"
    lib_dir.mkdir()
    for i in range(n_presets):
        (lib_dir / f"P{i:03d}.fxp").write_bytes(f"preset-{i}".encode())
    plugin = root / "Serum.vst3"  # only has to exist: rendering is mocked
    plugin.write_bytes(b"x")
    cfg = AppConfig(
        serum1_plugin_path=plugin,
        serum2_plugin_path=plugin,
        preset_libraries=[PresetLibraryConfig(name="L1", synth="serum1", path=lib_dir, enabled=True)],
        cache_dir=root / "cache",
        index_dir=root / "index",
        batch_size_per_worker=10,
        render_workers=render_workers,
    )
    return PresetIndexer(config=cfg, embedder=_NoModel(), timbre=_NoModel())


class TestRenderWorkersFitMemory(unittest.TestCase):
    def test_worker_count_is_capped_by_free_memory(self) -> None:
        cfg = AppConfig(render_workers=8)
        with mock.patch.object(cfg_mod, "total_memory_bytes", return_value=16 * GB):
            self.assertEqual(cfg.effective_render_workers(available_bytes=64 * GB), 8)
            # "high" keeps 3 GB of 16 GB free: (5 GB - 3 GB) / 0.9 GB per worker -> 2
            with mock.patch.object(cfg_mod, "read_indexing_speed", return_value="high"):
                self.assertEqual(cfg.effective_render_workers(available_bytes=5 * GB), 2)
            # Almost nothing free: still renders, one worker at a time
            self.assertEqual(cfg.effective_render_workers(available_bytes=GB // 2), 1)

    def test_unknown_memory_falls_back_to_cpu_count(self) -> None:
        cfg = AppConfig(render_workers=3)
        with mock.patch.object(cfg_mod, "available_memory_bytes", return_value=None):
            self.assertEqual(cfg.effective_render_workers(), 3)


class TestIndexingSpeeds(unittest.TestCase):
    def plan(self, speed: str, threads: int, total_gb: float, avail_gb: float, worker_gb: float = 1.0) -> int:
        return cfg_mod.plan_render_workers(
            speed,
            threads=threads,
            total_bytes=int(total_gb * GB),
            avail_bytes=int(avail_gb * GB),
            worker_bytes=int(worker_gb * GB),
        ).workers

    def test_cpu_budget_per_speed(self) -> None:
        # Plenty of RAM: only the CPU budget counts, and there is no fixed cap of 8 any more
        for threads, expect in ((4, {"max": 3, "high": 2, "half": 2}),
                                (16, {"max": 15, "high": 14, "half": 8}),
                                (24, {"max": 23, "high": 21, "half": 12}),
                                (32, {"max": 31, "high": 28, "half": 16})):
            for speed, workers in expect.items():
                self.assertEqual(self.plan(speed, threads, 256, 250, 0.5), workers, (threads, speed))

    def test_ram_budget_per_speed(self) -> None:
        # 32 GB PC with 24 GB free, 2.5 GB per Serum 2 worker, 16 threads
        self.assertEqual(self.plan("max", 16, 32, 24, 2.5), 8)    # keeps 1.6 GB free
        self.assertEqual(self.plan("high", 16, 32, 24, 2.5), 7)   # keeps 4.8 GB free
        self.assertEqual(self.plan("half", 16, 32, 24, 2.5), 4)   # takes at most 12 GB of the 24
        # A full machine still renders with one worker
        for speed in cfg_mod.INDEXING_SPEEDS:
            self.assertEqual(self.plan(speed, 16, 8, 1, 2.5), 1)

    def test_speeds_are_ordered(self) -> None:
        for threads in (2, 4, 6, 8, 12, 16, 24, 64):
            for total, avail in ((8, 5), (16, 10), (32, 24), (64, 50)):
                w = {s: self.plan(s, threads, total, avail, 1.2) for s in cfg_mod.INDEXING_SPEEDS}
                self.assertGreaterEqual(w["max"], w["high"], (threads, total))
                self.assertGreaterEqual(w["high"], w["half"], (threads, total))

    def test_speed_is_read_from_config_json(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "config.json"
            self.assertEqual(cfg_mod.read_indexing_speed(path), "high")  # missing file
            path.write_text('{"indexing_speed": "half"}', encoding="utf-8")
            self.assertEqual(cfg_mod.read_indexing_speed(path), "half")
            path.write_text('{"indexing_speed": "turbo"}', encoding="utf-8")
            self.assertEqual(cfg_mod.read_indexing_speed(path), "high")
            path.write_text('{"indexing_sp', encoding="utf-8")  # half-written
            self.assertEqual(cfg_mod.read_indexing_speed(path), "high")

    def test_save_config_keeps_the_speed_setup_wrote(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "config.json"
            path.write_text('{"indexing_speed": "max", "render_workers": 3}', encoding="utf-8")
            cfg_mod.save_config(AppConfig(render_workers=5), path)
            self.assertEqual(cfg_mod.read_indexing_speed(path), "max")
            self.assertEqual(cfg_mod.load_config(path, auto_detect_if_empty=False).render_workers, 5)

    def test_available_memory_is_reported_on_this_os(self) -> None:
        avail = cfg_mod.available_memory_bytes()
        self.assertIsNotNone(avail)
        self.assertGreater(int(avail or 0), 0)


class TestIndexerSurvivesMemoryError(unittest.TestCase):
    def test_round_with_memory_error_is_retried_with_fewer_workers(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _make_indexer(Path(td), n_presets=25, render_workers=4)
            lock = threading.Lock()
            calls: list[int] = []

            def fake_render(synth: str, items: list[dict[str, Any]], stop_event: Any, progress_cb: Any) -> None:
                with lock:
                    calls.append(len(items))
                    first = len(calls) == 1
                if first:
                    # Two presets got through before the allocation failed
                    for it in items[:2]:
                        idx._update_row(it["id"], "failed", error="render failed")
                    raise MemoryError()
                for it in items:
                    idx._update_row(it["id"], "failed", error="render failed")

            logs: list[str] = []
            with (
                mock.patch.object(idx, "_run_render_batch", side_effect=fake_render),
                mock.patch.object(cfg_mod, "available_memory_bytes", return_value=64 * GB),
                mock.patch.object(indexer_mod, "read_indexing_speed", return_value="high"),
                mock.patch.object(indexer_mod, "_OOM_BACKOFF_SEC", 0.0),
            ):
                counts = idx.run(progress_cb=lambda info: logs.append(str(info.get("log", ""))))

            self.assertEqual(counts["pending"], 0)
            self.assertEqual(counts["failed"], 25)  # nothing skipped, nothing rendered twice
            self.assertEqual(sum(calls), 25 + 8)  # the interrupted chunk's 8 leftovers were re-queued
            self.assertTrue(any(": 4 parallel workers" in m for m in logs))
            self.assertTrue(any("Low memory while rendering with 4 workers" in m for m in logs))
            self.assertTrue(any(": 2 parallel workers" in m for m in logs))

    def test_persistent_memory_error_gives_up_without_losing_progress(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _make_indexer(Path(td), n_presets=5, render_workers=1)

            def always_oom(*_a: Any, **_k: Any) -> None:
                raise MemoryError()

            with (
                mock.patch.object(idx, "_run_render_batch", side_effect=always_oom),
                mock.patch.object(indexer_mod, "_OOM_BACKOFF_SEC", 0.0),
            ):
                with self.assertRaises(MemoryError):
                    idx.run()
            self.assertEqual(idx.get_counts()["pending"], 5)


class TestSpeedChangesWhileIndexing(unittest.TestCase):
    def test_new_speed_applies_from_the_next_round(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            idx = _make_indexer(Path(td), n_presets=60, render_workers=0)
            speeds = iter(["max"] + ["half"] * 100)

            def fake_render(synth: str, items: list[dict[str, Any]], stop_event: Any, progress_cb: Any) -> None:
                for it in items:
                    idx._update_row(it["id"], "failed", error="render failed")

            logs: list[dict[str, Any]] = []
            with (
                mock.patch.object(idx, "_run_render_batch", side_effect=fake_render),
                mock.patch.object(cfg_mod, "available_memory_bytes", return_value=200 * GB),
                mock.patch.object(cfg_mod, "total_memory_bytes", return_value=256 * GB),
                mock.patch.object(cfg_mod, "cpu_threads", return_value=4),
                mock.patch.object(indexer_mod, "read_indexing_speed", side_effect=lambda: next(speeds)),
            ):
                idx.run(progress_cb=lambda info: logs.append(dict(info)))
            workers = [(i.get("speed"), i.get("workers")) for i in logs if "workers" in i]
            self.assertEqual(workers[:2], [("max", 3), ("half", 2)])

    def test_worker_peaks_are_remembered_per_synth(self) -> None:
        mb = 1024**2
        with tempfile.TemporaryDirectory() as td:
            idx = _make_indexer(Path(td), n_presets=1, render_workers=1)
            default_s2 = cfg_mod.RENDER_WORKER_MEM_BYTES_BY_SYNTH["serum2"]
            self.assertEqual(idx._worker_mem_estimate({"serum2"}), default_s2)
            idx._set_meta("render_worker_peak_bytes_serum1", str(6 * GB))  # old key: ignored
            idx._load_worker_peaks()
            idx._note_worker_peak("serum1", 700 * mb)
            idx._note_worker_peak("serum1", "bogus")
            idx._save_worker_peaks()
            fresh = PresetIndexer(config=idx.config, embedder=_NoModel(), timbre=_NoModel())
            fresh._load_worker_peaks()
            self.assertEqual(fresh._worker_mem_estimate({"serum1"}), int(700 * mb * 1.15))
            # Workers of both synths side by side are sized for the larger one
            self.assertEqual(fresh._worker_mem_estimate({"serum1", "serum2"}), default_s2)

    def test_one_heavy_preset_does_not_pin_the_estimate(self) -> None:
        mb = 1024**2
        with tempfile.TemporaryDirectory() as td:
            idx = _make_indexer(Path(td), n_presets=1, render_workers=1)
            for peak in [500] * 6 + [5000] + [500] * 13:
                idx._note_worker_peak("serum2", peak * mb)
            self.assertEqual(idx._worker_mem_estimate({"serum2"}), int(500 * mb * 1.15))
            for _ in range(100):
                idx._note_worker_peak("serum2", 400 * mb)
            self.assertEqual(len(idx._worker_peaks["serum2"]), 64)


class TestSpeedFromTheApp(unittest.TestCase):
    """The desktop app / plugin sets the speed through the backend (POST /index/speed)."""

    def test_write_keeps_other_keys_and_drops_render_workers(self) -> None:
        import json
        import tempfile
        from pathlib import Path

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "config.json"
            path.write_text(json.dumps({"serum1_plugin_path": "C:/x.dll", "render_workers": 16}), encoding="utf-8")
            self.assertEqual(cfg_mod.write_indexing_speed("max", path), "max")
            raw = json.loads(path.read_text(encoding="utf-8"))
            self.assertEqual(raw["indexing_speed"], "max")
            self.assertEqual(raw["serum1_plugin_path"], "C:/x.dll")
            self.assertNotIn("render_workers", raw)
            self.assertEqual(cfg_mod.read_indexing_speed(path), "max")
            # Unknown values fall back to the default instead of being stored
            self.assertEqual(cfg_mod.write_indexing_speed("turbo", path), cfg_mod.DEFAULT_INDEXING_SPEED)

    def test_unreadable_config_is_never_replaced(self) -> None:
        import tempfile
        from pathlib import Path

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "config.json"
            path.write_text("{ half-written", encoding="utf-8")
            with self.assertRaises(ValueError):
                cfg_mod.write_indexing_speed("half", path)
            self.assertEqual(path.read_text(encoding="utf-8"), "{ half-written")

    def test_endpoint(self) -> None:
        import tempfile
        from pathlib import Path
        from unittest import mock

        from fastapi import HTTPException

        import server as srv

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "config.json"
            path.write_text("{}", encoding="utf-8")
            with mock.patch.object(cfg_mod, "DEFAULT_CONFIG_PATH", path), \
                    mock.patch.object(srv._config, "render_workers", 12):
                self.assertEqual(srv.set_index_speed(srv.IndexSpeedRequest(speed="Half"))["speed"], "half")
                self.assertEqual(srv._config.render_workers, 0)
                self.assertEqual(srv.index_status()["speed"], "half")
                with self.assertRaises(HTTPException):
                    srv.set_index_speed(srv.IndexSpeedRequest(speed="turbo"))


if __name__ == "__main__":
    unittest.main()
