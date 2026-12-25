"""The "Hide drums" switch: which presets count as drums, and the search filter behind it."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import server  # noqa: E402
from config import AppConfig, PresetLibraryConfig  # noqa: E402
from src import search as search_mod  # noqa: E402
from src.indexer import PresetIndexer  # noqa: E402
from src.search import PresetSearchEngine, is_drum_preset  # noqa: E402
from tests.test_backend_fixes import _DummyEmbedder, _DummyTimbre, _seed_indexed_preset, _write_test_wav  # noqa: E402


def _is_drum(rel: str) -> bool:
    shown = rel.rsplit("/", 1)[-1]
    return is_drum_preset({"preset_name": shown, "rel_path": rel + ".fxp", "preset_path": f"C:/x/{rel}.fxp"})


class TestDrumNames(unittest.TestCase):
    def test_drums_in_a_percussive_folder(self) -> None:
        for name in ("RL Ace Kick", "HS Slappy Hats", "RL Deep Subz BD"):
            self.assertTrue(_is_drum("06 Percussive/" + name), name)
        for rel in ("06 Percussive/Wooden Perc", "06 Percussive/Glass Bells", "Percussive Tonal/Tuned Kick"):
            self.assertFalse(_is_drum(rel), rel)

    def test_drums_by_folder(self) -> None:
        for rel in (
            "Pack/Drums/Punchy 01",
            "Retro Vibes/Drums + Perc/Toms/Dull One",
            "SERUM DRUMS PACK/Loop 2",
            "Factory/CYMBALS1/RIDECYM2",
            "sEPHROs/Whole Kick/CAFEINIZE_4",
            "2.1 MAGNIFIK/DRUMS/BD LONG",
        ):
            self.assertTrue(_is_drum(rel), rel)

    def test_drums_by_name(self) -> None:
        for name in (
            "808 Kick", "GS_ZNTH_Hat", "DRUMS - KD03", "DR Tazer", "MO_TB_DR_Tooty_Stomp", "Hi-Hat Uzi", "Bass Drum 2",
            "Bassdrum 01 [CATSCAN]", "808 DRUM Clap 1", "Snare", "hihat_roller", "DRUMS - Bass Kickdrum", "Tekno Kik",
        ):  # fmt: skip
            self.assertTrue(_is_drum("Factory/" + name), name)

    def test_played_sounds_stay(self) -> None:
        for rel in (
            "Percussive Tonal/Pans Family/Hang Drum Rolls",
            "Percussive Organic/Kalimba Soft",
            "Drum_&_Bass Presetshare.com/Neuro 01",
            "UK Drum & Bass/Roller",
            "KICKBASS/Killing Machine",
            "Factory/BS Dust Kick",
            "iBenji/XLNT-LD PERC Cowboy",
            "Factory/Hammond Perc",
            "Factory/Steel Drums",
            "Factory/Log Drum 3",
            "Factory/Kicking Risers",
            "Factory/PR Kicking [CFA]",
            "Factory/Haters",
            "Factory/Disco Tom",
            "Phonk/Cowbell - Mane",
            "Factory/Helicopter Crash",
            "Factory/Dr. Who",
            "Factory/CH - High and Low",
            "Dan Maurer/Percussion/Big Bells",
            "Leads/Scissor Kick",
        ):
            self.assertFalse(_is_drum(rel), rel)

    def test_folders_above_the_library_do_not_count(self) -> None:
        item = {"preset_name": "Bright Saw", "preset_path": r"D:\Drums\MyLibrary\Leads\Bright Saw.fxp"}
        self.assertFalse(is_drum_preset(item, library_roots=[Path(r"D:\Drums\MyLibrary")]))
        self.assertFalse(is_drum_preset({**item, "rel_path": "Leads/Bright Saw.fxp"}))


class TestHideDrums(unittest.TestCase):
    def test_search_hides_drums_only_when_asked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            lib = root / "lib"
            files = [lib / "Leads/Saw.fxp", lib / "Drums/One.fxp", lib / "Arps/Up.fxp"]
            for i, f in enumerate(files):
                f.parent.mkdir(parents=True)
                f.write_bytes(b"p%d" % i)
            cfg = AppConfig(
                preset_libraries=[PresetLibraryConfig(name="L1", synth="serum1", path=lib, enabled=True)],
                cache_dir=root / "cache",
                index_dir=root / "index",
            )
            idx = PresetIndexer(config=cfg, embedder=_DummyEmbedder(), timbre=_DummyTimbre())
            for i, f in enumerate(files):
                _seed_indexed_preset(idx, f, n_anchors=2, anchor_notes=[36, 60], seed=i + 5)
            self.assertEqual(idx.export_index(), 3)
            engine = PresetSearchEngine(config=cfg, embedder=_DummyEmbedder(), timbre=_DummyTimbre())
            wav = _write_test_wav(root / "q.wav", sr=22050, dur_sec=1.5, freq=110.0)

            def found(**kw: Any) -> set[str]:
                return {Path(r["preset_path"]).stem for r in engine.search(wav, top_k=10, **kw)}

            self.assertEqual(found(), {"Saw", "One"})  # off unless asked: older plugins have no switch
            self.assertEqual(found(exclude_arps=False), {"Saw", "One", "Up"})
            self.assertEqual(found(exclude_drums=True), {"Saw"})
            self.assertEqual(found(exclude_drums=True, exclude_arps=False), {"Saw", "Up"})
            # The names are read once per loaded index, not on every search
            with mock.patch.object(search_mod, "names_drum", side_effect=AssertionError("read again")):
                self.assertEqual(found(exclude_drums=True), {"Saw"})
            # ... and again for a new index
            _seed_indexed_preset(idx, self._add(lib / "Kicks/Two.fxp"), n_anchors=2, anchor_notes=[36, 60], seed=9)
            self.assertEqual(idx.export_index(), 4)
            engine.reload_if_needed()
            self.assertEqual(found(exclude_drums=True), {"Saw"})
            self.assertEqual(found(), {"Saw", "One", "Two"})

    @staticmethod
    def _add(path: Path) -> Path:
        path.parent.mkdir(parents=True)
        path.write_bytes(b"new")
        return path

    def test_server_default_is_off(self) -> None:
        self.assertFalse(server.SearchPathRequest(path="x").exclude_drums)
        self.assertTrue(server.SearchPathRequest(path="x").exclude_arps)


if __name__ == "__main__":
    unittest.main()
