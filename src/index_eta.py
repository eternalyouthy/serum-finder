"""Time-left estimate of an indexing run, shown in the plugin and in Setup."""

from __future__ import annotations

import collections
import math
import threading
import time
from typing import Callable, Mapping, Sequence


class IndexEta:
    """Time left = work left / measured speed, with every synth weighed by what its presets cost.

    A plain "presets left x average time so far" is far off when synths differ: Serum 1 goes first
    and is quicker than Serum 2, which also gets fewer workers because each needs more RAM. The
    indexer therefore sends, per synth, the presets left, the presets finished, the seconds one takes
    in a worker (measured on this PC) and the workers it gets now. The work of a preset is seconds /
    workers; the speed is how fast that work really goes: 1.0 when the costs are right.

    * Speed of the last WINDOW_SEC, not of the whole run: it follows a busy PC.
    * Finished presets keep the workers of their time, so changing the speed shows at once, but take
      the newest seconds: better known costs must not look like a faster or slower PC.
    * Presets that only leave or join the queue (a folder switched off or on) are not work done.
    * The time is measured up to *now*: a stall makes the estimate grow instead of freezing it.
    * The value shown counts down and moves smoothly toward the new estimate.
    """

    WINDOW_SEC = 600.0
    MIN_ELAPSED_SEC = 20.0  # before this the speed is mostly worker start-up noise
    MIN_DONE = 10  # presets finished in this run
    # Weight of the costs themselves (speed 1.0) next to the measured speed: the start of the first
    # workers would otherwise look like a slow PC
    PRIOR_SEC = 60.0  # costs measured on this PC
    PRIOR_DEFAULT_SEC = 20.0  # built-in costs
    CHUNK = 10  # presets one worker gets at a time (config.batch_size_per_worker)
    SMOOTH_SEC = 45.0  # less early in the run, when the estimate is still settling

    def __init__(self, clock: Callable[[], float] = time.monotonic) -> None:
        self._clock = clock
        self._lock = threading.Lock()
        self._last: dict[str, tuple[int, int]] = {}  # synth -> (left, done)
        # (time, synth -> presets done, each divided by the workers of its time)
        self._samples: collections.deque[tuple[float, dict[str, float]]] = collections.deque()
        self._work: dict[str, float] = {}
        self._seconds: dict[str, float] = {}
        self._started: float | None = None
        self._done = 0
        self._left_presets: int | None = None
        self._left_work = 0.0
        self._measured = False
        self._shown: tuple[float, float] | None = None  # (time, seconds left)

    def update(self, work: Mapping[str, Sequence[float]], measured: bool = False) -> None:
        """`work`: synth -> (presets left, presets finished, seconds per preset, parallel workers).

        `measured`: the seconds come from this PC, so they are an estimate before the run has a speed.
        """
        with self._lock:
            now = self._clock()
            if not self._samples:
                self._samples.append((now, {}))
                self._started = now
            left_presets, left_work = 0, 0.0
            for synth, (left, done, seconds, workers) in work.items():
                left, done = max(0, int(left)), max(0, int(done))
                prev = self._last.get(synth)
                self._last[synth] = (left, done)
                left_presets += left
                workers = max(1.0, float(workers))
                # The last chunks cannot be shared out: ten presets left keep one worker busy, not all
                left_work += left * float(seconds) / min(workers, max(1.0, math.ceil(left / self.CHUNK)))
                self._seconds[synth] = float(seconds)
                if prev is None:
                    continue
                if left + done != sum(prev):
                    self._shown = None  # the queue itself changed
                elif done > prev[1]:
                    self._done += done - prev[1]
                    self._work[synth] = self._work.get(synth, 0.0) + (done - prev[1]) / workers
            self._left_presets, self._left_work = left_presets, left_work
            self._measured = bool(measured)
            if now - self._samples[-1][0] >= 1.0:
                self._samples.append((now, dict(self._work)))
            while len(self._samples) > 2 and now - self._samples[1][0] > self.WINDOW_SEC:
                self._samples.popleft()

    def eta_seconds(self) -> int | None:
        """Seconds left, 0 when only the final save is left, None while still measuring."""
        with self._lock:
            if self._left_presets is None:
                return None
            if self._left_presets == 0:
                return 0 if self._done > 0 else None
            now = self._clock()
            t0, before = self._samples[0]
            span = now - t0
            gained = sum((n - before.get(k, 0.0)) * self._seconds[k] for k, n in self._work.items())
            enough = self._done >= min(self.MIN_DONE, max(1, (self._done + self._left_presets) // 2))
            if not self._measured and (span < self.MIN_ELAPSED_SEC or not enough):
                return None
            prior = self.PRIOR_SEC if self._measured else self.PRIOR_DEFAULT_SEC
            prior /= 1.0 + span / 60.0  # fades: later only what was measured counts
            seconds = self._left_work * (span + prior) / (gained + prior)
            if self._shown is not None:
                dt = max(0.0, now - self._shown[0])
                counted = max(0.0, self._shown[1] - dt)
                smooth = min(self.SMOOTH_SEC, max(5.0, (now - (self._started or now)) / 4))
                seconds = counted + (1.0 - math.exp(-dt / smooth)) * (seconds - counted)
            self._shown = (now, seconds)
            return max(1, int(round(seconds)))
