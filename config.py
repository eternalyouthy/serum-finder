"""Application configuration loader, saver, and standard-path auto-detector."""

from __future__ import annotations

import errno
import json
import os
import shutil
import sys
import time
import unicodedata
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from dotenv import load_dotenv

PROJECT_ROOT = Path(__file__).resolve().parent
DEFAULT_CONFIG_PATH = PROJECT_ROOT / "config.json"

# A source checkout (it has the plugin sources; an installed copy never does) runs its own backend
# next to an installed one: its own port and runtime files (backend.json, startup.json,
# server.log in a "dev" subfolder), so an installed plugin never talks to it or its index.
IS_SOURCE_CHECKOUT = (PROJECT_ROOT / "plugin" / "CMakeLists.txt").is_file()
INSTALLED_BACKEND_PORT = 8765
DEV_BACKEND_PORT = 8766

# Peak RAM of one render worker (Python + librosa/scipy + DawDreamer + a loaded Serum 1/2 instance)
# before the indexer has measured a real one, and the least to leave free for the OS, the DAW and
# the indexer's own CLAP/timbre models. Workers report their real peak (src/render_worker.py) and
# the indexer sizes the next rounds by that.
# Measured on Windows 11 (10 presets per worker, peak of working set / commit): Serum 1 ~0.76 GB,
# Serum 2 up to ~2.4 GB (presets with large samples). The old flat 0.9 GB made 8 Serum 2 workers
# fill a 32 GB PC.
RENDER_WORKER_MEM_BYTES = 900 * 1024 * 1024
RENDER_WORKER_MEM_BYTES_BY_SYNTH = {"serum1": 900 * 1024 * 1024, "serum2": 2560 * 1024 * 1024}
RENDER_MEM_HEADROOM_BYTES = 1536 * 1024 * 1024
_GB = 1024**3

# Indexing speed chosen in Setup (config.json "indexing_speed"), re-read by the indexer every round
# so it can be changed while indexing runs. Keep the formulas in sync with Setup's info text
# (plugin/Installer/Main.cpp, IndexSpeed).
#   max  - the PC is left to indexing: threads - 1 workers, keeps max(1.5 GB, 5% of RAM) free.
#   high - default: threads - max(2, threads / 8) workers, keeps 15% of RAM (3..6 GB) free,
#          enough for a browser / video next to it.
#   half - half the threads, takes at most half of the RAM that is free (at least 3 GB stay free).
INDEXING_SPEEDS = ("max", "high", "half")
DEFAULT_INDEXING_SPEED = "high"


def total_memory_bytes() -> int | None:
    """Physical RAM of this machine, or None if it cannot be determined."""
    try:
        if sys.platform == "win32":
            st = _win_memory_status()
            return int(st.ullTotalPhys) if st is not None else None
        if hasattr(os, "sysconf") and "SC_PHYS_PAGES" in os.sysconf_names:
            return int(os.sysconf("SC_PHYS_PAGES")) * int(os.sysconf("SC_PAGE_SIZE"))
    except Exception:
        return None
    return None


def cpu_threads() -> int:
    return max(1, int(os.cpu_count() or 2))


def normalize_indexing_speed(value: Any) -> str:
    v = str(value or "").strip().lower()
    return v if v in INDEXING_SPEEDS else DEFAULT_INDEXING_SPEED


def read_indexing_speed(config_path: Path | None = None) -> str:
    """The speed currently set in config.json (Setup may change it while indexing runs)."""
    try:
        raw = json.loads((config_path or DEFAULT_CONFIG_PATH).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError, UnicodeDecodeError):
        return DEFAULT_INDEXING_SPEED
    return normalize_indexing_speed(raw.get("indexing_speed") if isinstance(raw, dict) else None)


