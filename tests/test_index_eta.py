"""IndexEta: time-left estimate shown in the plugin and in Setup while indexing."""

from __future__ import annotations

import sys
import unittest
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from src.index_eta import IndexEta  # noqa: E402


class _Clock:
    def __init__(self) -> None:
        self.t = 100.0

    def __call__(self) -> float:
        return self.t


class TestIndexEta(unittest.TestCase):
    def setUp(self) -> None:
        self.clock = _Clock()
        self.eta = IndexEta(self.clock)

    def feed(self, dt: float, *work: tuple[Any, ...], measured: bool = False) -> int | None:
        """work: (synth, left, done, seconds per preset[, workers])"""
        self.clock.t += dt
        self.eta.update({w[0]: (*w[1:4], *(w[4:] or (1,))) for w in work}, measured)
        return self.eta.eta_seconds()

    def test_none_until_there_is_a_speed(self) -> None:
        self.assertIsNone(self.eta.eta_seconds())
        self.assertIsNone(self.feed(0, ("serum1", 100, 0, 1.0)))
        self.assertIsNone(self.feed(5, ("serum1", 90, 10, 1.0)))  # too early
        self.assertEqual(self.feed(20, ("serum1", 75, 25, 1.0)), 75)  # 25 in 25 s

    def test_slower_synth_is_weighed(self) -> None:
        # 1,000 presets of Serum 1 at 1 s, then Serum 2 at 4 s each: right from the first minutes on
        s1, truth = 1000, 1000 + 4 * 500
        self.feed(0, ("serum1", s1, 0, 1.0), ("serum2", 500, 0, 4.0))
        for i in range(10, 1000, 10):
            got = self.feed(10, ("serum1", s1 - i, i, 1.0), ("serum2", 500, 0, 4.0))
            truth -= 10
            if i > 100:
                self.assertLess(abs(got - truth) / truth, 0.1, i)

    def test_wrong_absolute_costs_do_not_matter(self) -> None:
        self.feed(0, ("serum1", 200, 0, 7.0), ("serum2", 100, 0, 21.0))
        for i in range(1, 101):
            got = self.feed(2, ("serum1", 200 - i, i, 7.0), ("serum2", 100, 0, 21.0))
        self.assertAlmostEqual(got, 100 * 2 + 100 * 6, delta=40)

    def test_presets_leaving_the_queue_are_not_work(self) -> None:
        self.feed(0, ("serum1", 1000, 0, 1.0))
        for i in range(1, 61):
            self.feed(1, ("serum1", 1000 - i, i, 1.0))
        got = self.feed(1, ("serum1", 440, 60, 1.0))  # a folder with 500 presets was switched off
        self.assertAlmostEqual(got, 440, delta=20)
        got = self.feed(1, ("serum1", 440, 5060, 1.0))  # one with 5,000 indexed ones switched on
        self.assertAlmostEqual(got, 440, delta=30)

    def test_speed_change_shows_at_once(self) -> None:
        self.feed(0, ("serum1", 1000, 0, 4.0, 4))
        for i in range(1, 101):
            self.feed(1, ("serum1", 1000 - i, i, 4.0, 4))
        self.clock.t += 300  # nobody asked for a while: no smoothing left
        self.eta._samples[0] = (self.eta._samples[0][0] + 300, {})
        self.assertAlmostEqual(self.feed(1, ("serum1", 899, 101, 4.0, 2)), 1800, delta=60)

    def test_better_known_costs_do_not_look_like_another_speed(self) -> None:
        # 9 workers, 5.4 s a preset; until preset 60 the indexer only had a guess of 2 s
        self.feed(0, ("serum1", 1000, 0, 2.0, 9))
        for i in range(1, 121):
            got = self.feed(0.6, ("serum1", 1000 - i, i, 2.0 if i < 60 else 5.4, 9))
        self.assertAlmostEqual(got, 880 * 0.6, delta=60)

    def test_stall_grows_the_estimate(self) -> None:
        self.feed(0, ("serum1", 1000, 0, 1.0))
        for i in range(1, 101):
            before = self.feed(1, ("serum1", 1000 - i, i, 1.0))
        for _ in range(20):
            self.clock.t += 10
            after = self.eta.eta_seconds()
        self.assertGreater(after, before * 2)

    def test_costs_measured_before_give_an_estimate_at_once(self) -> None:
        self.assertEqual(self.feed(0, ("serum1", 300, 700, 0.5), measured=True), 150)

    def test_one_slow_answer_does_not_make_it_jump(self) -> None:
        self.feed(0, ("serum1", 1000, 0, 1.0))
        last = None
        for i in range(1, 400):
            got = self.feed(1.0 if i % 40 else 12.0, ("serum1", 1000 - i, i, 1.0))
            if last is not None and got is not None and i > 60:
                self.assertLess(abs(got - last), 40)
            last = got

    def test_the_last_chunk_has_one_worker(self) -> None:
        self.assertEqual(self.feed(0, ("serum2", 10, 0, 6.0, 4), measured=True), 60)

    def test_zero_when_only_saving_is_left(self) -> None:
        self.feed(0, ("serum1", 0, 50, 1.0))
        self.assertIsNone(self.eta.eta_seconds())  # nothing was indexed in this run
        self.feed(1, ("serum1", 5, 50, 1.0))
        self.assertEqual(self.feed(30, ("serum1", 0, 55, 1.0)), 0)


if __name__ == "__main__":
    unittest.main()
