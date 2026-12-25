"""Resumable batch preset indexer (multi-note rendering + timbre fingerprints + CLAP, SQLite/NPY index)."""

from __future__ import annotations

import argparse
import collections
import contextlib
import dataclasses
import gc
import hashlib
import json
import math
import os
import queue
import re
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import FIRST_COMPLETED, Future, ThreadPoolExecutor, wait
from pathlib import Path
from typing import Any, Callable, Iterator

import numpy as np

from config import (
    DEFAULT_CONFIG_PATH,
    PROJECT_ROOT,
    RENDER_WORKER_MEM_BYTES,
    RENDER_WORKER_MEM_BYTES_BY_SYNTH,
    AppConfig,
    atomic_replace,
    available_memory_bytes,
    load_config,
    norm_path_key,
    read_indexing_speed,
)
from src.duplicates import compute_preset_hashes, group_duplicates
from src.embedder import ClapEmbedder, InvalidAudioError, load_and_preprocess_audio
from src.index_eta import IndexEta
from src.features import ANCHOR_NOTES, FEATURE_DIM, FEATURE_VERSION, RENDER_NOTES, TIMBRE_DIM
from src.proc_priority import lower_process_priority, process_memory_bytes
from src.timbre import TIMBRE_CLIP_SAMPLES, TimbreEmbedder

SUPPORTED_EXTENSIONS = {".fxp", ".serumpreset"}
# Worker exit codes that mean Serum crashed natively: -N (POSIX, killed by the signal) or N
# (macOS worker routes the signal to _exit(N), see src/render_worker.py), Windows NTSTATUS.
_CRASH_EXIT_NAMES = {
    4: "SIGILL",
    5: "SIGTRAP",
    6: "SIGABRT",
    8: "SIGFPE",
    10: "SIGBUS",
    11: "SIGSEGV",
    12: "SIGSYS",
    0xC0000005: "access violation",
    0xC000001D: "illegal instruction",
    0xC0000409: "stack buffer overrun",
    0xC00000FD: "stack overflow",
    0xC0000035: "object name collision",
    0xC0000374: "heap corruption",
    0xC0000602: "fail fast",
}
# Exit codes that mean "too many of this synth at once on this PC", never a bad preset
_WORKER_LIMIT_EXIT_CODES = {0xC0000035}
_WORKER_LIMIT_META_KEY = "render_worker_limit"
_SYNTH_NAMES = {"serum1": "Serum 1", "serum2": "Serum 2"}
# A preset that timed out or crashed while other workers ran: failed for now, rendered once more
# alone at the end of every run until that decides it.
_RETRY_ALONE_ERROR_PREFIX = "Will be tried again alone: "
_MID_RUN_EXPORT_INTERVAL_SEC = 30.0
_MID_RUN_EXPORT_MAX_SEC = 300.0
_EMBED_MIN_PRESETS = 32  # the background embedding starts at this many rendered presets ...
_EMBED_MAX_WAIT_SEC = 20.0  # ... or after this time
_MAX_RENDERED_BACKLOG = 1500  # ~1 MB of audio each waits on disk: past this, rendering waits
_WORKERS_LOG_INTERVAL_SEC = 20.0
_SCAN_COMMIT_ROWS = 5000  # rows a folder scan writes in one transaction (~0.5 s)
# Set (in the DB) from the moment new presets are embedded until an export has published them
_EXPORT_PENDING_META_KEY = "export_pending"
# Seconds one preset takes in a render worker (start-up included), measured per synth on this PC and
# kept for the time-left estimate. The defaults (16 threads, 9 / 3 workers) serve until the first chunks.
_RENDER_SEC_META_KEY = "render_seconds_v1"
_RENDER_SEC_DEFAULT = {"serum1": 5.5, "serum2": 6.5}
_RENDER_SEC_WINDOW = 32
_MAX_OOM_RETRIES = 3
_OOM_BACKOFF_SEC = 3.0
# Peak memory of recent render workers (bytes, JSON list per synth, one value per worker process),
# kept so the next run starts sized by it. The old "render_worker_peak_bytes_*" keys held the
# largest peak ever seen, measured with torch loaded in the workers: ignored.
_WORKER_PEAK_META_KEY = "render_worker_peaks_v2"
_WORKER_PEAK_WINDOW = 64
_OUT_OF_MEMORY_HELP = (
    "Out of memory: the computer ran out of RAM while indexing. Close other programs "
    "(browser, DAW) and press Resume; indexing continues where it stopped. If it happens again, "
    'choose the "Half" indexing speed in Setup, set "render_workers": 2 in config.json or enlarge '
    "the Windows page file."
)


class _TooManyWorkersError(RuntimeError):
    """The synth cannot run this many processes at once here."""


class _HostStartError(RuntimeError):
    """The synth's host did not start (twice in a row); no preset was tried."""


class _ExportCancelled(Exception):
    """Indexing was stopped while the search statistics were being worked out."""


@dataclasses.dataclass
class _RunState:
    dirty: bool
    last_export_t: float
    export_interval: float = _MID_RUN_EXPORT_INTERVAL_SEC


@dataclasses.dataclass
class _Chunk:
    synth: str
    items: list[dict[str, Any]]
    workers: int  # planned worker count when it started
    cap_wave: int
    limit_wave: int
    started: float = dataclasses.field(default_factory=time.monotonic)


class _LinkedStop:
    """Set when the user stops the run or when the run itself has to end its workers."""

    def __init__(self, outer: threading.Event | None) -> None:
        self._outer = outer
        self._own = threading.Event()

    def set(self) -> None:
        self._own.set()

    def is_set(self) -> bool:
        return self._own.is_set() or (self._outer is not None and self._outer.is_set())


def _worker_exit_reason(code: int | None) -> str:
    """' (Serum crashed: SIGSEGV)' for a native crash exit code, else ''."""
    if code is None or code == 0:
        return ""
    if sys.platform == "win32":
        name = _CRASH_EXIT_NAMES.get(code & 0xFFFFFFFF) if code > 0xFF or code < 0 else None
    elif code < 0:
        name = _CRASH_EXIT_NAMES.get(-code)
    else:
        name = _CRASH_EXIT_NAMES.get(code) if sys.platform == "darwin" else None
    return f" (Serum crashed: {name})" if name else ""


def _is_apple_double(path: Path) -> bool:
    """macOS '._name' AppleDouble companions (unzip / copy to non-HFS drives), not presets."""
    return path.name.startswith("._")


def _free_memory_note() -> str:
    avail = available_memory_bytes()
    return f" ({avail / 1024**3:.1f} GB RAM free)" if avail is not None else ""

# Render workers run in parallel (up to 8). Without these caps numpy/OpenBLAS/MKL/numba size
# their thread pools to every core in *each* worker, so 8 workers oversubscribe the CPU many
# times over and starve the user's foreground apps (users saw lost keystrokes system-wide
# while indexing). One thread per worker keeps total load ~= worker count. Must be set via
# the child's environment: the pools are sized when numpy/numba are first imported.
_WORKER_THREAD_ENV = {
    "OMP_NUM_THREADS": "1",
    "OPENBLAS_NUM_THREADS": "1",
    "MKL_NUM_THREADS": "1",
    "NUMEXPR_NUM_THREADS": "1",
    "NUMBA_NUM_THREADS": "1",
}