def write_indexing_speed(speed: str, config_path: Path | None = None) -> str:
    """Store the speed in config.json, keeping every other key; the indexer picks it up before its
    next batch. A hand-set "render_workers" (the old way to go faster) would override the CPU part
    of every speed, so the user's choice replaces it (Setup does the same)."""
    speed = normalize_indexing_speed(speed)
    target = config_path or DEFAULT_CONFIG_PATH
    raw: Any = {}
    if target.exists():
        # Unreadable right now: never replace the user's config with a stub
        raw = json.loads(target.read_text(encoding="utf-8-sig"))
        if not isinstance(raw, dict):
            raise ValueError(f"{target} is not a JSON object")
    raw["indexing_speed"] = speed
    raw.pop("render_workers", None)
    tmp = target.with_name(target.name + ".tmp")
    tmp.write_text(json.dumps(raw, indent=2), encoding="utf-8")
    atomic_replace(tmp, target)
    return speed


def cpu_workers_for_speed(speed: str, threads: int) -> int:
    speed = normalize_indexing_speed(speed)
    if speed == "max":
        return max(1, threads - 1)
    if speed == "half":
        return max(1, threads // 2)
    return max(1, threads - max(2, (threads + 4) // 8))  # threads / 8 rounded half up, as in Setup


def keep_free_bytes_for_speed(speed: str, total_bytes: int | None, avail_bytes: int) -> int:
    """RAM that must stay free for everything else while indexing in this mode."""
    speed = normalize_indexing_speed(speed)
    total = int(total_bytes or 0)
    if speed == "max":
        return max(RENDER_MEM_HEADROOM_BYTES, int(total * 0.05))
    high = min(6 * _GB, max(3 * _GB, int(total * 0.15)))
    if speed == "half":
        return max(high, int(avail_bytes) // 2)
    return high


@dataclass(frozen=True)
class RenderBudget:
    speed: str
    workers: int
    by_cpu: int
    by_memory: int | None  # None: free memory unknown
    keep_free_bytes: int | None
    worker_bytes: int

    def describe(self, workers: int | None = None) -> str:
        """Log line; `workers` = the count really used if something lowered it (out of memory)."""
        names = {"max": "Maximum", "high": "Almost maximum", "half": "Half"}
        used = self.workers if workers is None else workers
        text = f"{names.get(self.speed, self.speed)} speed: {used} parallel workers"
        if used < self.workers:
            text += " (lowered after running out of memory)"
        elif self.by_memory is not None and self.by_memory < self.by_cpu:
            text += f" (limited by RAM, {self.worker_bytes / _GB:.1f} GB each)"
        if self.keep_free_bytes is not None:
            text += f", keeping {self.keep_free_bytes / _GB:.1f} GB RAM free"
        return text


def plan_render_workers(
    speed: str,
    *,
    threads: int | None = None,
    total_bytes: int | None = None,
    avail_bytes: int | None = None,
    worker_bytes: int | None = None,
    override_workers: int = 0,
) -> RenderBudget:
    """Workers for one render round: min(CPU budget, RAM budget) for the chosen speed, at least 1.

    `override_workers` (config.json "render_workers" > 0) replaces the CPU budget; the RAM budget
    always applies (BUG_HISTORY #4: Windows does not overcommit).
    """
    speed = normalize_indexing_speed(speed)
    threads = cpu_threads() if threads is None else max(1, int(threads))
    per_worker = max(256 * 1024 * 1024, int(worker_bytes or RENDER_WORKER_MEM_BYTES))
    by_cpu = int(override_workers) if override_workers and override_workers > 0 else cpu_workers_for_speed(speed, threads)
    if avail_bytes is None:
        return RenderBudget(speed, max(1, by_cpu), by_cpu, None, None, per_worker)
    keep = keep_free_bytes_for_speed(speed, total_bytes, int(avail_bytes))
    by_memory = max(0, (int(avail_bytes) - keep) // per_worker)
    return RenderBudget(speed, max(1, min(by_cpu, int(by_memory))), by_cpu, int(by_memory), keep, per_worker)


def _win_memory_status() -> Any:
    """GlobalMemoryStatusEx (Windows only), or None."""
    import ctypes

    class _MemoryStatusEx(ctypes.Structure):
        _fields_ = [
            ("dwLength", ctypes.c_ulong),
            ("dwMemoryLoad", ctypes.c_ulong),
            ("ullTotalPhys", ctypes.c_ulonglong),
            ("ullAvailPhys", ctypes.c_ulonglong),
            ("ullTotalPageFile", ctypes.c_ulonglong),
            ("ullAvailPageFile", ctypes.c_ulonglong),
            ("ullTotalVirtual", ctypes.c_ulonglong),
            ("ullAvailVirtual", ctypes.c_ulonglong),
            ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
        ]

    st = _MemoryStatusEx()
    st.dwLength = ctypes.sizeof(_MemoryStatusEx)
    if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(st)):
        return None
    return st


def available_memory_bytes() -> int | None:
    """Memory that new processes can still use right now, or None if it cannot be determined."""
    try:
        if sys.platform == "win32":
            st = _win_memory_status()
            if st is None:
                return None
            # Windows does not overcommit: allocations fail (MemoryError) once the commit limit
            # (RAM + page file) is used up, so respect both free RAM and remaining commit.
            return int(min(st.ullAvailPhys, st.ullAvailPageFile))
        if sys.platform.startswith("linux"):
            # SC_AVPHYS_PAGES is MemFree, which leaves out the reclaimable page cache and is often
            # tiny on Linux; MemAvailable is the kernel's estimate of what new processes can use.
            try:
                with open("/proc/meminfo", encoding="ascii") as fh:
                    for line in fh:
                        if line.startswith("MemAvailable:"):
                            return int(line.split()[1]) * 1024
            except (OSError, ValueError, IndexError):
                pass
        if hasattr(os, "sysconf"):
            page = int(os.sysconf("SC_PAGE_SIZE"))
            if "SC_AVPHYS_PAGES" in os.sysconf_names:
                return int(os.sysconf("SC_AVPHYS_PAGES")) * page
            # macOS has no "available" counter here; it compresses/swaps instead of failing,
            # so budget against half of physical RAM.
            if "SC_PHYS_PAGES" in os.sysconf_names:
                return int(os.sysconf("SC_PHYS_PAGES")) * page // 2
    except Exception:
        return None
    return None


@dataclass
class PresetLibraryConfig:
    """Single Serum preset library folder configuration."""

    name: str
    synth: str  # "serum1" or "serum2"
    path: Path
    enabled: bool = True

    def to_dict(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "synth": self.synth,
            "path": str(self.path),
            "enabled": self.enabled,
        }


@dataclass
class AppConfig:
    """Resolved application configuration with pathlib.Path fields."""

    serum1_plugin_path: Path | None = None
    serum2_plugin_path: Path | None = None
    preset_libraries: list[PresetLibraryConfig] = field(default_factory=list)
    cache_dir: Path = PROJECT_ROOT / "data" / "previews"
    index_dir: Path = PROJECT_ROOT / "data" / "index"
    sample_rate: int = 48000
    note_midi: int = 60
    note_velocity: int = 100
    note_duration: float = 2.0
    tail_duration: float = 1.0
    max_query_duration_sec: float = 20.0
    default_top_k: int = 7
    render_backend: str = "auto"  # used by test_vst.py
    render_timeout_sec: int = 20
    batch_size_per_worker: int = 10
    render_workers: int = 0  # 0 = auto (by the indexing speed, see plan_render_workers); always capped by free memory
    disable_s2_clips: bool = True
    clap_model: str = "laion/clap-htsat-unfused"
    backend_host: str = "127.0.0.1"
    backend_port: int = 8765

    @property
    def serum_plugin_path(self) -> Path:
        """Backwards-compatible alias for Phase 0 test_vst.py."""
        if self.serum1_plugin_path is not None:
            return self.serum1_plugin_path
        if self.serum2_plugin_path is not None:
            return self.serum2_plugin_path
        if sys.platform == "darwin":
            return Path("/Library/Audio/Plug-Ins/VST3/Serum.vst3")
        return Path("C:/Program Files/Common Files/VST3/Xfer/Serum.vst3")

    def render_budget(
        self,
        speed: str | None = None,
        available_bytes: int | None = None,
        worker_bytes: int | None = None,
        extra_available_bytes: int = 0,
    ) -> RenderBudget:
        """Parallel render workers for the chosen speed that fit in the memory free right now.

        `extra_available_bytes`: memory the workers that already run hold (theirs to plan with)."""
        avail = available_memory_bytes() if available_bytes is None else available_bytes
        if avail is not None:
            avail += max(0, int(extra_available_bytes))
        return plan_render_workers(
            speed or read_indexing_speed(),
            total_bytes=total_memory_bytes(),
            avail_bytes=avail,
            worker_bytes=worker_bytes,
            override_workers=self.render_workers,
        )

    def effective_render_workers(self, available_bytes: int | None = None) -> int:
        """Parallel render workers that fit in the memory free right now (at least 1)."""
        return self.render_budget(available_bytes=available_bytes).workers

    def to_dict(self) -> dict[str, Any]:
        return {
            "serum1_plugin_path": str(self.serum1_plugin_path) if self.serum1_plugin_path else "",
            "serum2_plugin_path": str(self.serum2_plugin_path) if self.serum2_plugin_path else "",
            "preset_libraries": [lib.to_dict() for lib in self.preset_libraries],
            "cache_dir": str(self.cache_dir),
            "index_dir": str(self.index_dir),
            "sample_rate": self.sample_rate,
            "note_midi": self.note_midi,
            "note_velocity": self.note_velocity,
            "note_duration": self.note_duration,
            "tail_duration": self.tail_duration,
            "max_query_duration_sec": self.max_query_duration_sec,
            "default_top_k": self.default_top_k,
            "render_timeout_sec": self.render_timeout_sec,
            "batch_size_per_worker": self.batch_size_per_worker,
            "render_workers": self.render_workers,
            "disable_s2_clips": self.disable_s2_clips,
            "clap_model": self.clap_model,
            "backend_host": self.backend_host,
            "backend_port": self.backend_port,
        }


def resolve_path(value: str | Path | None, base_dir: Path = PROJECT_ROOT) -> Path | None:
    if value is None:
        return None
    text = str(value).strip()
    if not text:
        return None
    path = Path(text).expanduser()
    if not path.is_absolute():
        path = (base_dir / path).resolve()
    return path


_resolve_path = resolve_path


def norm_path_key(path_str: str | Path) -> str:
    """Normalize a filesystem path key across OS case rules and macOS NFD/NFC Unicode forms."""
    return unicodedata.normalize("NFC", os.path.normcase(os.path.normpath(str(path_str))))


def atomic_replace(src: Path, dst: Path, retries: int = 12, delay_sec: float = 0.05) -> None:
    """Replace dst with src atomically, retrying transient Windows sharing/AV locks."""
    for attempt in range(retries):
        try:
            os.replace(src, dst)
            return
        except PermissionError:
            if attempt + 1 >= retries:
                raise
            time.sleep(delay_sec)
        except OSError as exc:
            # Another drive / file system (/tmp on Linux): copy next to the target, replace from there
            if exc.errno != errno.EXDEV and getattr(exc, "winerror", 0) != 17:
                raise
            near = dst.with_name(f"{dst.name}.{os.getpid()}.xdev")
            try:
                shutil.copyfile(src, near)
                atomic_replace(near, dst, retries, delay_sec)
            finally:
                near.unlink(missing_ok=True)
            Path(src).unlink(missing_ok=True)
            return


def _win32_known_documents_dir() -> Path | None:
    """Query Windows FOLDERID_Documents via SHGetKnownFolderPath (honors OneDrive KFM)."""
    if sys.platform != "win32":
        return None
    try:
        import ctypes
        from ctypes import wintypes

        class _GUID(ctypes.Structure):
            _fields_ = [
                ("Data1", wintypes.DWORD),
                ("Data2", wintypes.WORD),
                ("Data3", wintypes.WORD),
                ("Data4", wintypes.BYTE * 8),
            ]

        folder_id = _GUID(
            0xFDD39AD0,
            0x238F,
            0x46AF,
            (wintypes.BYTE * 8)(0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7),
        )
        ptr = ctypes.c_wchar_p()
        hr = ctypes.windll.shell32.SHGetKnownFolderPath(ctypes.byref(folder_id), 0, None, ctypes.byref(ptr))
        if hr == 0 and ptr.value:
            try:
                p = Path(ptr.value)
                if p.is_dir():
                    return p
            finally:
                ctypes.windll.ole32.CoTaskMemFree(ptr)
    except Exception:
        pass
    return None


def _wine_documents_dirs() -> list[Path]:
    """Documents folders inside the Wine prefix ($WINEPREFIX, ~/.wine) where Serum under yabridge keeps presets."""
    prefixes: list[Path] = []
    env_prefix = os.environ.get("WINEPREFIX", "").strip()
    if env_prefix and os.path.isabs(env_prefix):
        prefixes.append(Path(env_prefix))
    prefixes.append(Path.home() / ".wine")
    out: list[Path] = []
    for prefix in prefixes:
        users = prefix / "drive_c" / "users"
        try:
            user_dirs = sorted(d for d in users.iterdir() if d.is_dir())
        except OSError:
            continue
        for d in user_dirs:
            out.extend((d / "Documents", d / "My Documents"))
    return out


def _documents_candidates() -> list[Path]:
    """Candidate Documents directories in priority order (known folder, ~/Documents, OneDrive)."""
    candidates: list[Path] = []
    if sys.platform == "win32":
        known = _win32_known_documents_dir()
        if known is not None:
            candidates.append(known)
        candidates.append(Path.home() / "Documents")
        candidates.append(Path.home() / "OneDrive" / "Documents")
    else:
        candidates.append(Path.home() / "Documents")
        if sys.platform.startswith("linux"):
            candidates.extend(_wine_documents_dirs())

    unique: list[Path] = []
    seen: set[str] = set()
    for p in candidates:
        key = os.path.normcase(str(p.resolve())) if p.exists() else os.path.normcase(str(p))
        if key not in seen:
            seen.add(key)
            unique.append(p)
    return unique


def _documents_dir() -> Path:
    """Return current user's Documents directory without hardcoding usernames."""
    for p in _documents_candidates():
        if p.is_dir():
            return p
    return Path.home() / "Documents"


def _find_docs_subdir(*parts: str) -> Path | None:
    """Find the first candidate Documents directory containing the given subpath."""
    for base in _documents_candidates():
        cand = base.joinpath(*parts)
        if cand.is_dir():
            return cand
    return None


def detect_default_paths() -> dict[str, Any]:
    """Scan standard OS locations for Serum 1 / Serum 2 plugins and preset libraries."""
    if sys.platform == "win32":
        prog_files = Path(os.environ.get("ProgramFiles", "C:/Program Files"))
        common_vst3 = Path(os.environ.get("CommonProgramFiles", str(prog_files / "Common Files"))) / "VST3"

        serum1_candidates = [
            prog_files / "VstPlugins" / "Xfer" / "Serum_x64.dll",
            prog_files / "VstPlugins" / "Serum_x64.dll",
            prog_files / "Steinberg" / "VstPlugins" / "Xfer" / "Serum_x64.dll",
            prog_files / "Steinberg" / "VstPlugins" / "Serum_x64.dll",
            prog_files / "Common Files" / "VST2" / "Serum_x64.dll",
            common_vst3 / "Xfer" / "Serum.vst3",
            common_vst3 / "Serum.vst3",
        ]
        serum2_candidates = [
            common_vst3 / "Serum2.vst3",
            common_vst3 / "Xfer" / "Serum2.vst3",
        ]
    elif sys.platform == "darwin":
        audio_plugs_sys = Path("/Library/Audio/Plug-Ins")
        audio_plugs_usr = Path.home() / "Library" / "Audio" / "Plug-Ins"
        serum1_candidates = [
            audio_plugs_sys / "VST" / "Serum.vst",
            audio_plugs_sys / "VST3" / "Serum.vst3",
            audio_plugs_sys / "VST3" / "Xfer" / "Serum.vst3",
            audio_plugs_usr / "VST" / "Serum.vst",
            audio_plugs_usr / "VST3" / "Serum.vst3",
            audio_plugs_usr / "VST3" / "Xfer" / "Serum.vst3",
        ]
        serum2_candidates = [
            audio_plugs_sys / "VST3" / "Serum2.vst3",
            audio_plugs_sys / "VST3" / "Xfer" / "Serum2.vst3",
            audio_plugs_usr / "VST3" / "Serum2.vst3",
            audio_plugs_usr / "VST3" / "Xfer" / "Serum2.vst3",
        ]
    else:
        # Linux: Serum has no native build; yabridge (Wine) puts Linux VST3 wrappers in ~/.vst3/yabridge.
        vst3_roots = [
            Path.home() / ".vst3" / "yabridge",
            Path.home() / ".vst3",
            Path("/usr/local/lib/vst3"),
            Path("/usr/lib/vst3"),
        ]
        serum1_candidates = [r / sub / "Serum.vst3" for r in vst3_roots for sub in ("", "Xfer", "Xfer Records")]
        serum1_candidates += [
            Path.home() / ".vst" / "yabridge" / "Serum_x64.so",
            Path.home() / ".vst" / "yabridge" / "Xfer" / "Serum_x64.so",
        ]
        serum2_candidates = [r / sub / "Serum2.vst3" for r in vst3_roots for sub in ("", "Xfer", "Xfer Records")]

    serum1_plugin = next((p for p in serum1_candidates if p.exists()), None)
    serum2_plugin = next((p for p in serum2_candidates if p.exists()), None)

    libraries: list[dict[str, Any]] = []
    if sys.platform == "darwin":
        s1_presets = next(
            (
                p
                for p in (
                    Path("/Library/Audio/Presets/Xfer Records/Serum Presets/Presets"),
                    Path.home() / "Library" / "Audio" / "Presets" / "Xfer Records" / "Serum Presets" / "Presets",
                    _find_docs_subdir("Xfer", "Serum Presets", "Presets"),
                )
                if p is not None and p.is_dir()
            ),
            None,
        )
        s2_presets = next(
            (
                p
                for p in (
                    Path("/Library/Audio/Presets/Xfer Records/Serum 2 Presets/Presets"),
                    Path.home() / "Library" / "Audio" / "Presets" / "Xfer Records" / "Serum 2 Presets" / "Presets",
                    _find_docs_subdir("Xfer", "Serum 2 Presets", "Presets"),
                )
                if p is not None and p.is_dir()
            ),
            None,
        )
    else:
        s1_presets = _find_docs_subdir("Xfer", "Serum Presets", "Presets")
        s2_presets = _find_docs_subdir("Xfer", "Serum 2 Presets", "Presets")
    if s1_presets is not None:
        libraries.append(
            {
                "name": "Serum 1 Presets",
                "synth": "serum1",
                "path": str(s1_presets),
                "enabled": True,
            }
        )
    if s2_presets is not None:
        libraries.append(
            {
                "name": "Serum 2 Presets",
                "synth": "serum2",
                "path": str(s2_presets),
                "enabled": True,
            }
        )

    return {
        "serum1_plugin_path": str(serum1_plugin) if serum1_plugin else "",
        "serum2_plugin_path": str(serum2_plugin) if serum2_plugin else "",
        "preset_libraries": libraries,
    }


def load_config(config_path: Path | None = None, auto_detect_if_empty: bool = True) -> AppConfig:
    """Load configuration from config.json, auto-detect missing defaults, and apply .env overrides."""
    load_dotenv(PROJECT_ROOT / ".env")

    cfg = AppConfig()
    target_path = config_path or DEFAULT_CONFIG_PATH

    if target_path.exists():
        raw: Any = None
        try:
            # utf-8-sig: tolerate a BOM (PowerShell 5.1 / Notepad write one)
            raw = json.loads(target_path.read_text(encoding="utf-8-sig"))
        except (json.JSONDecodeError, OSError, UnicodeDecodeError) as exc:
            print(f"[config] Warning: ignoring unreadable config {target_path}: {exc}", file=sys.stderr)
            raw = None
        if not isinstance(raw, dict):
            if raw is not None:
                print(f"[config] Warning: expected JSON object in {target_path}, using defaults.", file=sys.stderr)
            raw = {}
    else:
        raw = {}

    if raw:
        if raw.get("serum1_plugin_path"):
            cfg.serum1_plugin_path = _resolve_path(raw["serum1_plugin_path"], PROJECT_ROOT)
        elif raw.get("serum_plugin_path"):
            cfg.serum1_plugin_path = _resolve_path(raw["serum_plugin_path"], PROJECT_ROOT)

        if raw.get("serum2_plugin_path"):
            cfg.serum2_plugin_path = _resolve_path(raw["serum2_plugin_path"], PROJECT_ROOT)

        libs: list[PresetLibraryConfig] = []
        raw_libs = raw.get("preset_libraries", [])
        if isinstance(raw_libs, list):
            for item in raw_libs:
                if not isinstance(item, dict):
                    continue
                p = _resolve_path(item.get("path"), PROJECT_ROOT)
                if p is not None:
                    libs.append(
                        PresetLibraryConfig(
                            name=str(item.get("name") or p.name),
                            synth=str(item.get("synth") or "serum1"),
                            path=p,
                            enabled=bool(item.get("enabled", True)),
                        )
                    )
        if not libs and raw.get("presets_dir"):
            p = _resolve_path(raw.get("presets_dir"), PROJECT_ROOT)
            if p is not None:
                libs.append(PresetLibraryConfig(name="Presets", synth="serum1", path=p, enabled=True))
        cfg.preset_libraries = libs

        if raw.get("cache_dir"):
            resolved = _resolve_path(raw["cache_dir"], PROJECT_ROOT)
            if resolved is not None:
                cfg.cache_dir = resolved
        if raw.get("index_dir"):
            resolved = _resolve_path(raw["index_dir"], PROJECT_ROOT)
            if resolved is not None:
                cfg.index_dir = resolved
        if "sample_rate" in raw:
            cfg.sample_rate = int(raw["sample_rate"])
        if "note_midi" in raw:
            cfg.note_midi = int(raw["note_midi"])
        if "note_velocity" in raw:
            cfg.note_velocity = int(raw["note_velocity"])
        if "note_duration" in raw:
            cfg.note_duration = float(raw["note_duration"])
        if "tail_duration" in raw:
            cfg.tail_duration = float(raw["tail_duration"])
        if "max_query_duration_sec" in raw:
            cfg.max_query_duration_sec = float(raw["max_query_duration_sec"])
        if "default_top_k" in raw:
            cfg.default_top_k = int(raw["default_top_k"])
        if "render_timeout_sec" in raw:
            cfg.render_timeout_sec = int(raw["render_timeout_sec"])
        if "batch_size_per_worker" in raw:
            cfg.batch_size_per_worker = int(raw["batch_size_per_worker"])
        if "render_workers" in raw:
            cfg.render_workers = int(raw["render_workers"])
        if "disable_s2_clips" in raw:
            cfg.disable_s2_clips = bool(raw["disable_s2_clips"])
        if raw.get("clap_model"):
            cfg.clap_model = str(raw["clap_model"])
        if raw.get("backend_host"):
            cfg.backend_host = str(raw["backend_host"])
        if "backend_port" in raw:
            cfg.backend_port = int(raw["backend_port"])

    if auto_detect_if_empty:
        detected = detect_default_paths()
        if (
            cfg.serum1_plugin_path is None
            and "serum1_plugin_path" not in raw
            and "serum_plugin_path" not in raw
            and detected["serum1_plugin_path"]
        ):
            cfg.serum1_plugin_path = Path(detected["serum1_plugin_path"])
        if (
            cfg.serum2_plugin_path is None
            and "serum2_plugin_path" not in raw
            and detected["serum2_plugin_path"]
        ):
            cfg.serum2_plugin_path = Path(detected["serum2_plugin_path"])
        if not cfg.preset_libraries and "preset_libraries" not in raw:
            for item in detected["preset_libraries"]:
                cfg.preset_libraries.append(
                    PresetLibraryConfig(
                        name=item["name"],
                        synth=item["synth"],
                        path=Path(item["path"]),
                        enabled=bool(item["enabled"]),
                    )
                )

    env_s1 = os.getenv("SERUM1_PLUGIN_PATH") or os.getenv("SERUM_PLUGIN_PATH")
    if env_s1:
        cfg.serum1_plugin_path = _resolve_path(env_s1, PROJECT_ROOT)
    env_s2 = os.getenv("SERUM2_PLUGIN_PATH")
    if env_s2:
        cfg.serum2_plugin_path = _resolve_path(env_s2, PROJECT_ROOT)
    env_presets = os.getenv("SERUM_PRESETS_DIR")
    if env_presets:
        p = _resolve_path(env_presets, PROJECT_ROOT)
        if p is not None and not any(lib.path == p for lib in cfg.preset_libraries):
            cfg.preset_libraries.append(PresetLibraryConfig(name="Env Presets", synth="serum1", path=p, enabled=True))

    if os.getenv("SERUM_CACHE_DIR"):
        resolved = _resolve_path(os.getenv("SERUM_CACHE_DIR"), PROJECT_ROOT)
        if resolved is not None:
            cfg.cache_dir = resolved
    if os.getenv("SERUM_INDEX_DIR"):
        resolved = _resolve_path(os.getenv("SERUM_INDEX_DIR"), PROJECT_ROOT)
        if resolved is not None:
            cfg.index_dir = resolved
    if os.getenv("SERUM_SAMPLE_RATE"):
        cfg.sample_rate = int(os.environ["SERUM_SAMPLE_RATE"])
    if os.getenv("CLAP_MODEL"):
        cfg.clap_model = os.environ["CLAP_MODEL"].strip()
    if IS_SOURCE_CHECKOUT and cfg.backend_port == INSTALLED_BACKEND_PORT:
        cfg.backend_port = DEV_BACKEND_PORT  # 8765 belongs to the installed copy
    if os.getenv("SERUM_FINDER_HOST"):
        cfg.backend_host = os.environ["SERUM_FINDER_HOST"].strip()
    if os.getenv("SERUM_FINDER_PORT"):
        cfg.backend_port = int(os.environ["SERUM_FINDER_PORT"])

    return cfg


def save_config(cfg: AppConfig, config_path: Path | None = None) -> Path:
    """Persist configuration to config.json."""
    target = config_path or DEFAULT_CONFIG_PATH
    payload = cfg.to_dict()
    # Keep keys this class does not own (e.g. "indexing_speed", written by Setup and possibly
    # changed while the backend runs) instead of dropping them on every save.
    try:
        existing = json.loads(target.read_text(encoding="utf-8-sig")) if target.exists() else None
    except (OSError, ValueError, UnicodeDecodeError):
        existing = None
    if isinstance(existing, dict):
        payload = {**{k: v for k, v in existing.items() if k not in payload}, **payload}
    # Write-then-rename so a crash mid-write never leaves a truncated config.json
    tmp = target.with_name(target.name + ".tmp")
    tmp.write_text(json.dumps(payload, indent=2), encoding="utf-8")
    atomic_replace(tmp, target)
    return target
