"""Five notes per preset (one per octave) next to presets indexed with all ten."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest import mock

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

import test_backend_fixes as tbf  # noqa: E402

from config import AppConfig, PresetLibraryConfig  # noqa: E402
from src import features as F  # noqa: E402
from src import renderer as R  # noqa: E402
from src import search as search_mod  # noqa: E402
from src.duplicates import group_duplicates  # noqa: E402
from src.indexer import PresetIndexer  # noqa: E402

RENDERED_SLOTS = tuple(F.ANCHOR_NOTES.index(n) for n in F.RENDER_NOTES)


def _unit(rng: np.random.Generator, n: int, dim: int) -> np.ndarray:
    x = rng.standard_normal((n, dim)).astype(np.float32)
    return x / np.linalg.norm(x, axis=1, keepdims=True)


class TestRenderedNotes(unittest.TestCase):
    def _render(self, audible: Any) -> tuple[list[int], list[int]]:
        sess = R.BatchHostSession.__new__(R.BatchHostSession)
        sess.sample_rate, sess.note_midi, sess._mode = 44100, 60, "fake"
        sess.note_duration, sess.tail_duration = 1.0, 0.2
        played: list[int] = []

        def render_note(n: int, dur: float, tail: float, *_a: Any) -> np.ndarray:
            played.append(n)
            t = np.arange(int(44100 * (dur + tail))) / 44100
            y = np.sin(2 * np.pi * 440 * 2 ** ((n - 69) / 12) * t) * (0.5 if audible(n) else 0.0)
            return np.stack([y, y]).astype(np.float32)

        with (
            tempfile.TemporaryDirectory() as td,
            mock.patch.object(sess, "load_preset", lambda _p: None),
            mock.patch.object(sess, "render_note", render_note),
        ):
            out = sess.render_preset(Path("x.fxp"), Path(td) / "a.mp3", Path(td) / "b.mp3")
        self.assertEqual(out[2].shape[0], len(out[4]))
        return played, out[4]

    def test_one_note_per_octave(self) -> None:
        self.assertLessEqual(set(F.RENDER_NOTES), set(F.ANCHOR_NOTES))
        played, used = self._render(lambda _n: True)
        self.assertEqual(played, [24, 36, 48, 60, 72])
        self.assertEqual(used, [24, 36, 48, 60, 72])

    def test_notes_in_between_when_some_octaves_are_silent(self) -> None:
        played, used = self._render(lambda n: n in (42, 48, 54))
        self.assertEqual(sorted(set(played)), F.ANCHOR_NOTES)
        self.assertEqual(used, [42, 48, 54])


class TestDuplicatesAcrossNoteCounts(unittest.TestCase):
    def test_same_sound_is_grouped_whatever_notes_it_has(self) -> None:
        rng = np.random.default_rng(1)
        a, b = _unit(rng, 10, F.FEATURE_DIM), _unit(rng, 10, F.FEATURE_DIM)
        c = a.copy()
        c[4] = b[4]  # one octave differs
        few = list(RENDERED_SLOTS)
        chunks = [a, a[few], b, a[few], c[few], a, b[few][:3]]
        slots = [list(range(10)), few, list(range(10)), few, few, list(range(10)), few[:3]]
        hashes = [(f"h{i}", f"c{i}") for i in range(len(chunks))]
        gids, _ = group_duplicates(hashes, chunks, 10, fp_slots=slots, reduced_slots=RENDERED_SLOTS)
        self.assertEqual({i for i, g in enumerate(gids) if g == gids[0]}, {0, 1, 3, 5})
        old = [a, b, a, c]
        plain = group_duplicates(hashes[:4], old, 10)
        full = [list(range(10))] * 4
        self.assertEqual(plain, group_duplicates(hashes[:4], old, 10, fp_slots=full, reduced_slots=RENDERED_SLOTS))


class TestNotesBetween(unittest.TestCase):
    def test_only_for_presets_with_one_note_per_octave(self) -> None:
        rng = np.random.default_rng(2)
        old, silent_top = list(range(10)), [0, 1, 2, 3, 4]
        slots = np.asarray(old + list(RENDERED_SLOTS) + silent_top)
        a2p = np.asarray([0] * 10 + [1] * 5 + [2] * 5)
        timbre = _unit(rng, slots.size, F.TIMBRE_DIM)
        got = search_mod._notes_between(timbre, a2p, slots, np.ones(3, dtype=bool))
        assert got is not None
        self.assertEqual(got.anchor_to_preset[slots.size :].tolist(), [1] * 4)
        self.assertEqual(sorted(got.anchor_slots[slots.size :].tolist()), [1, 3, 5, 7])
        q, hub = _unit(rng, 1, F.TIMBRE_DIM)[0], rng.random(slots.size).astype(np.float32)
        raw = timbre @ q
        mid = timbre[10] + timbre[11]
        want = float(q @ mid / np.linalg.norm(mid)) - 0.5 * (hub[10] + hub[11])
        self.assertAlmostEqual(float(got.with_timbre(raw, hub)[slots.size]), want, places=5)
        np.testing.assert_allclose(got.with_timbre(raw, hub)[: slots.size], raw - hub)

    def test_an_old_index_gets_none(self) -> None:
        slots, a2p = np.tile(np.arange(10), 3), np.repeat(np.arange(3), 10)
        timbre = _unit(np.random.default_rng(3), 30, F.TIMBRE_DIM)
        self.assertIsNone(search_mod._notes_between(timbre, a2p, slots, np.ones(3, dtype=bool)))


class TestOldIndexStays(unittest.TestCase):
    def test_ten_note_presets_are_kept_and_new_ones_join_them(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            lib = root / "lib"
            lib.mkdir()
            old, new, plugin = lib / "Old.fxp", lib / "New.fxp", root / "Serum.vst3"
            for p in (old, new, plugin):
                p.write_bytes(p.name.encode())
            cfg = AppConfig(
                serum1_plugin_path=plugin,
                preset_libraries=[PresetLibraryConfig(name="L", synth="serum1", path=lib, enabled=True)],
                cache_dir=root / "cache",
                index_dir=root / "index",
            )
            idx = PresetIndexer(config=cfg, embedder=tbf._DummyEmbedder(), timbre=tbf._DummyTimbre())
            rid = tbf._seed_indexed_preset(idx, old, library_name="L", n_anchors=10, seed=1)
            sent: list[str] = []

            def render(_s: str, items: list[dict[str, Any]], _stop: Any, _cb: Any) -> None:
                for it in items:
                    sent.append(Path(it["preset_path"]).name)
                    idx._update_row(it["id"], "failed", error="x")

            with mock.patch.object(idx, "_run_render_batch", side_effect=render):
                idx.run()
            self.assertEqual(sent, ["New.fxp"])
            with idx._connect() as conn:
                conn.execute("DELETE FROM presets WHERE id != ?", (rid,))
                conn.commit()
            tbf._seed_indexed_preset(idx, new, library_name="L", n_anchors=5, anchor_notes=F.RENDER_NOTES, seed=2)
            self.assertEqual(idx.export_index(), 2)
            engine = search_mod.PresetSearchEngine(config=cfg, embedder=tbf._DummyEmbedder(), timbre=tbf._DummyTimbre())
            engine.reload_if_needed()
            snap = engine._snapshot
            assert snap is not None and snap.between is not None
            self.assertEqual(snap.between.left.size, 4)
            wav = tbf._write_test_wav(root / "q.wav")
            self.assertEqual({r["preset_name"] for r in engine.search(wav, top_k=5)}, {"Old", "New"})


if __name__ == "__main__":
    unittest.main()