def _safe_filename(name: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", name).strip("_")
    return cleaned[:64] or "preset"


def _preview_path_for(cache_dir: Path, preset_path: Path) -> Path:
    digest = hashlib.sha1(str(preset_path).encode("utf-8")).hexdigest()[:12]
    return cache_dir / f"{digest}_{_safe_filename(preset_path.stem)}.mp3"


# Names written by _preview_path_for / _preview_low_path_for (and the .wav previews of older versions)
_CACHED_PREVIEW_RE = re.compile(r"^[0-9a-f]{12}_.*\.(mp3|wav)$", re.IGNORECASE)


def _preview_low_path_for(cache_dir: Path, preset_path: Path) -> Path:
    digest = hashlib.sha1(str(preset_path).encode("utf-8")).hexdigest()[:12]
    return cache_dir / f"{digest}_{_safe_filename(preset_path.stem)}_low.mp3"


CSLS_K = 50
# Rows of the [rows, N_anchors] float32 similarity block computed at once. 128 rows keep the
# peak at ~0.15 GB for a 22k-preset library (224k anchors); 512 rows plus an argpartition index
# copy needed ~2 GB on top of the loaded models and could end a finished run with MemoryError.
_HUB_CHUNK_ROWS = 128
_HUB_CHUNK_ROWS_LOW_MEM = 16
# Mid-run exports (every _MID_RUN_EXPORT_INTERVAL_SEC) only compute CSLS stats while they are cheap
# (cost grows with N_anchors^2: ~20k anchors take a few seconds, 150k take minutes).
_HUB_MIDRUN_MAX_ANCHORS = 20_000
_HUB_META_KEY = "hub_mean_sig"
_HUB_LOW_MEMORY_NOTE = (
    "Not enough free memory to compute the search statistics; search works without them "
    "(slightly less accurate). Close other programs and run indexing again to add them."
)


def _hub_blas_threads() -> int:
    """BLAS threads for the CSLS pass: a quarter of the cores (1..4), so the DAW and desktop stay responsive."""
    return max(1, min(4, (os.cpu_count() or 2) // 4))


@contextlib.contextmanager
def _limit_blas_threads(n_threads: int) -> Iterator[None]:
    """Temporarily cap numpy's BLAS pool (threadpoolctl comes with librosa -> scikit-learn)."""
    try:
        from threadpoolctl import threadpool_limits

        limiter: Any = threadpool_limits(limits=max(1, int(n_threads)), user_api="blas")
    except Exception:
        limiter = contextlib.nullcontext()
    with limiter:
        yield


def csls_hub_signature(timbre_mat: np.ndarray, anchor_group_ids: np.ndarray, k: int = CSLS_K) -> str:
    """Hash of everything hub_mean depends on, so an unchanged index reuses the saved hub_mean.npy."""
    t = np.ascontiguousarray(timbre_mat)
    g = np.ascontiguousarray(anchor_group_ids, dtype=np.int64)
    h = hashlib.blake2b(digest_size=16)
    h.update(f"csls-v1|{t.shape}|{t.dtype.str}|{int(k)}|".encode("ascii"))
    h.update(memoryview(t).cast("B"))
    h.update(memoryview(g).cast("B"))
    return h.hexdigest()


def compute_csls_hub_mean(
    timbre_mat: np.ndarray,
    anchor_to_preset: np.ndarray,
    group_ids: np.ndarray,
    k: int = CSLS_K,
    chunk_size: int = _HUB_CHUNK_ROWS,
    blas_threads: int | None = None,
    progress: Callable[[int, int], None] | None = None,
) -> np.ndarray:
    """Compute per-anchor mean cosine similarity to top-k impostor (other-group) anchors.

    Memory: one [chunk_size, N] float32 block (+ a bool mask of the same shape), partitioned in
    place. CPU: BLAS capped to `blas_threads` (default _hub_blas_threads()). `progress(done, total)`
    is called after every chunk.
    """
    n_anc = int(timbre_mat.shape[0])
    if n_anc == 0:
        return np.zeros(0, dtype=np.float32)
    t_f32 = np.ascontiguousarray(timbre_mat, dtype=np.float32)
    a2p = np.asarray(anchor_to_preset, dtype=np.int64)
    anc_gids = np.asarray(group_ids, dtype=np.int64)[a2p]
    hub_mean = np.zeros(n_anc, dtype=np.float32)
    k_take = min(max(1, int(k)), n_anc)
    kth = n_anc - k_take
    rows = max(1, int(chunk_size))
    with _limit_blas_threads(blas_threads if blas_threads is not None else _hub_blas_threads()):
        for s in range(0, n_anc, rows):
            e = min(n_anc, s + rows)
            sim = t_f32[s:e] @ t_f32.T
            sim[anc_gids[s:e, None] == anc_gids[None, :]] = -2.0  # same preset group is not an impostor
            sim.partition(kth, axis=1)  # in place: the k largest values end up in the last k columns
            top = sim[:, kth:]
            valid = top > -1.5
            counts = valid.sum(axis=1)
            sums = np.where(valid, top, 0.0).sum(axis=1, dtype=np.float64)
            hub_mean[s:e] = np.where(counts > 0, sums / np.maximum(counts, 1), 0.0)
            del sim, top, valid
            if progress is not None:
                progress(e, n_anc)
    return hub_mean


def _effective_synth(preset_path: Path) -> str:
    """Route .fxp presets to Serum 1 host and .SerumPreset to Serum 2 host."""
    return "serum2" if preset_path.suffix.lower() == ".serumpreset" else "serum1"


_INSERT_PRESET_SQL = """
INSERT OR IGNORE INTO presets
(preset_path, preset_name, synth, library_name, extension, preview_wav, preview_low_wav,
 anchor_wavs, anchor_notes, embedding_count, status, error, file_mtime, file_size, updated_at)
VALUES (?, ?, ?, ?, ?, ?, ?, '[]', '[]', 1, 'pending', '', ?, ?, ?)
"""


class PresetIndexer:
    """Resumable SQLite-backed preset scanner, crash-isolated renderer, and CLAP indexer."""

    def __init__(
        self,
        config: AppConfig | None = None,
        embedder: ClapEmbedder | None = None,
        timbre: TimbreEmbedder | None = None,
        read_only: bool = False,
    ) -> None:
        self.config = config or load_config()
        self.read_only = bool(read_only)
        self.anchor_dir = self.config.cache_dir / "_anchors"
        self.db_path = self.config.index_dir / "presets.db"
        self._last_scan_stats: dict[str, int] = {"added": 0, "modified": 0, "removed": 0, "renamed": 0}
        self._worker_peak_lock = threading.Lock()
        self._worker_peaks: dict[str, collections.deque[int]] = {}  # synth -> peaks of its recent workers
        self._saved_worker_peaks: dict[str, list[int]] = {}
        self._live_workers: dict[int, tuple[str, int]] = {}  # batch thread -> (synth, worker pid)
        self._running_workers = 1  # render workers running side by side right now
        self._crashed_preset_ids: set[int] = set()  # got their one retry in a new worker in this run
        self._started_synths: set[str] = set()
        self._left_out_synths: set[str] = set()  # do not start: not rendered any more in this run
        self.follow_config_path: Path | None = None  # config.json to re-read while a run is going
        self._followed_stamp: tuple[int, int] | None = None
        self._render_sec: dict[str, collections.deque[float]] = {}  # synth -> recent seconds per preset
        self._planned_workers: dict[str, float] = {}  # synth -> average over the last minute or so
        self._planned_t: dict[str, float] = {}
        self._synth_counts: dict[str, tuple[int, int]] = {}  # synth -> (left, finished), from get_counts()
        self._eta = IndexEta()
        self._membership_cache: tuple[tuple[str, ...], dict[str, bool]] = ((), {})
        self._counts_lock = threading.Lock()
        self._counts_cache: tuple[float, float, dict[str, int]] | None = None  # (time, cost, counts)
        if self.read_only:
            self.embedder = embedder
            self.timbre = timbre
            return
        self.embedder = embedder or ClapEmbedder(model_name=self.config.clap_model)
        self.timbre = timbre or TimbreEmbedder()
        self.config.cache_dir.mkdir(parents=True, exist_ok=True)
        self.anchor_dir.mkdir(parents=True, exist_ok=True)
        self.config.index_dir.mkdir(parents=True, exist_ok=True)
        self._init_db()

    @contextlib.contextmanager
    def _connect(self) -> Iterator[sqlite3.Connection]:
        """Connection that commits on success, rolls back on error and is always closed.

        (sqlite3's own `with conn:` only commits; it never closes the handle.)
        """
        if self.read_only:
            raise RuntimeError("Cannot open a writable SQLite connection on a read_only PresetIndexer.")
        conn = sqlite3.connect(str(self.db_path), timeout=30.0)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA busy_timeout = 30000")
        try:
            yield conn
            conn.commit()
        except BaseException:
            conn.rollback()
            raise
        finally:
            conn.close()

    @contextlib.contextmanager
    def _connect_readonly(self) -> Iterator[sqlite3.Connection]:
        """Strictly read-only SQLite connection that never creates or mutates presets.db."""
        uri = self.db_path.resolve().as_uri() + "?mode=ro"
        conn = sqlite3.connect(uri, uri=True, timeout=30.0)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA busy_timeout = 30000")
        try:
            yield conn
        finally:
            conn.close()

    def _init_db(self) -> None:
        with self._connect() as conn:
            conn.execute("PRAGMA journal_mode = WAL")
            conn.execute("PRAGMA synchronous = NORMAL")
            conn.execute(
                """
                CREATE TABLE IF NOT EXISTS presets (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    preset_path TEXT UNIQUE NOT NULL,
                    preset_name TEXT NOT NULL,
                    synth TEXT NOT NULL,
                    library_name TEXT NOT NULL,
                    extension TEXT NOT NULL,
                    preview_wav TEXT NOT NULL,
                    preview_low_wav TEXT DEFAULT '',
                    anchor_wavs TEXT DEFAULT '[]',
                    anchor_notes TEXT DEFAULT '[]',
                    embedding_count INTEGER DEFAULT 1,
                    status TEXT NOT NULL DEFAULT 'pending',
                    error TEXT DEFAULT '',
                    embedding BLOB,
                    file_mtime REAL DEFAULT 0,
                    file_size INTEGER DEFAULT -1,
                    updated_at REAL NOT NULL
                )
                """
            )
            cols = {str(r["name"]) for r in conn.execute("PRAGMA table_info(presets)").fetchall()}
            if "anchor_wavs" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN anchor_wavs TEXT DEFAULT '[]'")
            if "anchor_notes" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN anchor_notes TEXT DEFAULT '[]'")
            if "embedding_count" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN embedding_count INTEGER DEFAULT 1")
            if "fingerprints" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN fingerprints BLOB")
            if "timbre_embs" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN timbre_embs BLOB")
            if "file_hash" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN file_hash TEXT DEFAULT ''")
            if "content_hash" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN content_hash TEXT DEFAULT ''")
            if "file_mtime" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN file_mtime REAL DEFAULT 0")
            if "file_size" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN file_size INTEGER DEFAULT -1")
            if "preview_low_wav" not in cols:
                conn.execute("ALTER TABLE presets ADD COLUMN preview_low_wav TEXT DEFAULT ''")
            conn.execute("CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)")
            # Only stamp feature_version on a brand-new empty DB. Never destructively wipe
            # existing embeddings from __init__(); upgrades happen explicitly in run().
            row = conn.execute("SELECT value FROM meta WHERE key = 'feature_version'").fetchone()
            if row is None:
                cnt = int(conn.execute("SELECT COUNT(*) FROM presets").fetchone()[0])
                if cnt == 0:
                    conn.execute(
                        "INSERT OR REPLACE INTO meta (key, value) VALUES ('feature_version', ?)",
                        (str(FEATURE_VERSION),),
                    )
            conn.execute("CREATE INDEX IF NOT EXISTS idx_presets_status ON presets(status)")
            # get_counts() reads only these columns: without this it walks past every embedding blob
            conn.execute("CREATE INDEX IF NOT EXISTS idx_presets_counts ON presets(status, synth, preset_path)")
            conn.commit()

    def _ensure_feature_version(
        self, progress_cb: Callable[[dict[str, Any]], None] | None = None
    ) -> bool:
        """Rebuild an index made by an older FEATURE_VERSION from scratch; refuse to downgrade newer DBs.

        An older index is not migrated row by row: the preset rows, the exported index files and
        the rendered previews / anchors are all deleted, and the next scan adds every preset of
        every enabled library again as new. Nothing from the old model can survive the update.
        """
        with self._connect() as conn:
            row = conn.execute("SELECT value FROM meta WHERE key = 'feature_version'").fetchone()
            cnt = int(conn.execute("SELECT COUNT(*) FROM presets").fetchone()[0])
            if row is not None:
                db_ver = int(row["value"])
                if db_ver == FEATURE_VERSION:
                    return False
                if db_ver > FEATURE_VERSION:
                    raise RuntimeError(
                        f"Index database uses newer feature_version={db_ver} "
                        f"(this backend supports {FEATURE_VERSION}); refusing to wipe embeddings."
                    )
            else:
                db_ver = 0
        index_files_present = (self.config.index_dir / "metadata.json").is_file()
        if cnt == 0 and not index_files_present:
            self._set_meta("feature_version", str(FEATURE_VERSION))
            return False

        # Files first, the DB stamp last: if this is interrupted, the next run sees the old
        # version again and repeats the wipe.
        removed_files = self._wipe_render_cache() + self._wipe_index_files()
        with self._connect() as conn:
            conn.execute("DELETE FROM presets")
            conn.execute("DELETE FROM meta")
            conn.execute(
                "INSERT INTO meta (key, value) VALUES ('feature_version', ?)",
                (str(FEATURE_VERSION),),
            )
            conn.commit()
        try:
            with self._connect() as conn:
                conn.execute("VACUUM")  # give back the space of the old embeddings
        except sqlite3.Error:
            pass
        if progress_cb:
            progress_cb(
                {
                    **self.get_counts(),
                    "log": (
                        f"Index was built by an older version (feature_version {db_ver} -> {FEATURE_VERSION}): "
                        f"removed the old index ({cnt} presets, {removed_files} cached files); "
                        "all presets will be indexed from scratch."
                    ),
                }
            )
        return True

    def _wipe_render_cache(self) -> int:
        """Delete the previews and anchor clips this indexer rendered into cache_dir."""
        removed = 0
        cache = self.config.cache_dir
        if self.anchor_dir.is_dir():
            removed += sum(1 for p in self.anchor_dir.rglob("*") if p.is_file())
            shutil.rmtree(self.anchor_dir, ignore_errors=True)
        if cache.is_dir():
            # Only our own preview names (12 hex digits of the path hash + "_"): cache_dir is
            # configurable and may hold files that are not ours.
            for p in cache.iterdir():
                if p.is_file() and _CACHED_PREVIEW_RE.match(p.name):
                    try:
                        p.unlink()
                        removed += 1
                    except OSError:
                        pass
        return removed

    def _wipe_index_files(self) -> int:
        removed = 0
        for name in ("timbre.npy", "fingerprints.npy", "clap.npy", "hub_mean.npy", "metadata.json", "embeddings.npy"):
            p = self.config.index_dir / name
            try:
                if p.is_file():
                    p.unlink()
                    removed += 1
            except OSError:
                pass
        return removed

    def get_counts(self, active_only: bool = True) -> dict[str, int]:
        counts = {"total": 0, "pending": 0, "rendered": 0, "indexed": 0, "failed": 0}
        if not self.db_path.is_file():
            return counts
        prefixes = self._active_library_prefixes() if active_only else []
        if active_only and not prefixes:
            return counts
        try:
            with self._connect_readonly() as conn:
                if active_only:
                    rows = conn.execute("SELECT preset_path, status, synth FROM presets").fetchall()
                    known = self._membership_cache
                    if known[0] != tuple(prefixes):
                        known = (tuple(prefixes), {})
                        self._membership_cache = known
                    member = known[1]
                    # Presets of a synth that is not installed cannot be indexed: not counted as waiting
                    # (unless no synth is set at all: then the user should see what is there)
                    missing = {s for s in _SYNTH_NAMES if not self._synth_available(s)}
                    if len(missing) == len(_SYNTH_NAMES):
                        missing = set()
                    by_synth: dict[str, list[int]] = {}
                    for path, st, synth in rows:
                        inside = member.get(path)
                        if inside is None:
                            inside = member[path] = self._in_library_prefixes(str(path), prefixes)
                        if not inside or (st == "pending" and synth in missing):
                            continue
                        counts["total"] += 1
                        if st in counts:
                            counts[st] += 1
                            by_synth.setdefault(synth, [0, 0])[0 if st == "pending" else 1] += 1
                    self._synth_counts = {synth: (left, done) for synth, (left, done) in by_synth.items()}
                else:
                    rows = conn.execute(
                        "SELECT status, COUNT(*) AS cnt FROM presets GROUP BY status"
                    ).fetchall()
                    for row in rows:
                        st = str(row["status"])
                        cnt = int(row["cnt"])
                        counts["total"] += cnt
                        if st in counts:
                            counts[st] = cnt
        except sqlite3.OperationalError:
            return {"total": 0, "pending": 0, "rendered": 0, "indexed": 0, "failed": 0}
        return counts

    def _progress_counts(self) -> dict[str, int]:
        """get_counts() for progress lines: may be a moment old, costs at most ~5 % of the time."""
        with self._counts_lock:
            now = time.monotonic()
            cached = self._counts_cache
            if cached is not None and now - cached[0] < 20.0 * cached[1]:
                return dict(cached[2])
            counts = self.get_counts()
            done = time.monotonic()
            self._counts_cache = (done, done - now, counts)
            return dict(counts)

    def scan_libraries(self) -> int:
        """Scan configured libraries: add new presets, detect edits/renames, and prune deleted files.

        The folders are read first and the DB is written after that, in short transactions: the
        render workers' results need the same write lock and fail after waiting 30 s for it, and a
        big folder or a network drive takes longer than that to read.
        """
        now = time.time()
        inserted = 0
        modified = 0
        removed = 0
        renamed = 0

        entries = self._active_library_entries()
        accessible_entries = [e for e in entries if e[3]]  # root_is_dir == True
        accessible_prefixes = [e[0] for e in accessible_entries]

        inserts: list[tuple[Any, ...]] = []
        updates: list[tuple[str, tuple[Any, ...]]] = []

        with self._connect_readonly() as conn:
            existing_rows = conn.execute(
                """
                SELECT id, preset_path, library_name, status, file_hash,
                       file_mtime, file_size, preview_wav, COALESCE(preview_low_wav, '') AS preview_low_wav, anchor_wavs
                FROM presets
                """
            ).fetchall()
        existing_by_key: dict[str, sqlite3.Row] = {
            norm_path_key(str(r["preset_path"])): r for r in existing_rows
        }
        seen_keys: set[str] = set()
        stale_files: list[Path] = []

        for _prefix, lib_root, _lib_name, _is_dir in accessible_entries:
            for path in sorted(lib_root.rglob("*")):
                if not path.is_file():
                    continue
                ext_lower = path.suffix.lower()
                if ext_lower not in SUPPORTED_EXTENSIONS or _is_apple_double(path):
                    continue
                try:
                    resolved_path = path.resolve()
                    st = resolved_path.stat()
                except OSError:
                    continue
                resolved = str(resolved_path)
                norm_key = norm_path_key(resolved)
                if norm_key in seen_keys:
                    continue
                seen_keys.add(norm_key)

                matched = self._match_library_entry(resolved, entries)
                eff_lib_name = matched[2] if matched is not None else _lib_name
                file_mtime = float(st.st_mtime)
                file_size = int(st.st_size)

                prev = existing_by_key.get(norm_key)
                if prev is None:
                    preview_wav = str(_preview_path_for(self.config.cache_dir, resolved_path))
                    preview_low_wav = str(_preview_low_path_for(self.config.cache_dir, resolved_path))
                    synth = _effective_synth(resolved_path)
                    inserts.append(
                        (
                            resolved,
                            resolved_path.stem,
                            synth,
                            eff_lib_name,
                            resolved_path.suffix,
                            preview_wav,
                            preview_low_wav,
                            file_mtime,
                            file_size,
                            now,
                        )
                    )
                    continue

                row_id = int(prev["id"])
                if str(prev["library_name"]) != eff_lib_name:
                    updates.append(
                        (
                            "UPDATE presets SET library_name = ?, updated_at = ? WHERE id = ?",
                            (eff_lib_name, now, row_id),
                        )
                    )
                    renamed += 1

                old_size = int(prev["file_size"]) if prev["file_size"] is not None else -1
                old_mtime = float(prev["file_mtime"] or 0.0)
                old_hash = str(prev["file_hash"] or "")
                row_status = str(prev["status"])

                file_changed = False
                stat_update_needed = False
                if old_size >= 0:
                    if old_size != file_size or abs(old_mtime - file_mtime) > 1e-3:
                        stat_update_needed = True
                        try:
                            new_hash = hashlib.sha256(resolved_path.read_bytes()).hexdigest()
                        except OSError:
                            new_hash = ""
                        if not old_hash or (new_hash and new_hash != old_hash):
                            file_changed = True
                else:
                    # First scan after adding file_mtime/file_size columns: verify existing
                    # indexed rows against stored file_hash once without invalidating unchanged ones.
                    stat_update_needed = True
                    if old_hash and row_status == "indexed":
                        try:
                            new_hash = hashlib.sha256(resolved_path.read_bytes()).hexdigest()
                        except OSError:
                            new_hash = old_hash
                        if new_hash != old_hash:
                            file_changed = True

                if file_changed:
                    for ap in json.loads(str(prev["anchor_wavs"] or "[]")):
                        if str(ap).endswith(".npz"):
                            stale_files.append(Path(str(ap)))
                    updates.append(
                        (
                            """
                            UPDATE presets
                            SET status = 'pending', embedding = NULL, fingerprints = NULL, timbre_embs = NULL,
                                preview_low_wav = '', anchor_wavs = '[]', anchor_notes = '[]', file_hash = '', content_hash = '',
                                error = '', file_mtime = ?, file_size = ?, updated_at = ?
                            WHERE id = ?
                            """,
                            (file_mtime, file_size, now, row_id),
                        )
                    )
                    modified += 1
                elif stat_update_needed:
                    updates.append(
                        (
                            "UPDATE presets SET file_mtime = ?, file_size = ? WHERE id = ?",
                            (file_mtime, file_size, row_id),
                        )
                    )

        cache_prefix = norm_path_key(str(self.config.cache_dir.resolve()))
        if not cache_prefix.endswith(os.sep):
            cache_prefix += os.sep

        for norm_key, prev in existing_by_key.items():
            if norm_key in seen_keys:
                continue
            preset_path_str = str(prev["preset_path"])
            if not self._in_library_prefixes(preset_path_str, accessible_prefixes):
                continue
            if os.path.isfile(preset_path_str):
                continue
            updates.append(("DELETE FROM presets WHERE id = ?", (int(prev["id"]),)))
            removed += 1
            for ap in json.loads(str(prev["anchor_wavs"] or "[]")):
                if str(ap).endswith(".npz"):
                    stale_files.append(Path(str(ap)))
            for p_col in ("preview_wav", "preview_low_wav"):
                preview_str = str(prev[p_col] or "")
                if preview_str:
                    norm_prev = norm_path_key(preview_str)
                    if norm_prev.startswith(cache_prefix):
                        p_obj = Path(preview_str)
                        stale_files.append(p_obj)
                        if p_obj.suffix.lower() == ".mp3":
                            stale_files.append(p_obj.with_suffix(".wav"))

        writes = [(_INSERT_PRESET_SQL, row) for row in inserts] + updates
        for start in range(0, len(writes), _SCAN_COMMIT_ROWS):
            if start:
                time.sleep(0.15)  # SQLite looks for the lock every 0.1 s: let a waiting worker have it
            with self._connect() as conn:
                for sql, params in writes[start : start + _SCAN_COMMIT_ROWS]:
                    changed = conn.execute(sql, params).rowcount
                    if sql is _INSERT_PRESET_SQL:
                        inserted += max(0, changed)

        for sf_path in stale_files:
            try:
                sf_path.unlink(missing_ok=True)
            except OSError:
                pass

        self._last_scan_stats = {
            "added": inserted,
            "modified": modified,
            "removed": removed,
            "renamed": renamed,
        }
        return inserted

    def reset_failed_to_pending(self) -> int:
        with self._connect() as conn:
            cur = conn.execute(
                "UPDATE presets SET status = 'pending', error = '', updated_at = ? WHERE status = 'failed'",
                (time.time(),),
            )
            conn.commit()
            return cur.rowcount

    def _update_row(
        self,
        row_id: int,
        status: str,
        preview_wav: str | None = None,
        preview_low_wav: str | None = None,
        anchor_wavs: list[str] | None = None,
        anchor_notes: list[int] | None = None,
        error: str = "",
    ) -> None:
        with self._connect() as conn:
            if preview_wav is not None:
                if anchor_notes is not None:
                    conn.execute(
                        "UPDATE presets SET status = ?, preview_wav = ?, preview_low_wav = COALESCE(?, preview_low_wav), "
                        "anchor_wavs = ?, anchor_notes = ?, error = ?, updated_at = ? WHERE id = ?",
                        (
                            status,
                            preview_wav,
                            preview_low_wav,
                            json.dumps(anchor_wavs or []),
                            json.dumps([int(n) for n in anchor_notes]),
                            error,
                            time.time(),
                            row_id,
                        ),
                    )
                else:
                    conn.execute(
                        "UPDATE presets SET status = ?, preview_wav = ?, preview_low_wav = COALESCE(?, preview_low_wav), "
                        "anchor_wavs = ?, error = ?, updated_at = ? WHERE id = ?",
                        (status, preview_wav, preview_low_wav, json.dumps(anchor_wavs or []), error, time.time(), row_id),
                    )
            else:
                conn.execute(
                    "UPDATE presets SET status = ?, error = ?, updated_at = ? WHERE id = ?",
                    (status, error, time.time(), row_id),
                )
            conn.commit()

    def _plugin_for_synth(self, synth_kind: str) -> Path | None:
        if synth_kind == "serum2":
            return self.config.serum2_plugin_path
        return self.config.serum1_plugin_path

    def _active_library_entries(self) -> list[tuple[str, Path, str, bool]]:
        """Enabled library metadata sorted by prefix length descending (most specific root first)."""
        entries: list[tuple[str, Path, str, bool]] = []
        for lib in self.config.preset_libraries:
            if not lib.enabled:
                continue
            try:
                resolved_path = lib.path.resolve()
            except OSError:
                resolved_path = lib.path
            norm = norm_path_key(str(resolved_path))
            if not norm.endswith(os.sep):
                norm += os.sep
            entries.append((norm, resolved_path, lib.name, resolved_path.is_dir()))
        entries.sort(key=lambda e: len(e[0]), reverse=True)
        return entries

    def _active_library_prefixes(self) -> list[str]:
        """Normalized directory prefixes for all enabled preset libraries in config."""
        return [e[0] for e in self._active_library_entries()]

    @staticmethod
    def _match_library_entry(
        preset_path: str, entries: list[tuple[str, Path, str, bool]]
    ) -> tuple[str, Path, str, bool] | None:
        if not entries:
            return None
        norm = norm_path_key(preset_path)
        for entry in entries:
            if norm.startswith(entry[0]):
                return entry
        return None

    @staticmethod
    def _in_library_prefixes(preset_path: str, prefixes: list[str]) -> bool:
        if not prefixes:
            return False
        norm = norm_path_key(preset_path)
        return any(norm.startswith(pref) for pref in prefixes)

    def _run_render_batch(
        self,
        synth_kind: str,
        items: list[dict[str, Any]],
        stop_event: threading.Event | None,
        progress_cb: Callable[[dict[str, Any]], None] | None,
    ) -> None:
        plugin_path = self._plugin_for_synth(synth_kind)
        if plugin_path is None or not plugin_path.exists():
            raise _HostStartError(f"plugin not found: {plugin_path}")

        idx = 0
        init_failures = 0
        last_init_error = ""
        while idx < len(items):
            if stop_event is not None and stop_event.is_set():
                break
            if init_failures >= 2:
                # The host failed to start twice in a row: it will not start for the rest either
                raise _HostStartError(last_init_error or "failed twice")

            sub_items = items[idx:]
            job = {
                "synth": synth_kind,
                "plugin_path": str(plugin_path),
                "sample_rate": self.config.sample_rate,
                "note_midi": self.config.note_midi,
                "note_velocity": self.config.note_velocity,
                "note_duration": self.config.note_duration,
                "tail_duration": self.config.tail_duration,
                "disable_s2_clips": bool(self.config.disable_s2_clips),
                "delete_stale_wav": bool(getattr(self, "_delete_stale_wav_in_run", True)),
                "anchor_dir": str(self.anchor_dir),
                "items": sub_items,
            }
            with tempfile.NamedTemporaryFile(
                mode="w", suffix=".json", encoding="utf-8", delete=False
            ) as tf:
                json.dump(job, tf)
                manifest_path = Path(tf.name)

            proc = subprocess.Popen(
                [sys.executable, "-X", "utf8", "-u", "-m", "src.render_worker", str(manifest_path)],
                cwd=str(PROJECT_ROOT),
                # On Windows the worker watches SERUM_FINDER_PARENT_PID via WaitForSingleObject
                # (avoiding synchronous stdin pipe locks); POSIX keeps the stdin-EOF pipe open.
                stdin=subprocess.DEVNULL if sys.platform == "win32" else subprocess.PIPE,
                env={
                    **os.environ,
                    **_WORKER_THREAD_ENV,
                    "PYTHONUTF8": "1",
                    "PYTHONIOENCODING": "utf-8",
                    "SERUM_FINDER_PARENT_PID": str(os.getpid()),
                    "SERUM_FINDER_PARENT_PIPE": "1",
                },
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
                # Below-normal priority so indexing yields to the DAW and the rest of the desktop
                # (it still uses all idle CPU). The venv launcher's child inherits this class.
                # POSIX lowers its own priority via os.nice() in src/render_worker.py.
                creationflags=getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0),
            )

            line_queue: queue.Queue[str | None] = queue.Queue()
            # Drain stderr continuously: an unread pipe fills up (a few KB of Serum/JUCE
            # logging) and blocks the worker until the render timeout kills it.
            stderr_tail: collections.deque[str] = collections.deque(maxlen=20)

            def _reader() -> None:
                assert proc.stdout is not None
                for raw_line in proc.stdout:
                    line_queue.put(raw_line)
                line_queue.put(None)

            def _stderr_reader() -> None:
                assert proc.stderr is not None
                for err_line in proc.stderr:
                    stderr_tail.append(err_line.rstrip())

            reader_t = threading.Thread(target=_reader, daemon=True)
            stderr_t = threading.Thread(target=_stderr_reader, daemon=True)
            reader_t.start()
            stderr_t.start()

            ready = False
            processed_in_worker = 0
            worker_peak = 0
            peers = self._running_workers
            try:
                while idx < len(items):
                    if stop_event is not None and stop_event.is_set():
                        proc.kill()
                        break

                    per_item_budget = float(self.config.render_timeout_sec) + float(len(ANCHOR_NOTES) * 3)
                    timeout_sec = 60.0 if not ready else per_item_budget
                    # Wait in short slices so a stop request is honoured within ~0.5 s
                    deadline = time.monotonic() + timeout_sec
                    raw_line = None
                    got_line = False
                    while True:
                        if stop_event is not None and stop_event.is_set():
                            break
                        remaining = deadline - time.monotonic()
                        if remaining <= 0:
                            break
                        try:
                            raw_line = line_queue.get(timeout=min(0.5, remaining))
                            got_line = True
                            break
                        except queue.Empty:
                            continue
                    if not got_line and stop_event is not None and stop_event.is_set():
                        proc.kill()
                        break
                    if not got_line:
                        proc.kill()
                        if not ready:
                            init_failures += 1
                            last_init_error = f"Host initialization timed out for {synth_kind}"
                            if progress_cb:
                                progress_cb({**self.get_counts(), "log": f"{last_init_error} (attempt {init_failures}/2)"})
                            if init_failures < 2 and (stop_event is None or not stop_event.is_set()):
                                time.sleep(1.0)
                        else:
                            cur_item = items[idx]
                            err_msg = f"Render timed out (>{timeout_sec:.0f}s): {Path(cur_item['preset_path']).name}"
                            peers = max(peers, self._running_workers)
                            if peers > 1:  # the PC may have been too busy
                                self._defer_preset(cur_item["id"], err_msg)
                                err_msg += f" while {peers} workers ran; it is tried again alone at the end"
                            else:
                                self._update_row(cur_item["id"], "failed", error=err_msg)
                            if progress_cb:
                                progress_cb({**self.get_counts(), "log": err_msg})
                            idx += 1
                        break

                    if raw_line is None:
                        # stdout closed: the worker is exiting. Wait for its exit code and drain stderr
                        # before reading stderr_tail.
                        try:
                            code = proc.wait(timeout=5.0)
                        except subprocess.TimeoutExpired:
                            proc.kill()
                            code = proc.wait()
                        stderr_t.join(timeout=1.0)
                        detail = f": {stderr_tail[-1]}" if stderr_tail else ""
                        peers = max(peers, self._running_workers)
                        if peers > 1 and (int(code) & 0xFFFFFFFF) in _WORKER_LIMIT_EXIT_CODES:
                            raise _TooManyWorkersError(f"worker exit code 0x{int(code) & 0xFFFFFFFF:08X}")
                        if not ready:
                            init_failures += 1
                            last_init_error = (
                                f"Worker exited before ready (code {code}){_worker_exit_reason(code)}{detail}"
                            )
                            if progress_cb:
                                progress_cb({**self.get_counts(), "log": f"{last_init_error} (attempt {init_failures}/2)"})
                            if init_failures < 2 and (stop_event is None or not stop_event.is_set()):
                                time.sleep(1.0)
                        elif idx < len(items):
                            cur_item = items[idx]
                            err_msg = (
                                f"Worker exited (code {code}){_worker_exit_reason(code)} on "
                                f"{Path(cur_item['preset_path']).name}{detail}"
                            )
                            if int(cur_item["id"]) not in self._crashed_preset_ids:
                                # Random crashes happen: one more try, first in the next worker
                                self._crashed_preset_ids.add(int(cur_item["id"]))
                                err_msg += "; retrying it in a new worker"
                            elif peers > 1:
                                self._defer_preset(cur_item["id"], err_msg)
                                err_msg += f" while {peers} workers ran; it is tried again alone at the end"
                                idx += 1
                            else:
                                self._update_row(cur_item["id"], "failed", error=err_msg)
                                idx += 1
                            if progress_cb:
                                progress_cb({**self.get_counts(), "log": err_msg})
                        break

                    raw_line = raw_line.strip()
                    if not raw_line:
                        continue
                    try:
                        msg = json.loads(raw_line)
                    except json.JSONDecodeError:
                        continue

                    ev = msg.get("event")
                    if ev == "start":
                        with self._worker_peak_lock:
                            self._live_workers[threading.get_ident()] = (synth_kind, int(msg.get("pid") or 0))
                        continue
                    if ev == "ready":
                        ready = True
                        self._started_synths.add(synth_kind)
                        init_failures = 0
                        last_init_error = ""
                        stderr_tail.clear()
                        continue
                    if ev == "init_error":
                        raise _HostStartError(str(msg.get("error") or "unknown error"))
                    if ev == "item":
                        worker_peak = max(worker_peak, int(msg.get("peak_mem") or 0))
                        peers = self._running_workers
                        cur_item = items[idx]
                        st = msg.get("status", "failed")
                        if st == "rendered":
                            raw_notes = msg.get("anchor_notes")
                            parsed_notes = [int(n) for n in raw_notes] if isinstance(raw_notes, list) else []
                            self._update_row(
                                cur_item["id"],
                                "rendered",
                                preview_wav=msg.get("preview_wav"),
                                preview_low_wav=str(msg.get("preview_low_wav") or ""),
                                anchor_wavs=[msg["features_path"]] if msg.get("features_path") else [],
                                anchor_notes=parsed_notes,
                            )
                        else:
                            self._update_row(cur_item["id"], "failed", error=str(msg.get("error", "Render failed")))
                        idx += 1
                        processed_in_worker += 1
                        stderr_tail.clear()
                        if progress_cb:
                            name = Path(cur_item["preset_path"]).name
                            log_line = f"[{synth_kind}] {st}: {name}" + (
                                f" ({msg.get('error')})" if st == "failed" else ""
                            )
                            progress_cb({**self._progress_counts(), "current_preset": name, "log": log_line})
            finally:
                self._note_worker_peak(synth_kind, worker_peak)  # one value per worker process
                with self._worker_peak_lock:
                    self._live_workers.pop(threading.get_ident(), None)
                try:
                    if proc.poll() is None:
                        proc.kill()
                    proc.wait(timeout=3.0)
                except Exception:
                    pass
                reader_t.join(timeout=1.0)
                stderr_t.join(timeout=1.0)
                for pipe in (proc.stdout, proc.stderr, proc.stdin):
                    if pipe is not None:
                        try:
                            pipe.close()
                        except Exception:
                            pass
                manifest_path.unlink(missing_ok=True)

            if processed_in_worker == 0 and idx >= len(items):
                break

    def _embed_rendered(
        self,
        stop_event: threading.Event | None,
        progress_cb: Callable[[dict[str, Any]], None] | None,
    ) -> int:
        """Attach rendered fingerprints, ONNX timbre embeddings, and preview CLAP embeddings."""
        with self._connect() as conn:
            rows = conn.execute(
                """
                SELECT id, preset_name, preview_wav, anchor_wavs, COALESCE(anchor_notes, '[]') AS anchor_notes
                FROM presets
                WHERE status = 'rendered'
                ORDER BY id ASC
                """
            ).fetchall()

        if not rows:
            return 0

        if progress_cb:
            progress_cb(
                {
                    **self.get_counts(),
                    "current_preset": "Loading CLAP + timbre models...",
                    "log": f"Embedding {len(rows)} rendered presets...",
                }
            )

        # Pre-load models before touching any rows or .npz files so model-init failures
        # (missing weights, offline HF cache miss, OOM) never mark rendered presets failed
        # or delete their rendered .npz artefacts.
        assert self.embedder is not None and self.timbre is not None
        if hasattr(self.embedder, "load"):
            self.embedder.load()
        if hasattr(self.timbre, "load"):
            self.timbre.load()

        embedded_total = 0
        batch_size = 16
        for start in range(0, len(rows), batch_size):
            if stop_event is not None and stop_event.is_set():
                break

            ready: list[tuple[sqlite3.Row, np.ndarray, np.ndarray, list[int], Path, np.ndarray | None]] = []
            use_predecoded = hasattr(self.embedder, "embed_waveforms")

            for r in rows[start : start + batch_size]:
                feat_paths = [Path(p) for p in json.loads(str(r["anchor_wavs"] or "[]"))]
                preview = Path(str(r["preview_wav"]))
                fps: np.ndarray | None = None
                clips: np.ndarray | None = None
                clap_wf: np.ndarray | None = None
                anchor_notes: list[int] = []
                try:
                    db_notes = json.loads(str(r["anchor_notes"] or "[]"))
                    if isinstance(db_notes, list):
                        anchor_notes = [int(n) for n in db_notes]
                except Exception:
                    anchor_notes = []

                if feat_paths and feat_paths[0].suffix == ".npz" and feat_paths[0].is_file():
                    try:
                        with np.load(str(feat_paths[0]), allow_pickle=False) as d:
                            fps = np.asarray(d["fingerprints"], dtype=np.float16).reshape(-1, FEATURE_DIM)
                            clips = np.asarray(d["clips"], dtype=np.float16).reshape(-1, TIMBRE_CLIP_SAMPLES)
                            if "anchor_notes" in d:
                                anchor_notes = [int(n) for n in np.asarray(d["anchor_notes"]).ravel().tolist()]
                            if "clap_waveform" in d:
                                cand_wf = np.asarray(d["clap_waveform"], dtype=np.float32).ravel()
                                if cand_wf.size > 0 and np.isfinite(cand_wf).all():
                                    clap_wf = cand_wf
                    except Exception:
                        fps, clips, clap_wf = None, None, None
                if (
                    fps is None
                    or clips is None
                    or fps.shape[0] == 0
                    or fps.shape[0] != clips.shape[0]
                    or not preview.is_file()
                ):
                    # Missing/legacy/corrupt artefacts: delete corrupt .npz and render this preset again
                    if feat_paths and feat_paths[0].suffix == ".npz":
                        feat_paths[0].unlink(missing_ok=True)
                    self._update_row(int(r["id"]), "pending", preview_wav=str(preview), anchor_wavs=[], anchor_notes=[])
                    continue

                decoded_wf: np.ndarray | None = clap_wf
                if use_predecoded and decoded_wf is None:
                    try:
                        decoded_wf = load_and_preprocess_audio(preview, apply_dereverb=False)
                    except (InvalidAudioError, OSError) as audio_exc:
                        err_msg = f"Embed audio error ({type(audio_exc).__name__}): {audio_exc}"
                        self._update_row(int(r["id"]), "failed", error=err_msg)
                        feat_paths[0].unlink(missing_ok=True)
                        if progress_cb:
                            progress_cb({**self.get_counts(), "log": f"{r['preset_name']}: {err_msg}"})
                        continue

                ready.append((r, fps, clips, anchor_notes, feat_paths[0], decoded_wf))

            if not ready:
                continue

            try:
                if use_predecoded:
                    clap_vecs = self.embedder.embed_waveforms([wf for _, _, _, _, _, wf in ready if wf is not None])
                else:
                    clap_vecs = self.embedder.embed_batch(
                        [Path(str(r["preview_wav"])) for r, _, _, _, _, _ in ready],
                        batch_size=16,
                        apply_dereverb=False,
                    )
                all_clips = np.vstack([clips for _, _, clips, _, _, _ in ready]).astype(np.float32)
                all_timbre = self.timbre.embed_waveforms(all_clips, batch_size=64).astype(np.float16)
                per_item_embs: list[
                    tuple[sqlite3.Row, np.ndarray, np.ndarray, list[int], Path, np.ndarray, np.ndarray]
                ] = []
                t_offset = 0
                for (r, fps, clips, notes, feat_path, _wf), clap_vec in zip(ready, clap_vecs):
                    n_anc = int(clips.shape[0])
                    t_embs = all_timbre[t_offset : t_offset + n_anc]
                    t_offset += n_anc
                    per_item_embs.append((r, fps, clips, notes, feat_path, clap_vec, t_embs))
            except (InvalidAudioError, OSError) as batch_audio_exc:
                # Per-file audio failure in embed_batch fallback: isolate bad files without losing good ones
                per_item_embs = []
                for r, fps, clips, notes, feat_path, _wf in ready:
                    try:
                        clap_vec = self.embedder.embed_batch(
                            [Path(str(r["preview_wav"]))], batch_size=1, apply_dereverb=False
                        )[0]
                        t_embs = self.timbre.embed_waveforms(
                            clips.astype(np.float32), batch_size=64
                        ).astype(np.float16)
                        per_item_embs.append((r, fps, clips, notes, feat_path, clap_vec, t_embs))
                    except (InvalidAudioError, OSError) as item_exc:
                        err_msg = f"Embed error ({type(item_exc).__name__}): {item_exc}"
                        self._update_row(int(r["id"]), "failed", error=err_msg)
                        feat_path.unlink(missing_ok=True)
                        if progress_cb:
                            progress_cb(
                                {**self.get_counts(), "log": f"{r['preset_name']}: {err_msg} (batch: {batch_audio_exc})"}
                            )
            except Exception as model_exc:
                # Model/OOM/runtime failure: NEVER delete .npz files or mark rendered presets failed.
                if progress_cb:
                    progress_cb(
                        {
                            **self.get_counts(),
                            "log": f"Model embedding failed ({type(model_exc).__name__}): {model_exc}; rendered artefacts preserved.",
                        }
                    )
                raise

            if not per_item_embs:
                continue

            now = time.time()
            with self._connect() as conn:
                for r, fps, _clips, notes, _feat_path, clap_vec, t_embs in per_item_embs:
                    conn.execute(
                        """
                        UPDATE presets
                        SET status = 'indexed', embedding = ?, fingerprints = ?, timbre_embs = ?, embedding_count = ?,
                            anchor_wavs = '[]', anchor_notes = ?, error = '', updated_at = ?
                        WHERE id = ?
                        """,
                        (
                            clap_vec.astype(np.float32).tobytes(),
                            fps.tobytes(),
                            t_embs.tobytes(),
                            int(fps.shape[0]),
                            json.dumps(notes if len(notes) == int(fps.shape[0]) else []),
                            now,
                            int(r["id"]),
                        ),
                    )
                conn.execute(
                    "INSERT OR REPLACE INTO meta (key, value) VALUES (?, ?)",
                    (_EXPORT_PENDING_META_KEY, str(time.time_ns())),
                )
                conn.commit()
            for _r, _fps, _clips, _notes, feat_path, _cv, _te in per_item_embs:
                feat_path.unlink(missing_ok=True)

            embedded_total += len(per_item_embs)
            if progress_cb:
                last_name = str(per_item_embs[-1][0]["preset_name"])
                progress_cb(
                    {
                        **self._progress_counts(),
                        "current_preset": f"Embedded {last_name}",
                        "log": f"Embedded batch {start + 1}..{start + len(ready)} / {len(rows)}",
                    }
                )
        return embedded_total

    def _recover_from_oom(self, progress_cb: Callable[[dict[str, Any]], None] | None, what: str) -> None:
        """Free what Python can and give the OS a moment to reclaim killed workers' memory."""
        gc.collect()
        if progress_cb:
            try:
                progress_cb({**self.get_counts(), "log": f"Low memory while {what}{_free_memory_note()}."})
            except MemoryError:
                pass
        time.sleep(_OOM_BACKOFF_SEC)
        gc.collect()

    def _embed_rendered_oom_safe(
        self,
        stop_event: threading.Event | None,
        progress_cb: Callable[[dict[str, Any]], None] | None,
    ) -> int:
        """_embed_rendered, retried once after freeing memory. Rendered artefacts survive either way."""
        try:
            return self._embed_rendered(stop_event=stop_event, progress_cb=progress_cb)
        except MemoryError:
            self._recover_from_oom(progress_cb, "embedding; retrying")
            return self._embed_rendered(stop_event=stop_event, progress_cb=progress_cb)

    def _still_pending_chunks(
        self, chunks: list[tuple[str, list[dict[str, Any]]]]
    ) -> list[tuple[str, list[dict[str, Any]]]]:
        """The items of these chunks whose DB status is still 'pending' (not rendered/failed yet)."""
        ids = [int(it["id"]) for _synth, items in chunks for it in items]
        if not ids:
            return []
        with self._connect() as conn:
            pending = {
                int(r[0])
                for r in conn.execute(
                    f"SELECT id FROM presets WHERE status = 'pending' AND id IN ({','.join('?' * len(ids))})",
                    ids,
                ).fetchall()
            }
        out: list[tuple[str, list[dict[str, Any]]]] = []
        for synth_kind, items in chunks:
            left = [it for it in items if int(it["id"]) in pending]
            if left:
                out.append((synth_kind, left))
        return out

    def _note_worker_peak(self, synth_kind: str, value: Any) -> None:
        """Remember the peak memory (bytes) of one render worker process of this synth."""
        try:
            peak = int(value or 0)
        except (TypeError, ValueError):
            return
        if peak <= 0:
            return
        with self._worker_peak_lock:
            self._worker_peaks.setdefault(synth_kind, collections.deque(maxlen=_WORKER_PEAK_WINDOW)).append(peak)

    def _worker_mem_estimate(self, synths: set[str]) -> int:
        """Bytes to budget per render worker of these synths: recent peaks + 15%, else the default.

        The 90th percentile of the recent workers (the largest while there are fewer than 10), so
        one heavy preset does not cut the worker count for the rest of the library.
        """
        out = 0
        with self._worker_peak_lock:
            for synth_kind in synths or {"serum1"}:
                peaks = sorted(self._worker_peaks.get(synth_kind, ()))
                if not peaks:
                    est = RENDER_WORKER_MEM_BYTES_BY_SYNTH.get(synth_kind, RENDER_WORKER_MEM_BYTES)
                else:
                    rank = len(peaks) if len(peaks) < 10 else -(-len(peaks) * 9 // 10)
                    est = int(peaks[rank - 1] * 1.15)
                out = max(out, est)
        return out

    def _load_worker_peaks(self) -> None:
        for synth_kind in _SYNTH_NAMES:
            try:
                saved = json.loads(self._get_meta(f"{_WORKER_PEAK_META_KEY}_{synth_kind}") or "[]")
            except Exception:
                continue
            with self._worker_peak_lock:
                if self._worker_peaks.get(synth_kind) or not isinstance(saved, list):
                    continue
            for value in saved:
                self._note_worker_peak(synth_kind, value)

    def _save_worker_peaks(self) -> None:
        with self._worker_peak_lock:
            now = {synth_kind: list(peaks) for synth_kind, peaks in self._worker_peaks.items()}
        for synth_kind, peaks in now.items():
            if peaks != self._saved_worker_peaks.get(synth_kind):
                try:
                    self._set_meta(f"{_WORKER_PEAK_META_KEY}_{synth_kind}", json.dumps(peaks))
                    self._saved_worker_peaks[synth_kind] = peaks
                except Exception:
                    pass

    def _plan_workers(self, synth_kind: str, workers: int) -> None:
        """Workers for the time-left estimate: averaged, because the free memory they are sized by
        jumps from one second to the next (a browser, the embedding)."""
        now = time.monotonic()
        before = self._planned_workers.get(synth_kind)
        if before is None:
            self._planned_workers[synth_kind] = float(workers)
        else:
            gain = 1.0 - math.exp((self._planned_t[synth_kind] - now) / 60.0)
            self._planned_workers[synth_kind] = before + gain * (workers - before)
        self._planned_t[synth_kind] = now

    def _note_render_seconds(self, synth_kind: str, seconds: float) -> None:
        if math.isfinite(seconds) and seconds > 0.0:
            self._render_sec.setdefault(synth_kind, collections.deque(maxlen=_RENDER_SEC_WINDOW)).append(seconds)

    def _load_render_seconds(self) -> None:
        for synth_kind in _SYNTH_NAMES:
            try:
                saved = json.loads(self._get_meta(f"{_RENDER_SEC_META_KEY}_{synth_kind}") or "[]")
                if not self._render_sec.get(synth_kind) and isinstance(saved, list):
                    for value in saved:
                        self._note_render_seconds(synth_kind, float(value))
            except (TypeError, ValueError):
                pass

    def _save_render_seconds(self) -> None:
        for synth_kind, values in self._render_sec.items():
            self._set_meta(f"{_RENDER_SEC_META_KEY}_{synth_kind}", json.dumps([round(v, 3) for v in values]))

    def _with_time_left(self, info: dict[str, Any]) -> dict[str, Any]:
        """Adds the time left (Setup shows it) and what it is made of (server.py keeps its own clock)."""
        if "pending" not in info or not self._planned_workers:
            return info
        work: dict[str, list[float]] = {}
        measured = True
        for synth_kind, (left, done) in dict(self._synth_counts).items():
            times = sorted(self._render_sec.get(synth_kind, ()))
            seconds = times[len(times) // 2] if times else _RENDER_SEC_DEFAULT.get(synth_kind, 5.0)
            if synth_kind in self._left_out_synths:
                left = 0  # they stay pending, but this run does not get to them
            measured = measured and (bool(times) or left == 0)
            work[synth_kind] = [left, done, round(seconds, 3), round(self._planned_workers.get(synth_kind, 1.0), 2)]
        self._eta.update(work, measured)
        return {**info, "eta_work": work, "eta_measured": measured, "eta_seconds": self._eta.eta_seconds()}

    def _get_meta(self, key: str) -> str | None:
        with self._connect() as conn:
            row = conn.execute("SELECT value FROM meta WHERE key = ?", (key,)).fetchone()
        return None if row is None else str(row["value"])

    def _set_meta(self, key: str, value: str | None) -> None:
        with self._connect() as conn:
            if value is None:
                conn.execute("DELETE FROM meta WHERE key = ?", (key,))
            else:
                conn.execute("INSERT OR REPLACE INTO meta (key, value) VALUES (?, ?)", (key, value))
            conn.commit()

    def _hub_stats_for_export(
        self,
        timbre_mat: np.ndarray,
        anchor_to_preset: list[int],
        group_ids: list[int],
        compute_full: bool,
        progress_cb: Callable[[dict[str, Any]], None] | None,
        anchor_keys: Callable[[], list[tuple[str, int]]] | None = None,
        stop_event: Any = None,
    ) -> tuple[np.ndarray, str | None]:
        """hub_mean for this export + its signature (None when it is not a full, current pass).

        Reuses the saved hub_mean.npy when nothing it depends on changed. Computes it when
        `compute_full` or the index is small; never lets a MemoryError end the export.
        """
        n_anc = int(timbre_mat.shape[0])
        zeros = np.zeros(n_anc, dtype=np.float32)
        if n_anc == 0:
            return zeros, None
        a2p = np.asarray(anchor_to_preset, dtype=np.int64)
        gids = np.asarray(group_ids, dtype=np.int64)
        sig = csls_hub_signature(timbre_mat, gids[a2p], CSLS_K)
        hub_path = self.config.index_dir / "hub_mean.npy"
        if self._get_meta(_HUB_META_KEY) == sig and hub_path.is_file():
            try:
                saved = np.load(str(hub_path)).astype(np.float32).ravel()
                if saved.size == n_anc and np.isfinite(saved).all():
                    return saved, sig
            except (OSError, ValueError, EOFError):
                pass
        if not compute_full and n_anc > _HUB_MIDRUN_MAX_ANCHORS:
            return (self._carry_hub_mean(anchor_keys()) if anchor_keys is not None else zeros), None

        # The stop signal is looked at whether or not anyone listens to the progress
        report: Callable[[int, int], None] | None = None
        show = progress_cb is not None and n_anc > _HUB_MIDRUN_MAX_ANCHORS
        if show or stop_event is not None:
            counts = self.get_counts() if show else {}
            last_pct = [-1]

            def report(done: int, total: int) -> None:
                if stop_event is not None and stop_event.is_set():
                    raise _ExportCancelled()
                if not show:
                    return
                pct = done * 100 // max(1, total)
                if pct >= last_pct[0] + 5 or done >= total:
                    last_pct[0] = pct
                    progress_cb(
                        {
                            **counts,
                            "current_preset": f"Saving the index: search statistics {pct}%",
                            "log": f"Computing search statistics for {total:,} anchors: {pct}%",
                        }
                    )

            report(0, n_anc)

        for rows in (_HUB_CHUNK_ROWS, _HUB_CHUNK_ROWS_LOW_MEM):
            try:
                return compute_csls_hub_mean(timbre_mat, a2p, gids, k=CSLS_K, chunk_size=rows, progress=report), sig
            except MemoryError:
                gc.collect()
        if progress_cb is not None:
            try:
                progress_cb({**self.get_counts(), "log": _HUB_LOW_MEMORY_NOTE})
            except MemoryError:
                pass
        print(f"[indexer] {_HUB_LOW_MEMORY_NOTE}", file=sys.stderr, flush=True)
        return zeros, None

    def _carry_hub_mean(self, keys: list[tuple[str, int]]) -> np.ndarray:
        """The search statistics on disk, carried over to the presets of this quick export.

        Unchanged presets keep their value; new ones get the average, which changes nothing for
        them. Zeros (statistics off) only while no full pass was ever finished.
        """
        zeros = np.zeros(len(keys), dtype=np.float32)
        try:
            old = np.load(str(self.config.index_dir / "hub_mean.npy")).astype(np.float32).ravel()
            if not np.any(old) or not np.isfinite(old).all():
                return zeros
            meta = json.loads((self.config.index_dir / "metadata.json").read_text(encoding="utf-8"))
            a2p, slots = meta["anchor_to_preset"], meta["anchor_slots"]
            if len(a2p) != old.size or len(slots) != old.size:
                return zeros
            paths = [str(p["preset_path"]) for p in meta["presets"]]
            known = {(paths[p], int(slot)): float(v) for p, slot, v in zip(a2p, slots, old)}
        except (OSError, ValueError, KeyError, IndexError, TypeError):
            return zeros
        avg = float(np.mean(old))
        return np.asarray([known.get(k, avg) for k in keys], dtype=np.float32)

    def export_index(
        self,
        compute_hub_stats: bool = True,
        progress_cb: Callable[[dict[str, Any]], None] | None = None,
        stop_event: Any = None,
    ) -> int:
        """Atomically export timbre.npy + fingerprints.npy + clap.npy + hub_mean.npy + metadata.json.

        compute_hub_stats=False (quick exports): the CSLS hub_mean is only computed while it is
        cheap (<= _HUB_MIDRUN_MAX_ANCHORS) or reused when unchanged; otherwise the last values are
        carried over. Raises _ExportCancelled when `stop_event` is set during the full pass.
        """
        export_mark = self._get_meta(_EXPORT_PENDING_META_KEY)
        with self._connect() as conn:
            row_ver = conn.execute("SELECT value FROM meta WHERE key = 'feature_version'").fetchone()
            if row_ver is not None and int(row_ver["value"]) != FEATURE_VERSION:
                raise RuntimeError(
                    f"Refusing to export index: database feature_version={row_ver['value']} != {FEATURE_VERSION}."
                )
            rows = conn.execute(
                """
                SELECT id, preset_path, preset_name, synth, library_name, extension, preview_wav,
                       COALESCE(preview_low_wav, '') AS preview_low_wav,
                       embedding, fingerprints, timbre_embs, file_hash, content_hash,
                       COALESCE(anchor_notes, '[]') AS anchor_notes
                FROM presets
                WHERE status = 'indexed' AND embedding IS NOT NULL AND fingerprints IS NOT NULL AND timbre_embs IS NOT NULL
                ORDER BY id ASC
                """
            ).fetchall()

        active_entries = self._active_library_entries()
        note_to_slot = {int(n): i for i, n in enumerate(ANCHOR_NOTES)}
        presets_meta: list[dict[str, Any]] = []
        anchor_to_preset: list[int] = []
        anchor_slots: list[int] = []
        fp_chunks: list[np.ndarray] = []
        fp_slots: list[list[int]] = []
        timbre_chunks: list[np.ndarray] = []
        clap_vecs: list[np.ndarray] = []
        hashes: list[tuple[str, str]] = []
        hash_updates: list[tuple[str, str, int]] = []

        for r in rows:
            preset_path_str = str(r["preset_path"])
            matched_lib = self._match_library_entry(preset_path_str, active_entries)
            if matched_lib is None:
                continue
            _lib_prefix, lib_root, lib_name, lib_is_dir = matched_lib
            if lib_is_dir and not os.path.isfile(preset_path_str):
                # Preset file was deleted inside an accessible library folder
                continue
            fps = np.frombuffer(r["fingerprints"], dtype=np.float16)
            t_embs = np.frombuffer(r["timbre_embs"], dtype=np.float16)
            clap = np.frombuffer(r["embedding"], dtype=np.float32)
            if (
                fps.size == 0
                or fps.size % FEATURE_DIM != 0
                or t_embs.size % TIMBRE_DIM != 0
                or clap.size == 0
            ):
                continue
            fps = fps.reshape(-1, FEATURE_DIM)
            t_embs = t_embs.reshape(-1, TIMBRE_DIM)
            if fps.shape[0] != t_embs.shape[0]:
                continue
            synth_str = str(r["synth"])
            file_hash = str(r["file_hash"] or "")
            content_hash = str(r["content_hash"] or "")
            if not file_hash or not content_hash:
                file_hash, content_hash = compute_preset_hashes(Path(preset_path_str), synth_str)
                if file_hash or content_hash:
                    hash_updates.append((file_hash, content_hash, int(r["id"])))

            try:
                rel_path = Path(os.path.relpath(preset_path_str, str(lib_root))).as_posix()
            except ValueError:
                rel_path = Path(preset_path_str).name

            n_anc = int(fps.shape[0])
            stored_notes: list[int] = []
            try:
                raw_notes = json.loads(str(r["anchor_notes"] or "[]"))
                if isinstance(raw_notes, list):
                    stored_notes = [int(n) for n in raw_notes]
            except Exception:
                stored_notes = []
            if len(stored_notes) == n_anc and all(n in note_to_slot for n in stored_notes):
                preset_slots = [note_to_slot[n] for n in stored_notes]
            elif n_anc == len(ANCHOR_NOTES):
                preset_slots = list(range(len(ANCHOR_NOTES)))
            else:
                preset_slots = [-1] * n_anc

            preset_idx = len(presets_meta)
            presets_meta.append(
                {
                    "preset_path": preset_path_str,
                    "rel_path": rel_path,
                    "preset_name": str(r["preset_name"]),
                    "synth": synth_str,
                    "library_name": lib_name,
                    "extension": str(r["extension"]),
                    "preview_wav": str(r["preview_wav"]),
                    "preview_low_wav": str(r["preview_low_wav"] or ""),
                }
            )
            hashes.append((file_hash, content_hash))
            fp_chunks.append(fps)
            fp_slots.append(preset_slots)
            timbre_chunks.append(t_embs)
            clap_vecs.append(clap)
            anchor_to_preset.extend([preset_idx] * n_anc)
            anchor_slots.extend(preset_slots)

        if hash_updates:
            with self._connect() as conn:
                conn.executemany(
                    "UPDATE presets SET file_hash = ?, content_hash = ? WHERE id = ?",
                    hash_updates,
                )
                conn.commit()

        group_ids, duplicate_groups = group_duplicates(
            hashes,
            fp_chunks,
            expected_anchors=len(ANCHOR_NOTES),
            fp_slots=fp_slots,
            reduced_slots=tuple(note_to_slot[n] for n in RENDER_NOTES),
        )
        for item, gid in zip(presets_meta, group_ids):
            item["group_id"] = int(gid)

        fp_mat = np.concatenate(fp_chunks, axis=0) if fp_chunks else np.zeros((0, FEATURE_DIM), dtype=np.float16)
        timbre_mat = (
            np.concatenate(timbre_chunks, axis=0) if timbre_chunks else np.zeros((0, TIMBRE_DIM), dtype=np.float16)
        )
        clap_mat = np.vstack(clap_vecs).astype(np.float32) if clap_vecs else np.zeros((0, 512), dtype=np.float32)
        hub_mean, hub_sig = self._hub_stats_for_export(
            timbre_mat,
            anchor_to_preset,
            list(group_ids),
            compute_hub_stats,
            progress_cb,
            anchor_keys=lambda: [
                (presets_meta[p]["preset_path"], int(slot)) for p, slot in zip(anchor_to_preset, anchor_slots)
            ],
            stop_event=stop_event,
        )
        # The signature names the hub_mean.npy on disk: drop it before the files change and set it
        # only after they are in place, so a crash in between just means one more recompute.
        if hub_sig is None or self._get_meta(_HUB_META_KEY) != hub_sig:
            self._set_meta(_HUB_META_KEY, None)
        idx = self.config.index_dir
        tmp_suffix = f".{os.getpid()}.{threading.get_ident()}.tmp"
        tmp_paths: list[tuple[Path, Path]] = []
        try:
            for name, arr in (
                ("timbre.npy", timbre_mat),
                ("fingerprints.npy", fp_mat),
                ("clap.npy", clap_mat),
                ("hub_mean.npy", hub_mean),
            ):
                tmp_file = idx / f"{name}{tmp_suffix}"
                tmp_paths.append((tmp_file, idx / name))
                with open(tmp_file, "wb") as f:
                    np.save(f, arr)
            meta_payload = {
                "feature_version": FEATURE_VERSION,
                "timbre_dim": TIMBRE_DIM,
                "csls_k": CSLS_K,
                "presets": presets_meta,
                "anchor_to_preset": anchor_to_preset,
                "anchor_slots": anchor_slots,
                "duplicate_groups": duplicate_groups,
            }
            meta_tmp = idx / f"metadata.json{tmp_suffix}"
            tmp_paths.append((meta_tmp, idx / "metadata.json"))
            meta_tmp.write_text(json.dumps(meta_payload, separators=(",", ":")), encoding="utf-8")

            # metadata.json last: the search engine reloads when it changes
            for src_tmp, dst_final in tmp_paths:
                atomic_replace(src_tmp, dst_final)
        except BaseException:
            for src_tmp, _dst in tmp_paths:
                src_tmp.unlink(missing_ok=True)
            raise
        if hub_sig is not None:
            self._set_meta(_HUB_META_KEY, hub_sig)
        if export_mark is not None:
            with self._connect() as conn:  # unless more presets were embedded meanwhile
                conn.execute(
                    "DELETE FROM meta WHERE key = ? AND value = ?", (_EXPORT_PENDING_META_KEY, export_mark)
                )
        (idx / "embeddings.npy").unlink(missing_ok=True)  # pre-v2 index file
        return len(presets_meta)

    # ------------------------------------------------------------------ render queue

    def _synth_available(self, synth_kind: str) -> bool:
        plugin = self._plugin_for_synth(synth_kind)
        return plugin is not None and plugin.exists()

    def _build_queue(
        self,
        skip_ids: set[int],
        limit: int | None,
        progress_cb: Callable[[dict[str, Any]], None] | None,
    ) -> "collections.deque[tuple[str, list[dict[str, Any]]]]":
        """Chunks of every pending preset in an enabled library whose synth is installed."""
        prefixes = self._active_library_prefixes()
        with self._connect() as conn:
            rows = conn.execute(
                "SELECT id, preset_path, synth FROM presets WHERE status = 'pending' ORDER BY synth ASC, id ASC"
            ).fetchall()
        by_synth: dict[str, list[dict[str, Any]]] = {"serum1": [], "serum2": []}
        for r in rows:
            if int(r["id"]) in skip_ids or not self._in_library_prefixes(str(r["preset_path"]), prefixes):
                continue
            p_path = Path(str(r["preset_path"]))
            by_synth.setdefault(str(r["synth"]), []).append(
                {
                    "id": int(r["id"]),
                    "preset_path": str(r["preset_path"]),
                    "output_wav": str(_preview_path_for(self.config.cache_dir, p_path)),
                    "output_low_wav": str(_preview_low_path_for(self.config.cache_dir, p_path)),
                }
            )
        # A synth that is not installed is one log line per run, not one failed preset per file
        for synth_kind, items in by_synth.items():
            if items and not self._synth_available(synth_kind):
                name = _SYNTH_NAMES.get(synth_kind, synth_kind)
                if progress_cb:
                    progress_cb(
                        {**self.get_counts(), "log": f"Skipped: {len(items)} {name} presets, {name} not installed."}
                    )
                items.clear()
        left = int(limit) if limit is not None and limit > 0 else None
        size = max(1, int(self.config.batch_size_per_worker))
        queue: collections.deque[tuple[str, list[dict[str, Any]]]] = collections.deque()
        for synth_kind, items in by_synth.items():
            if left is not None:
                items = items[:left]
                left -= len(items)
            queue.extend((synth_kind, items[s : s + size]) for s in range(0, len(items), size))
        return queue

    def _requeue_missing_plugin_failures(self) -> None:
        """Older versions failed every preset of a synth that was not installed."""
        with self._connect() as conn:
            conn.execute(
                "UPDATE presets SET status = 'pending', error = '' "
                "WHERE status = 'failed' AND error LIKE 'Plugin not configured or missing%'"
            )
            conn.commit()

    def _config_signature(self) -> tuple[Any, ...]:
        cfg = self.config
        libs = tuple((lib.name, norm_path_key(str(lib.path)), bool(lib.enabled)) for lib in cfg.preset_libraries)
        return (libs, str(cfg.serum1_plugin_path or ""), str(cfg.serum2_plugin_path or ""))

    def _follow_config(self) -> bool:
        """Take over folders and plugin paths changed in config.json while this run is going.

        True when they changed. An unreadable file keeps the current ones, never "no folders".
        """
        path = self.follow_config_path
        if path is None:
            return False
        try:
            st = path.stat()
            stamp = (st.st_mtime_ns, st.st_size)
            if stamp == self._followed_stamp:
                return False
            if not isinstance(json.loads(path.read_text(encoding="utf-8-sig")), dict):
                return False
            fresh = load_config(path)
        except (OSError, ValueError):
            return False
        first = self._followed_stamp is None
        self._followed_stamp = stamp
        before = self._config_signature()
        self.config = dataclasses.replace(
            self.config,
            preset_libraries=fresh.preset_libraries,
            serum1_plugin_path=fresh.serum1_plugin_path,
            serum2_plugin_path=fresh.serum2_plugin_path,
            render_workers=fresh.render_workers,
        )
        return not first and self._config_signature() != before

    def _live_worker_bytes(self) -> int:
        """RAM the running workers hold now (each at most its estimate): it is theirs to plan with."""
        if sys.platform == "darwin":
            return 0  # the free memory there is a fixed half of RAM, whatever the workers take
        with self._worker_peak_lock:
            live = list(self._live_workers.values())
        return sum(min(process_memory_bytes(pid), self._worker_mem_estimate({synth})) for synth, pid in live)

    def _load_worker_limits(self, speed: str) -> dict[str, int]:
        """Workers a synth could run at once on this PC at this speed (after 0xC0000035)."""
        out: dict[str, int] = {}
        for synth_kind in _SYNTH_NAMES:
            try:
                raw = json.loads(self._get_meta(f"{_WORKER_LIMIT_META_KEY}_{synth_kind}") or "{}")
                if int(raw.get(speed, 0)) >= 2:
                    out[synth_kind] = int(raw[speed])
            except (TypeError, ValueError, AttributeError):
                pass
        return out

    def _save_worker_limit(self, synth_kind: str, speed: str, limit: int) -> None:
        if limit < 2:
            return  # one bad preset must not pin every later run to one worker
        key = f"{_WORKER_LIMIT_META_KEY}_{synth_kind}"
        try:
            raw = json.loads(self._get_meta(key) or "{}")
        except ValueError:
            raw = {}
        raw = raw if isinstance(raw, dict) else {}
        raw[speed] = int(limit)
        self._set_meta(key, json.dumps(raw))

    def _embed_and_publish(
        self,
        state: _RunState,
        stop_event: Any,
        progress_cb: Callable[[dict[str, Any]], None] | None,
    ) -> None:
        """Background step beside the render workers: embed what is rendered, export now and then."""
        if self._embed_rendered_oom_safe(stop_event, progress_cb) > 0:
            state.dirty = True
        if not state.dirty or (stop_event is not None and stop_event.is_set()):
            return
        missing = not (self.config.index_dir / "metadata.json").is_file()
        if not missing and time.monotonic() - state.last_export_t < state.export_interval:
            return
        t0 = time.monotonic()
        try:
            self.export_index(compute_hub_stats=False)
            state.dirty = False
        except MemoryError:
            gc.collect()  # the presets are in the DB; a later export publishes them
        state.last_export_t = time.monotonic()
        # A big index takes seconds to write and to load again: at most ~10 % of the time
        state.export_interval = min(
            _MID_RUN_EXPORT_MAX_SEC, max(_MID_RUN_EXPORT_INTERVAL_SEC, 10.0 * (state.last_export_t - t0))
        )

    def _render_all(
        self,
        state: _RunState,
        limit: int | None,
        stop_event: threading.Event | None,
        progress_cb: Callable[[dict[str, Any]], None] | None,
    ) -> None:
        """Render every pending preset with a continuous pool of workers.

        A finished chunk is replaced at once: no worker waits for the slowest chunk, the embedding
        or the index export, which run in a background thread. Before every start the speed, the
        folders and the memory budget are read again.
        """
        abort = _LinkedStop(stop_event)
        queue = self._build_queue(set(), limit, progress_cb)
        running: dict[Future[None], _Chunk] = {}
        embed_fut: Future[None] | None = None
        last_embed_t = time.monotonic()
        rendered_since_embed = 0
        worker_cap = 1 << 16  # lowered only after an out-of-memory error
        cap_wave = 0  # chunks started before the last cut do not cut again
        consecutive_oom = 0
        limits: dict[str, int] = {}
        limit_wave: dict[str, int] = {}
        start_failures: dict[str, int] = {}
        logged: tuple[str | None, int] = (None, 0)
        logged_t = 0.0
        force_log = False
        self._load_worker_peaks()
        self._load_render_seconds()
        seconds_saved_t = time.monotonic()

        def lower_cap(chunk_workers: int, what: str) -> None:
            nonlocal worker_cap, cap_wave, force_log
            worker_cap = max(1, chunk_workers // 2)
            cap_wave += 1
            force_log = True
            self._recover_from_oom(progress_cb, f"{what} with {chunk_workers} workers; retrying with {worker_cap}")

        pool = ThreadPoolExecutor(max_workers=256, thread_name_prefix="SerumFinderRender")
        embed_pool = ThreadPoolExecutor(max_workers=1, thread_name_prefix="SerumFinderEmbed")
        try:
            while True:
                stopping = abort.is_set()
                if not stopping and self._follow_config():
                    if progress_cb:
                        progress_cb({**self.get_counts(), "log": "Folders or plugins changed: updating the queue."})
                    self.scan_libraries()
                    state.dirty = True
                    start_failures.clear()
                    self._left_out_synths.clear()
                    busy = {int(it["id"]) for c in running.values() for it in c.items}
                    queue = self._build_queue(busy, None if limit is None else sum(len(i) for _s, i in queue), progress_cb)

                if embed_fut is not None and embed_fut.done():
                    done_fut, embed_fut = embed_fut, None
                    last_embed_t = time.monotonic()
                    try:
                        done_fut.result()
                    except MemoryError:
                        consecutive_oom += 1
                        if consecutive_oom > _MAX_OOM_RETRIES:
                            raise
                        # Rendered rows stay 'rendered' and are embedded by the next pass
                        lower_cap(max(1, logged[1]), "embedding")
                        rendered_since_embed = max(rendered_since_embed, 1)

                if not stopping and embed_fut is None and rendered_since_embed > 0 and (
                    rendered_since_embed >= _EMBED_MIN_PRESETS
                    or time.monotonic() - last_embed_t >= _EMBED_MAX_WAIT_SEC
                ):
                    rendered_since_embed = 0
                    embed_fut = embed_pool.submit(self._embed_and_publish, state, abort, progress_cb)

                if queue and not stopping:
                    speed = read_indexing_speed()
                    if speed != logged[0]:
                        worker_cap = 1 << 16  # a new choice starts without the old out-of-memory cap
                        limits = self._load_worker_limits(speed)
                    synth = queue[0][0]
                    # Sized by the synths that run next to each other, not by what comes much later
                    per_worker = self._worker_mem_estimate({synth} | {c.synth for c in running.values()})
                    budget = self.config.render_budget(
                        speed=speed, worker_bytes=per_worker, extra_available_bytes=self._live_worker_bytes()
                    )
                    workers = max(1, min(worker_cap, budget.workers, limits.get(synth, 1 << 16)))
                    self._plan_workers(synth, workers)
                    for other in {c[0] for c in queue} - {synth}:
                        plan = self.config.render_budget(
                            speed=speed,
                            worker_bytes=self._worker_mem_estimate({other}),
                            extra_available_bytes=self._live_worker_bytes(),
                        )
                        self._plan_workers(other, max(1, min(worker_cap, plan.workers, limits.get(other, 1 << 16))))
                    now = time.monotonic()
                    if speed != logged[0] or force_log or (
                        workers != logged[1] and now - logged_t >= _WORKERS_LOG_INTERVAL_SEC
                    ):
                        if progress_cb:
                            note = ""
                            if limits.get(synth, 1 << 16) <= workers < min(worker_cap, budget.workers):
                                note = f" ({_SYNTH_NAMES[synth]} fails with more at once on this PC)"
                            progress_cb(
                                {
                                    **self.get_counts(),
                                    "speed": speed,
                                    "workers": workers,
                                    "log": f"{budget.describe(workers)}{note}{_free_memory_note()}...",
                                }
                            )
                        logged, logged_t, force_log = (speed, workers), now, False
                    backlog_full = embed_fut is not None and self._rendered_backlog() >= _MAX_RENDERED_BACKLOG
                    while queue and queue[0][0] == synth and len(running) < workers and not backlog_full:
                        _synth, items = queue.popleft()
                        chunk = _Chunk(synth, items, workers, cap_wave, limit_wave.get(synth, 0))
                        self._running_workers = len(running) + 1
                        running[pool.submit(self._run_render_batch, synth, items, abort, progress_cb)] = chunk

                if not running and (stopping or not queue):
                    if embed_fut is None:
                        break
                    wait([embed_fut])
                    continue

                waiting: list[Future[None]] = list(running)
                if embed_fut is not None:
                    waiting.append(embed_fut)
                wait(waiting, timeout=1.0, return_when=FIRST_COMPLETED)

                for fut in [f for f in running if f.done()]:
                    chunk = running.pop(fut)
                    self._running_workers = max(1, len(running))
                    rendered_since_embed += len(chunk.items)
                    synth = chunk.synth
                    name = _SYNTH_NAMES.get(synth, synth)
                    try:
                        fut.result()
                    except MemoryError:
                        if chunk.cap_wave == cap_wave:
                            consecutive_oom += 1
                            if chunk.workers <= 1 and consecutive_oom > _MAX_OOM_RETRIES:
                                raise
                            lower_cap(chunk.workers, "rendering")
                    except _TooManyWorkersError as exc:
                        if chunk.limit_wave == limit_wave.get(synth, 0):
                            new_limit = max(1, chunk.workers // 2)
                            limits[synth] = new_limit
                            limit_wave[synth] = chunk.limit_wave + 1
                            self._save_worker_limit(synth, str(logged[0]), new_limit)
                            force_log = True
                            if progress_cb:
                                progress_cb(
                                    {
                                        **self.get_counts(),
                                        "log": (
                                            f"{name} could not run {chunk.workers} workers at once on this PC "
                                            f"({exc}); retrying with {new_limit}. No preset was marked failed for it."
                                        ),
                                    }
                                )
                    except _HostStartError as exc:
                        start_failures[synth] = start_failures.get(synth, 0) + 1
                        allowed = 10 if synth in self._started_synths else 3
                        if start_failures[synth] > allowed:
                            continue  # already left out
                        if start_failures[synth] == allowed:
                            left = sum(len(i) for s, i in queue if s == synth) + len(chunk.items)
                            queue = collections.deque(c for c in queue if c[0] != synth)
                            self._left_out_synths.add(synth)
                            if progress_cb:
                                progress_cb(
                                    {
                                        **self.get_counts(),
                                        "log": f"{name} does not start ({exc}): left out of this run, "
                                        f"{left} presets stay pending.",
                                    }
                                )
                            continue
                    else:
                        start_failures[synth] = 0
                        if not stopping and (
                            len(chunk.items) >= int(self.config.batch_size_per_worker) or synth not in self._render_sec
                        ):
                            self._note_render_seconds(synth, (time.monotonic() - chunk.started) / len(chunk.items))
                        if chunk.cap_wave == cap_wave:
                            consecutive_oom = 0
                        continue
                    # Put back whatever this chunk did not get to, so nothing is skipped in this run
                    queue.extendleft(reversed(self._still_pending_chunks([(synth, chunk.items)])))
                self._save_worker_peaks()
                if time.monotonic() - seconds_saved_t > 30.0:
                    self._save_render_seconds()
                    seconds_saved_t = time.monotonic()
        except BaseException:
            abort.set()  # the workers stop within half a second; their presets stay pending
            raise
        finally:
            pool.shutdown(wait=True)
            embed_pool.shutdown(wait=True)
            self._running_workers = 1
            self._save_render_seconds()

    def _rendered_backlog(self) -> int:
        with self._connect() as conn:
            return int(conn.execute("SELECT COUNT(*) FROM presets WHERE status = 'rendered'").fetchone()[0])

    def _defer_preset(self, row_id: int, reason: str) -> None:
        """The PC may have been too busy: failed for now, tried once more alone at the end of a run.

        Written to the DB, not only remembered: runs are often stopped before their end.
        """
        self._update_row(row_id, "failed", error=f"{_RETRY_ALONE_ERROR_PREFIX}{reason}")

    def _render_deferred_alone(
        self,
        stop_event: threading.Event | None,
        progress_cb: Callable[[dict[str, Any]], None] | None,
    ) -> None:
        """Render the presets that failed beside other workers once more, one at a time."""
        with self._connect() as conn:
            rows = conn.execute(
                "SELECT id, preset_path, synth, error FROM presets WHERE status = 'failed' AND error LIKE ? ORDER BY id",
                (f"{_RETRY_ALONE_ERROR_PREFIX}%",),
            ).fetchall()
        prefixes = self._active_library_prefixes()
        rows = [
            r
            for r in rows
            if self._in_library_prefixes(str(r["preset_path"]), prefixes) and self._synth_available(str(r["synth"]))
        ]
        if not rows:
            return
        if progress_cb:
            progress_cb({**self.get_counts(), "log": f"Rendering {len(rows)} presets again, one at a time..."})
        self._running_workers = 1
        for r in rows:
            if stop_event is not None and stop_event.is_set():
                return
            rid, p_path = int(r["id"]), Path(str(r["preset_path"]))
            self._update_row(rid, "pending")
            item = {
                "id": rid,
                "preset_path": str(r["preset_path"]),
                "output_wav": str(_preview_path_for(self.config.cache_dir, p_path)),
                "output_low_wav": str(_preview_low_path_for(self.config.cache_dir, p_path)),
            }
            try:
                self._run_render_batch(str(r["synth"]), [item], stop_event, progress_cb)
            except (MemoryError, _HostStartError):
                gc.collect()
            finally:
                if self._still_pending_chunks([(str(r["synth"]), [item])]):
                    self._update_row(rid, "failed", error=str(r["error"]))  # not decided: next run tries again

    def run(
        self,
        limit: int | None = None,
        retry_failed: bool = False,
        keep_existing_wav: bool = False,
        stop_event: threading.Event | None = None,
        progress_cb: Callable[[dict[str, Any]], None] | None = None,
    ) -> dict[str, int]:
        """Scan libraries, render pending presets in isolated workers, embed, and export the index."""
        self._crashed_preset_ids.clear()
        self._started_synths.clear()
        self._left_out_synths.clear()
        self._planned_workers.clear()
        self._eta = IndexEta()
        if progress_cb is not None:
            report = progress_cb
            eta_lock = threading.Lock()  # render threads and the embedding report at the same time

            def progress_cb(info: dict[str, Any]) -> None:
                with eta_lock:
                    info = self._with_time_left(info)
                report(info)

        self._follow_config()
        migrated = self._ensure_feature_version(progress_cb=progress_cb)
        added = self.scan_libraries()
        scan_stats = dict(self._last_scan_stats)
        self._requeue_missing_plugin_failures()
        if retry_failed:
            self.reset_failed_to_pending()

        if progress_cb:
            extras: list[str] = [f"+{added} new"]
            if scan_stats["modified"]:
                extras.append(f"~{scan_stats['modified']} modified")
            if scan_stats["removed"]:
                extras.append(f"-{scan_stats['removed']} removed")
            if scan_stats["renamed"]:
                extras.append(f"{scan_stats['renamed']} renamed")
            progress_cb({**self.get_counts(), "log": f"Library scan complete ({', '.join(extras)})."})

        def stopped() -> bool:
            return stop_event is not None and stop_event.is_set()

        state = _RunState(
            dirty=bool(migrated or scan_stats["modified"] or scan_stats["removed"] or scan_stats["renamed"])
            or self._get_meta(_EXPORT_PENDING_META_KEY) is not None,
            last_export_t=time.monotonic(),
        )

        # Embed any leftover rendered rows from an interrupted run first so rows with
        # missing/corrupt .npz artefacts are reset to 'pending' and rendered in this same run.
        if not stopped() and self._embed_rendered_oom_safe(stop_event, progress_cb) > 0:
            state.dirty = True

        self._delete_stale_wav_in_run = not keep_existing_wav
        try:
            self._render_all(state, limit, stop_event, progress_cb)
            if not stopped():
                self._render_deferred_alone(stop_event, progress_cb)
        finally:
            self._delete_stale_wav_in_run = True

        if not stopped() and self._embed_rendered_oom_safe(stop_event, progress_cb) > 0:
            state.dirty = True

        def index_missing() -> bool:
            return not all(
                (self.config.index_dir / fname).is_file()
                for fname in ("timbre.npy", "fingerprints.npy", "clap.npy", "hub_mean.npy", "metadata.json")
            )

        # First make the presets findable, then work out the search statistics (minutes for a big
        # library): a pause or a crash during them loses nothing.
        exported: int | None = None
        if state.dirty or index_missing():
            if progress_cb:
                progress_cb({**self.get_counts(), "current_preset": "Saving the index...", "log": "Saving the index..."})
            exported = self.export_index(compute_hub_stats=False)
        if not stopped():
            try:
                exported = self.export_index(compute_hub_stats=True, progress_cb=progress_cb, stop_event=stop_event)
            except _ExportCancelled:
                pass
        counts = self.get_counts()
        if progress_cb:
            log = "Indexing stopped." if exported is None else f"Index saved ({exported} presets ready)."
            progress_cb({**counts, "current_preset": "", "log": log})
        return counts


class IndexLock:
    """One indexer per index: Setup and the plugin's backend each start their own process.

    The backend also takes it for its own quick exports (server.py): two processes replacing the
    index files at once would leave a mix of both.
    """

    def __init__(self, index_dir: Path) -> None:
        self.path = index_dir / "indexer.lock"
        self._fh: Any = None

    def acquire(self, wait_sec: float = 0.0) -> bool:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        deadline = time.monotonic() + wait_sec
        while True:
            fh = open(self.path, "a+b")
            try:
                if sys.platform == "win32":
                    import msvcrt

                    fh.seek(0)
                    msvcrt.locking(fh.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl

                    fcntl.flock(fh.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                self._fh = fh  # released by the OS when this process ends, however it ends
                return True
            except OSError:
                fh.close()
            if time.monotonic() >= deadline:
                return False
            time.sleep(0.5)

    def release(self) -> None:
        if self._fh is not None:
            self._fh.close()
            self._fh = None


def _watch_stop_file(path: Path, stop_event: threading.Event) -> None:
    def _poll() -> None:
        while not stop_event.is_set():
            if path.exists():
                stop_event.set()
                return
            time.sleep(0.3)

    threading.Thread(target=_poll, daemon=True).start()


def main() -> int:
    # Embedding and exports run in this process too (render workers lower themselves)
    lower_process_priority()
    parser = argparse.ArgumentParser(description="Batch index Serum 1 & Serum 2 presets.")
    parser.add_argument("--limit", type=int, default=None, help="Max pending presets to render in this run.")
    parser.add_argument("--retry-failed", action="store_true", help="Retry previously failed presets.")
    parser.add_argument(
        "--export-only",
        action="store_true",
        help="Re-export index files (fingerprints/clap/metadata + duplicate groups) without rendering.",
    )
    parser.add_argument(
        "--keep-existing-wav",
        action="store_true",
        help="Keep legacy .wav previews when writing new .mp3 previews (used for staging builds).",
    )
    parser.add_argument(
        "--json-progress",
        action="store_true",
        help="Print one JSON object per progress update (used by SerumFinderSetup.exe).",
    )
    parser.add_argument(
        "--stop-file",
        type=Path,
        default=None,
        help="Started by server.py: stop cleanly once this file exists, and end with the server.",
    )
    args = parser.parse_args()

    stop_event = threading.Event()
    if args.stop_file is not None:
        from src.render_worker import _exit_when_parent_dies

        _exit_when_parent_dies()
        _watch_stop_file(args.stop_file, stop_event)

    cfg = load_config()
    index_lock = IndexLock(cfg.index_dir)
    # The backend holds it for a quick export: ~7 s for 15k presets, more on a slow PC
    if not args.export_only and not index_lock.acquire(wait_sec=30.0):
        msg = "Another indexing run is already using this index (the plugin or Setup). Stop it first."
        print(json.dumps({"log": msg}, ensure_ascii=True) if args.json_progress else msg, flush=True)
        print(msg, file=sys.stderr, flush=True)
        return 1
    indexer = PresetIndexer(config=cfg)
    indexer.follow_config_path = DEFAULT_CONFIG_PATH
    if args.export_only:
        exported = indexer.export_index(
            progress_cb=lambda info: print(str(info.get("log", "")), flush=True) if info.get("log") else None
        )
        meta = json.loads((cfg.index_dir / "metadata.json").read_text(encoding="utf-8"))
        dup_groups = len(meta.get("duplicate_groups", []))
        print(f"Exported {exported} presets ({dup_groups} duplicate groups).")
        return 0
    lock = threading.Lock()

    def _print_progress(info: dict[str, Any]) -> None:
        with lock:
            if args.json_progress:
                payload = {
                    k: info.get(k)
                    for k in ("total", "pending", "rendered", "indexed", "failed", "current_preset", "log", "speed", "workers",
                              "eta_seconds", "eta_work", "eta_measured")
                    if k in info
                }
                print(json.dumps(payload, ensure_ascii=True), flush=True)
            elif info.get("log"):
                line = str(info["log"])
                enc = sys.stdout.encoding or "utf-8"
                print(line.encode(enc, errors="replace").decode(enc, errors="replace"), flush=True)

    try:
        counts = indexer.run(
            limit=args.limit,
            retry_failed=args.retry_failed,
            keep_existing_wav=args.keep_existing_wav,
            stop_event=stop_event,
            progress_cb=_print_progress,
        )
    except MemoryError:
        gc.collect()
        print(_OUT_OF_MEMORY_HELP, file=sys.stderr, flush=True)
        if args.json_progress:
            print(json.dumps({"log": _OUT_OF_MEMORY_HELP}, ensure_ascii=True), flush=True)
        return 1
    except Exception as exc:
        import traceback

        traceback.print_exc(file=sys.stderr)
        if args.json_progress:
            print(json.dumps({"log": f"Error ({type(exc).__name__}): {exc}"}, ensure_ascii=True), flush=True)
        return 1
    if args.json_progress:
        print(json.dumps({**counts, "done": True}), flush=True)
    else:
        print(f"Summary: {counts}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
