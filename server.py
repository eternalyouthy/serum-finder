"""Local FastAPI HTTP backend for the Serum Finder VST3 plugins."""

from __future__ import annotations

import os
import sys
from pathlib import Path

# Disable tqdm/HF progress bars when running headless under pythonw.exe
os.environ.setdefault("TQDM_DISABLE", "1")
os.environ.setdefault("HF_HUB_DISABLE_PROGRESS_BARS", "1")


def _app_data_dir() -> Path:
    if sys.platform == "win32":
        return Path(os.environ.get("APPDATA", str(Path.home() / "AppData" / "Roaming"))) / "SerumFinder"
    if sys.platform == "darwin":
        return Path.home() / "Library" / "Application Support" / "SerumFinder"
    return Path.home() / ".config" / "SerumFinder"


# Same test as config.IS_SOURCE_CHECKOUT (config is not imported yet when logging starts)
_SOURCE_CHECKOUT = (Path(__file__).resolve().parent / "plugin" / "CMakeLists.txt").is_file()


def _runtime_dir() -> Path:
    """backend.json, startup.json and server.log. A source checkout keeps its own in "dev", so the
    installed plugin never finds (or launches, or kills) the checkout's backend instead of its own."""
    base = _app_data_dir()
    return base / "dev" if _SOURCE_CHECKOUT else base


_MAX_SERVER_LOG_BYTES = 5 * 1024 * 1024  # 5 MB


def _is_tty(stream) -> bool:
    try:
        return stream is not None and stream.isatty()
    except (AttributeError, ValueError, OSError):
        return False


def _stdio_is_discarded() -> bool:
    """True when output would be lost: None (Windows pythonw.exe) or the null device."""
    if sys.stdout is None or sys.stderr is None:
        return True
    if sys.platform == "win32":
        return False
    try:
        null = os.stat(os.devnull)
        return any(
            (os.fstat(fd).st_ino, os.fstat(fd).st_dev) == (null.st_ino, null.st_dev) for fd in (1, 2)
        )
    except OSError:
        return False


def _redirect_stdio_to_log() -> None:
    """Send all output to a rotated server.log when nobody else is capturing it.

    Started by the plugin, stdout/stderr are None (Windows pythonw.exe) or /dev/null (macOS),
    so without this a crash during startup leaves no trace. The plugin also passes
    --log-to-file explicitly. The OS-level fds 1/2 are redirected too, so native libraries
    (torch, onnxruntime) and faulthandler also land in the log.
    """
    if "--log-to-file" not in sys.argv[1:] and not _stdio_is_discarded():
        return
    log_dir = _runtime_dir()
    log_dir.mkdir(parents=True, exist_ok=True)
    log_path = log_dir / "server.log"
    try:
        if log_path.is_file() and log_path.stat().st_size >= _MAX_SERVER_LOG_BYTES:
            os.replace(log_path, log_dir / "server.log.1")
    except OSError:
        pass
    log_file = open(log_path, "a", encoding="utf-8", errors="replace", buffering=1)
    for fd in (1, 2):
        try:
            os.dup2(log_file.fileno(), fd)
        except OSError:
            pass
    sys.stdout = log_file
    sys.stderr = log_file
    try:
        import faulthandler

        faulthandler.enable(file=log_file)
    except Exception:
        pass


_redirect_stdio_to_log()


# ---------------------------------------------------------------------------
# Startup status file: lets the plugin show what the server is doing while it is not
# answering HTTP yet (heavy imports + model loading can take a minute on a cold start)
# and why it died if it never comes up.
# ---------------------------------------------------------------------------
import time as _time

_STARTUP_STARTED = _time.time()


def _write_startup_status(stage: str, error: str = "") -> None:
    """Write startup.json atomically. Never raises: status reporting must not kill the server."""
    try:
        import json as _json

        base_dir = _runtime_dir()
        base_dir.mkdir(parents=True, exist_ok=True)
        payload = {
            "pid": os.getpid(),
            "stage": stage,
            "error": error,
            "started": _STARTUP_STARTED,
            "updated": _time.time(),
        }
        target = base_dir / "startup.json"
        tmp = base_dir / f"startup.json.{os.getpid()}.tmp"
        tmp.write_text(_json.dumps(payload), encoding="utf-8")
        for _attempt in range(20):
            try:
                os.replace(tmp, target)
                return
            except PermissionError:  # plugin reading it at this exact moment (Windows)
                _time.sleep(0.05)
        tmp.unlink(missing_ok=True)
    except Exception:
        pass


def _short_error(exc: BaseException) -> str:
    if "incompatible architecture" in str(exc):
        # macOS: x86_64 interpreter (Rosetta) vs arm64 wheels, or the other way round
        return "wrong CPU architecture (Rosetta?)"
    text =f"{type(exc).__name__}: {exc}".strip().splitlines()[0] if str(exc).strip() else type(exc).__name__
    return text[:300]


def _startup_excepthook(exc_type, exc, tb) -> None:
    _write_startup_status("error", _short_error(exc))
    sys.__excepthook__(exc_type, exc, tb)


def _port_is_free(host: str, port: int) -> bool:
    import socket

    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        if sys.platform == "win32":
            # Without this Windows lets a second socket share a port that is already listening
            s.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        else:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)  # same as uvicorn
        try:
            s.bind((host, port))
        except OSError:
            return False
    return True


def _exit_if_port_taken(host: str, port: int) -> None:
    if _port_is_free(host, port):
        return
    msg = f"port {port} is in use"
    print(f"Startup failed: {msg} (another backend or app is listening on it)", flush=True)
    _write_startup_status("error", msg)
    sys.exit(1)


sys.excepthook = _startup_excepthook
print(
    f"\n=== Serum Finder backend starting: pid {os.getpid()}, "
    f"{_time.strftime('%Y-%m-%d %H:%M:%S')}, Python {sys.version.split()[0]}, {sys.platform} ===",
    flush=True,
)
if __name__ == "__main__":
    # Fail in a second, not after the heavy imports below, when the port is already taken.
    from config import load_config as _load_config_early

    _early_cfg = _load_config_early()
    _exit_if_port_taken(_early_cfg.backend_host, _early_cfg.backend_port)
_write_startup_status("importing")
for _stream in (sys.stdout, sys.stderr):
    if _stream is not None and hasattr(_stream, "reconfigure"):
        try:
            _stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass

from contextlib import asynccontextmanager
import json
import math
import subprocess
import tempfile
import threading
import traceback
from typing import Any

import uvicorn
from fastapi import FastAPI, File, Form, HTTPException, Request, UploadFile
from fastapi.concurrency import run_in_threadpool
from fastapi.responses import JSONResponse
from pydantic import BaseModel

from config import (
    INDEXING_SPEEDS,
    PROJECT_ROOT,
    AppConfig,
    PresetLibraryConfig,
    atomic_replace,
    detect_default_paths,
    load_config,
    norm_path_key,
    read_indexing_speed,
    resolve_path,
    save_config,
    write_indexing_speed,
)
from src.embedder import AudioTooLongError, ClapEmbedder, InvalidAudioError
from src.index_eta import IndexEta
from src.index_job import run_index_job
from src.indexer import _EXPORT_PENDING_META_KEY, IndexLock, PresetIndexer, _ExportCancelled
from src.search import (
    MAX_TOP_K,
    VALID_SYNTH_FILTERS,
    IndexBusyError,
    PresetSearchEngine,
    SilentQueryError,
)
from src.timbre import TimbreEmbedder

MAX_UPLOAD_BYTES = 50 * 1024 * 1024  # 50 MB
_UPLOAD_CHUNK_BYTES = 1024 * 1024  # 1 MB
_CONFIG_REFRESH_WAIT_SEC = 2.5
_REFRESH_RETRY_SEC = 2.0  # Setup is indexing: look again this often whether it is done
_LOCK_PROBE_SEC = 1.0

_state_lock = threading.Lock()
_export_lock = threading.Lock()
_refresh_cond = threading.Condition(_state_lock)
_refresh_gen: int = 0
_refresh_completed_gen: int = 0
_refresh_worker_active: bool = False
_refresh_statistics: bool = False  # also work out the search statistics after the quick export
_libs_changed_while_indexing: bool = False
_refresh_thread: threading.Thread | None = None
_write_startup_status("loading")
_config: AppConfig = load_config()
_embedder: ClapEmbedder = ClapEmbedder(model_name=_config.clap_model)
_timbre: TimbreEmbedder = TimbreEmbedder()
_search_engine: PresetSearchEngine = PresetSearchEngine(config=_config, embedder=_embedder, timbre=_timbre)
_index_stop_event: threading.Event | None = None
_index_thread: threading.Thread | None = None
_index_eta: IndexEta = IndexEta()  # time-left estimate of the running indexing job
_index_status: dict[str, Any] = {
    "running": False,
    "total": 0,
    "indexed": 0,
    "rendered": 0,
    "failed": 0,
    "pending": 0,
    "current_preset": "",
    "workers": 0,  # parallel render workers in the current round (0 = not rendering)
    "logs": [],
}


@asynccontextmanager
async def _lifespan(_app: FastAPI):
    write_backend_discovery_file(_config)
    _write_startup_status("ready")
    threading.Thread(target=_publish_unexported_presets, daemon=True).start()
    yield


app = FastAPI(title="Serum Finder Local Backend", version="1.5.1", lifespan=_lifespan)


_LOCAL_HOSTS = {"127.0.0.1", "localhost", "::1"}


def _is_local_client(headers: Any) -> bool:
    """False for requests a web page caused: the plugin, Setup and scripts send none of these.

    Without this any site open in a browser could start or stop indexing, or (DNS rebinding) read
    the configuration and point a plugin path at a file of its choice.
    """
    if headers.get("origin") is not None:
        return False
    if headers.get("sec-fetch-site", "none").strip().lower() != "none":
        return False
    own = str(_config.backend_host).strip().lower()
    if own not in _LOCAL_HOSTS:
        return True  # the user opened the backend to other machines on purpose
    host = headers.get("host", "").strip().lower()
    host = host[1:].split("]", 1)[0] if host.startswith("[") else host.rsplit(":", 1)[0]
    return host in _LOCAL_HOSTS


@app.middleware("http")
async def _only_local_clients(request: Request, call_next: Any) -> Any:
    if not _is_local_client(request.headers):
        return JSONResponse(status_code=403, content={"detail": "Only local programs may use this backend."})
    return await call_next(request)


@app.exception_handler(Exception)
async def _unhandled_exception_handler(request: Request, exc: Exception) -> JSONResponse:
    traceback.print_exc()
    return JSONResponse(
        status_code=500,
        content={"detail": f"Backend error ({type(exc).__name__}): {exc}"},
    )


def write_backend_discovery_file(cfg: AppConfig) -> None:
    """Publish backend location and python executables to %APPDATA%/SerumFinder/backend.json
    (a source checkout: SerumFinder/dev/backend.json, see _runtime_dir)."""
    base_dir = _runtime_dir()
    base_dir.mkdir(parents=True, exist_ok=True)
    py_exe = Path(sys.executable)
    if py_exe.name.lower() == "pythonw.exe" and py_exe.with_name("python.exe").is_file():
        # Started windowless by the plugin: still publish the console interpreter as python_exe
        py_exe = py_exe.with_name("python.exe")
    pyw_exe = py_exe.with_name("pythonw.exe")
    payload = {
        "project_root": str(PROJECT_ROOT),
        "python_exe": str(py_exe),
        "pythonw_exe": str(pyw_exe) if pyw_exe.is_file() else str(py_exe),
        "server_script": str(PROJECT_ROOT / "server.py"),
        "host": cfg.backend_host,
        "port": cfg.backend_port,
    }
    if sys.platform == "darwin":
        import platform

        # The arch this server is running (and its native wheels load) as. The plugin starts
        # Python with it, so a DAW running under Rosetta does not start an x86_64 interpreter
        # against arm64 wheels ("incompatible architecture").
        payload["python_arch"] = platform.machine()
    target = base_dir / "backend.json"
    tmp = base_dir / "backend.json.tmp"
    tmp.write_text(json.dumps(payload, indent=2), encoding="utf-8")
    atomic_replace(tmp, target)


def _append_log(msg: str) -> None:
    with _state_lock:
        logs = _index_status.setdefault("logs", [])
        logs.append(msg)
        if len(logs) > 200:
            del logs[: len(logs) - 200]


class LibraryInput(BaseModel):
    name: str
    synth: str
    path: str
    enabled: bool = True


class ConfigUpdateRequest(BaseModel):
    serum1_plugin_path: str = ""
    serum2_plugin_path: str = ""
    preset_libraries: list[LibraryInput] = []


class SearchPathRequest(BaseModel):
    path: str
    top_k: int = 7
    synth: str = "all"
    exclude_arps: bool = True
    exclude_drums: bool = False  # a plugin without the switch must not hide them
    start_sec: float | None = None
    end_sec: float | None = None
    deep_match: bool = False


class RenderPresetRequest(BaseModel):
    path: str


class IndexSpeedRequest(BaseModel):
    speed: str


class IndexStartRequest(BaseModel):
    limit: int | None = None
    retry_failed: bool = False


class RevealRequest(BaseModel):
    path: str


def _lib_signature(libs: list[PresetLibraryConfig]) -> list[tuple[str, str, str, bool]]:
    return [
        (
            lib.name,
            lib.synth,
            norm_path_key(str(lib.path)),
            bool(lib.enabled),
        )
        for lib in libs
    ]


def _validate_search_params(
    top_k: int,
    synth: str,
    start_sec: float | None,
    end_sec: float | None,
) -> tuple[int, str]:
    if top_k < 1 or top_k > MAX_TOP_K:
        raise HTTPException(
            status_code=400,
            detail=f"top_k must be between 1 and {MAX_TOP_K} (got {top_k}).",
        )
    norm_synth = (synth or "all").strip().lower()
    if norm_synth not in VALID_SYNTH_FILTERS:
        raise HTTPException(
            status_code=400,
            detail=f"Invalid synth filter {synth!r}; expected one of: all, serum1, serum2.",
        )
    if start_sec is not None and (not math.isfinite(start_sec) or start_sec < 0.0):
        raise HTTPException(status_code=400, detail="start_sec must be a finite non-negative number.")
    if end_sec is not None and (not math.isfinite(end_sec) or end_sec <= 0.0):
        raise HTTPException(status_code=400, detail="end_sec must be a finite positive number.")
    if start_sec is not None and end_sec is not None and end_sec <= start_sec:
        raise HTTPException(status_code=400, detail="Selected audio region is empty.")
    return top_k, norm_synth


class _YieldToNewerWork:
    """Stop signal for the search statistics: indexing started (here or in Setup), or the folders
    changed again."""

    def __init__(self, gen: int, index_dir: Path) -> None:
        self._gen = gen
        self._index_dir = index_dir
        self._probed = _time.monotonic()

    def is_set(self) -> bool:
        if _index_status["running"] or _refresh_gen != self._gen:
            return True
        # The statistics take minutes, so they do not hold the index lock: Setup would give up on it
        now = _time.monotonic()
        if now - self._probed < _LOCK_PROBE_SEC:
            return False
        self._probed = now
        lock = IndexLock(self._index_dir)
        if not lock.acquire():
            return True
        lock.release()
        return False


def _request_refresh_locked(statistics: bool) -> int:
    """Export the index again in the background (call with _refresh_cond held)."""
    global _refresh_gen, _refresh_worker_active, _refresh_thread, _refresh_statistics
    _refresh_gen += 1
    _refresh_statistics = _refresh_statistics or statistics
    if not _refresh_worker_active:
        _refresh_worker_active = True
        _refresh_thread = threading.Thread(target=_refresh_worker, daemon=True)
        _refresh_thread.start()
    return _refresh_gen


def _publish_unexported_presets() -> None:
    """Presets that were indexed but not exported (the run was killed) could not be found."""
    try:
        with _state_lock:
            cfg = _config
        if not (cfg.index_dir / "presets.db").is_file():
            return
        with PresetIndexer(config=cfg, read_only=True)._connect_readonly() as conn:
            row = conn.execute("SELECT 1 FROM meta WHERE key = ?", (_EXPORT_PENDING_META_KEY,)).fetchone()
        if row is not None:
            with _refresh_cond:
                if not _index_status["running"]:
                    _request_refresh_locked(statistics=False)
    except Exception as exc:
        print(f"[server] Warning: could not check for unexported presets: {exc}", file=sys.stderr)


def _refresh_worker() -> None:
    """Single coalescing worker that serializes index exports outside of indexing."""
    global _refresh_completed_gen, _refresh_worker_active, _refresh_statistics
    try:
        while True:
            with _refresh_cond:
                if _refresh_completed_gen >= _refresh_gen:
                    _refresh_worker_active = False
                    return
                target_gen = _refresh_gen
                statistics, _refresh_statistics = _refresh_statistics, False
                if _index_status["running"]:
                    _refresh_completed_gen = target_gen
                    _refresh_worker_active = False
                    _refresh_cond.notify_all()
                    return

            setup_is_indexing = False
            with _export_lock:
                with _state_lock:
                    indexing_now = bool(_index_status["running"])
                    cfg_snapshot = _config
                if not indexing_now and (cfg_snapshot.index_dir / "presets.db").is_file():
                    index_lock = IndexLock(cfg_snapshot.index_dir)
                    try:
                        if index_lock.acquire():
                            indexer = PresetIndexer(config=cfg_snapshot, embedder=_embedder, timbre=_timbre)
                            # The quick export makes the change visible; the statistics can take minutes
                            indexer.export_index(compute_hub_stats=False)
                            index_lock.release()
                            _search_engine.reload_if_needed()
                            with _refresh_cond:
                                _refresh_completed_gen = max(_refresh_completed_gen, target_gen)
                                _refresh_cond.notify_all()
                            if statistics:
                                indexer.export_index(stop_event=_YieldToNewerWork(target_gen, cfg_snapshot.index_dir))
                                _search_engine.reload_if_needed()
                        else:
                            setup_is_indexing = True
                    except _ExportCancelled:
                        with _refresh_cond:
                            _refresh_statistics = True  # with the next refresh
                    except Exception as exc:
                        print(
                            f"[server] Warning: failed to refresh index after library change: {exc}",
                            file=sys.stderr,
                        )
                    finally:
                        index_lock.release()

            if setup_is_indexing:
                # Its indexer owns the index files and follows config.json; export once it is done
                with _refresh_cond:
                    _refresh_statistics = _refresh_statistics or statistics
                _time.sleep(_REFRESH_RETRY_SEC)
                continue

            with _refresh_cond:
                if target_gen > _refresh_completed_gen:
                    _refresh_completed_gen = target_gen
                _refresh_cond.notify_all()
                if _refresh_completed_gen >= _refresh_gen:
                    _refresh_worker_active = False
                    return
    except BaseException:
        with _refresh_cond:
            _refresh_worker_active = False
            _refresh_cond.notify_all()
        raise


@app.get("/health")
def health() -> dict[str, Any]:
    stats = _search_engine.stats_nowait()
    with _state_lock:
        indexing = bool(_index_status["running"])
    return {
        "status": "ok",
        "indexed_count": stats["total"],
        "serum1_count": stats["serum1"],
        "serum2_count": stats["serum2"],
        "model_loaded": _embedder.is_loaded,
        "indexing": indexing,
        # The plugin checks it: a backend of another copy on our port is never used
        "project_root": str(PROJECT_ROOT),
    }


@app.get("/config")
def get_config() -> dict[str, Any]:
    with _state_lock:
        return _config.to_dict()


@app.get("/detect-paths")
def get_detected_paths() -> dict[str, Any]:
    return detect_default_paths()


@app.post("/config")
def update_config(req: ConfigUpdateRequest) -> dict[str, Any]:
    global _libs_changed_while_indexing
    parsed_libs: list[PresetLibraryConfig] = []
    for lib in req.preset_libraries:
        resolved_lib = resolve_path(lib.path, PROJECT_ROOT)
        if resolved_lib is None:
            continue
        norm_synth = (lib.synth or "serum1").strip().lower()
        if norm_synth not in ("serum1", "serum2"):
            raise HTTPException(
                status_code=400,
                detail=f"Invalid library synth {lib.synth!r}; expected 'serum1' or 'serum2'.",
            )
        parsed_libs.append(
            PresetLibraryConfig(
                name=lib.name.strip() or resolved_lib.name,
                synth=norm_synth,
                path=resolved_lib,
                enabled=bool(lib.enabled),
            )
        )

    s1_path = resolve_path(req.serum1_plugin_path, PROJECT_ROOT)
    s2_path = resolve_path(req.serum2_plugin_path, PROJECT_ROOT)

    target_gen: int | None = None
    with _refresh_cond:
        # Allowed while indexing: the indexer reads config.json again before it starts new batches
        old_libs = _lib_signature(_config.preset_libraries)
        _config.serum1_plugin_path = s1_path
        _config.serum2_plugin_path = s2_path
        _config.preset_libraries = parsed_libs
        new_libs = _lib_signature(_config.preset_libraries)
        save_config(_config)
        _search_engine.config = _config
        result = _config.to_dict()
        libs_changed = old_libs != new_libs
        db_exists = (_config.index_dir / "presets.db").is_file()
        if libs_changed and _index_status["running"]:
            _libs_changed_while_indexing = True
        elif libs_changed and db_exists:
            target_gen = _request_refresh_locked(statistics=True)
            # Wait briefly so normal libraries refresh synchronously before returning,
            # while large libraries never exceed the plugin's HTTP timeout.
            _refresh_cond.wait_for(
                lambda: _refresh_completed_gen >= target_gen,
                timeout=_CONFIG_REFRESH_WAIT_SEC,
            )

    return result


@app.post("/search-path")
def search_presets_by_path(req: SearchPathRequest) -> dict[str, Any]:
    top_k, norm_synth = _validate_search_params(req.top_k, req.synth, req.start_sec, req.end_sec)
    target = Path(req.path).expanduser()
    if not target.is_file():
        raise HTTPException(status_code=404, detail=f"Audio file not found: {target}")
    try:
        results = _search_engine.search(
            query_audio=target,
            top_k=top_k,
            synth_filter=norm_synth,
            exclude_arps=req.exclude_arps,
            exclude_drums=req.exclude_drums,
            start_sec=req.start_sec,
            end_sec=req.end_sec,
            deep_match=req.deep_match,
        )
        stats = _search_engine.stats()
        return {"results": results, "indexed_total": stats["total"]}
    except (AudioTooLongError, SilentQueryError, InvalidAudioError, ValueError) as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc
    except IndexBusyError as exc:
        raise HTTPException(status_code=503, detail=str(exc)) from exc


_PRESET_QUERY_EXTS = {".fxp": "serum1", ".serumpreset": "serum2"}
_PRESET_QUERY_TIMEOUT_SEC = 120.0  # cold Serum 2 start + multisample loading on a slow disk
_PRESET_QUERY_KEEP = 10  # rendered query WAVs kept in PresetRenders (the plugin copies them to History)
_preset_query_lock = threading.Lock()


def _render_preset_query_wav(preset: Path, synth_kind: str, plugin_path: Path, out_wav: Path) -> int:
    """Render a dropped preset to out_wav in a crash-isolated render worker. Returns the note."""
    from src.indexer import _WORKER_THREAD_ENV, _worker_exit_reason
    from src.renderer import _ascii_temp_dir

    tmp_dir = _ascii_temp_dir()
    # DawDreamer / soundfile get an ASCII path; the final (maybe non-ASCII) name is set by Python
    tmp_wav = tmp_dir / f"sf_query_{os.getpid()}_{threading.get_ident()}.wav"
    job = {
        "mode": "query",
        "synth": synth_kind,
        "plugin_path": str(plugin_path),
        "sample_rate": _config.sample_rate,
        "note_midi": _config.note_midi,
        "note_velocity": _config.note_velocity,
        "note_duration": _config.note_duration,
        "tail_duration": _config.tail_duration,
        "disable_s2_clips": bool(_config.disable_s2_clips),
        "items": [{"id": 0, "preset_path": str(preset), "output_wav": str(tmp_wav)}],
    }
    with tempfile.NamedTemporaryFile(mode="w", suffix=".json", encoding="utf-8", delete=False, dir=tmp_dir) as tf:
        json.dump(job, tf)
        manifest = Path(tf.name)
    try:
        proc = subprocess.Popen(
            [sys.executable, "-X", "utf8", "-u", "-m", "src.render_worker", str(manifest)],
            cwd=str(PROJECT_ROOT),
            stdin=subprocess.DEVNULL,
            env={
                **os.environ,
                **_WORKER_THREAD_ENV,
                "PYTHONUTF8": "1",
                "PYTHONIOENCODING": "utf-8",
                # Windows: the worker exits with this server. POSIX: no stdin pipe watcher here
                # (communicate() would close it at once); the timeout below kills a hung worker.
                "SERUM_FINDER_PARENT_PID": str(os.getpid()),
                "SERUM_FINDER_PARENT_PIPE": "0",
            },
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        try:
            out, err = proc.communicate(timeout=_PRESET_QUERY_TIMEOUT_SEC)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate()
            raise RuntimeError(f"Serum did not finish rendering {preset.name} in {int(_PRESET_QUERY_TIMEOUT_SEC)} s")

        result: dict[str, Any] | None = None
        init_error = ""
        for line in out.splitlines():
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                msg = json.loads(line)
            except ValueError:
                continue
            if msg.get("event") == "item":
                result = msg
            elif msg.get("event") == "init_error":
                init_error = str(msg.get("error") or "")
        if init_error:
            raise RuntimeError(f"Could not start {plugin_path.name}: {init_error}")
        if result is None:
            tail = " | ".join(err.strip().splitlines()[-3:])
            print(f"[server] preset render worker exited {proc.returncode}: {tail}", file=sys.stderr, flush=True)
            raise RuntimeError(f"Serum stopped while loading {preset.name}{_worker_exit_reason(proc.returncode)}")
        if result.get("status") != "rendered" or not tmp_wav.is_file():
            raise RuntimeError(str(result.get("error") or "render failed"))
        out_wav.parent.mkdir(parents=True, exist_ok=True)
        atomic_replace(tmp_wav, out_wav)
        return int(result.get("note") or _config.note_midi)
    finally:
        manifest.unlink(missing_ok=True)
        tmp_wav.unlink(missing_ok=True)


@app.post("/render-preset")
def render_preset_query(req: RenderPresetRequest) -> dict[str, Any]:
    """Render a dropped Serum preset to a WAV the plugin then searches with, like any sample."""
    preset = Path(req.path).expanduser()
    synth_kind = _PRESET_QUERY_EXTS.get(preset.suffix.lower())
    if synth_kind is None:
        raise HTTPException(status_code=400, detail="Only Serum presets (.fxp, .SerumPreset) can be rendered.")
    if not preset.is_file():
        raise HTTPException(status_code=404, detail=f"Preset not found: {preset}")
    with _state_lock:
        cfg = _config
    plugin_path = cfg.serum2_plugin_path if synth_kind == "serum2" else cfg.serum1_plugin_path
    synth_label = "Serum 2" if synth_kind == "serum2" else "Serum 1"
    if plugin_path is None or not Path(plugin_path).exists():
        raise HTTPException(
            status_code=400,
            detail=f"{synth_label} plugin path is not set: choose it in Libraries & Indexer.",
        )

    out_dir = _app_data_dir() / "PresetRenders"
    stem = "".join(ch if ch not in '<>:"/\\|?*' and ord(ch) >= 32 else "_" for ch in preset.stem).strip(" .")
    out_wav = out_dir / f"{stem or 'Preset'}.wav"
    with _preset_query_lock:  # one Serum instance at a time; a second drop waits for the first
        try:
            note = _render_preset_query_wav(preset, synth_kind, Path(plugin_path), out_wav)
        except Exception as exc:
            raise HTTPException(status_code=422, detail=str(exc)) from exc
        try:
            old = sorted(out_dir.glob("*.wav"), key=lambda p: p.stat().st_mtime, reverse=True)
            for stale in old[_PRESET_QUERY_KEEP:]:
                stale.unlink(missing_ok=True)
        except OSError:
            pass
    return {"wav_path": str(out_wav), "preset_name": preset.stem, "synth": synth_kind, "note": note}


@app.post("/search")
async def search_presets(
    file: UploadFile = File(...),
    top_k: int = Form(7),
    synth: str = Form("all"),
    exclude_arps: bool = Form(True),
    exclude_drums: bool = Form(False),
    start_sec: float | None = Form(None),
    end_sec: float | None = Form(None),
    deep_match: bool = Form(False),
) -> dict[str, Any]:
    top_k_val, norm_synth = _validate_search_params(top_k, synth, start_sec, end_sec)
    suffix = Path(file.filename or "query.wav").suffix or ".wav"
    tmp_path: Path | None = None
    total_bytes = 0

    try:
        with tempfile.NamedTemporaryFile(suffix=suffix, delete=False) as tf:
            tmp_path = Path(tf.name)
            while True:
                chunk = await file.read(_UPLOAD_CHUNK_BYTES)
                if not chunk:
                    break
                total_bytes += len(chunk)
                if total_bytes > MAX_UPLOAD_BYTES:
                    raise HTTPException(
                        status_code=413,
                        detail=f"Uploaded audio file exceeds the {MAX_UPLOAD_BYTES // (1024 * 1024)} MB size limit.",
                    )
                tf.write(chunk)

        if total_bytes == 0:
            raise HTTPException(status_code=400, detail="Uploaded audio file is empty.")

        # Search is CPU-bound and synchronous: keep it off the asyncio event loop
        results = await run_in_threadpool(
            _search_engine.search,
            query_audio=tmp_path,
            top_k=top_k_val,
            synth_filter=norm_synth,
            exclude_arps=exclude_arps,
            exclude_drums=exclude_drums,
            start_sec=start_sec,
            end_sec=end_sec,
            deep_match=deep_match,
        )
        stats = _search_engine.stats()
        return {"results": results, "indexed_total": stats["total"]}
    except (AudioTooLongError, SilentQueryError, InvalidAudioError, ValueError) as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc
    except IndexBusyError as exc:
        raise HTTPException(status_code=503, detail=str(exc)) from exc
    finally:
        await file.close()
        if tmp_path is not None and tmp_path.exists():
            tmp_path.unlink(missing_ok=True)


@app.post("/index/start")
def start_indexing(req: IndexStartRequest | None = None) -> dict[str, Any]:
    global _index_thread, _index_stop_event, _index_eta
    req = req or IndexStartRequest()
    if req.limit is not None and req.limit < 1:
        raise HTTPException(status_code=400, detail="limit must be >= 1.")

    with _state_lock:
        if _index_status["running"]:
            return {"started": False, "message": "Indexing already running."}
        cfg_snapshot = _config

    # Seed counts from DB before reporting running=True so polling during library scan
    # after a cold start shows real counts instead of zeros.
    seed_counts = PresetIndexer(config=cfg_snapshot, read_only=True).get_counts()

    with _state_lock:
        if _index_status["running"]:
            return {"started": False, "message": "Indexing already running."}
        _index_stop_event = threading.Event()
        _index_status["running"] = True
        _index_status.update(seed_counts)
        _index_status["current_preset"] = "Scanning libraries..."
        _index_status["workers"] = 0
        _index_status["logs"] = ["Starting indexing job..."]
        _index_eta = IndexEta()
        eta = _index_eta

    def _progress_cb(info: dict[str, Any]) -> None:
        with _state_lock:
            for key in ("total", "indexed", "rendered", "failed", "pending", "current_preset", "workers"):
                if key in info:
                    _index_status[key] = info[key]
            if isinstance(info.get("eta_work"), dict):
                eta.update(info["eta_work"], bool(info.get("eta_measured")))
            if info.get("log"):
                logs = _index_status["logs"]
                logs.append(str(info["log"]))
                if len(logs) > 200:
                    del logs[: len(logs) - 200]

    def _worker() -> None:
        global _libs_changed_while_indexing
        clean = False
        try:
            # Wait for any in-flight config-triggered export to finish before indexing
            with _export_lock:
                pass
            assert _index_stop_event is not None
            clean = run_index_job(cfg_snapshot.index_dir, req.limit, req.retry_failed, _index_stop_event, _progress_cb)
            _search_engine.reload_if_needed()
        except Exception as exc:
            _append_log(f"Indexer error: {exc}")
        finally:
            with _refresh_cond:
                _index_status["running"] = False
                _index_status["current_preset"] = ""
                _index_status["workers"] = 0
                # Folders switched after the indexer looked last, or it died before its export
                if _libs_changed_while_indexing or not clean:
                    _libs_changed_while_indexing = False
                    _request_refresh_locked(statistics=False)

    _index_thread = threading.Thread(target=_worker, daemon=True)
    _index_thread.start()
    return {"started": True}


@app.post("/index/stop")
def stop_indexing() -> dict[str, Any]:
    with _state_lock:
        was_running = bool(_index_status["running"])
        if was_running and _index_stop_event is not None:
            _index_stop_event.set()
    if was_running:
        _append_log("Stop requested by user...")
    return {"stopping": was_running}


@app.post("/index/speed")
def set_index_speed(req: IndexSpeedRequest) -> dict[str, Any]:
    """Indexing speed (half / high / max). Allowed while indexing runs: applies from the next batch."""
    speed = (req.speed or "").strip().lower()
    if speed not in INDEXING_SPEEDS:
        raise HTTPException(status_code=400, detail=f"Invalid speed {req.speed!r}; expected one of {list(INDEXING_SPEEDS)}.")
    with _state_lock:
        try:
            write_indexing_speed(speed)
        except (OSError, ValueError, UnicodeDecodeError) as exc:
            raise HTTPException(status_code=500, detail=f"Could not save the speed to config.json: {exc}") from exc
        # The running indexer shares this config object: its CPU budget must follow the speed too
        _config.render_workers = 0
    _append_log(f"Indexing speed set to {speed}; applies from the next batch.")
    return {"speed": speed}


@app.get("/index/status")
def index_status() -> dict[str, Any]:
    speed = read_indexing_speed()  # Setup may change it too
    with _state_lock:
        if _index_status["running"]:
            status = dict(_index_status)
            status["logs"] = list(_index_status.get("logs", []))
            # seconds left (0 = saving the index), None while the speed is still being measured
            status["eta_seconds"] = _index_eta.eta_seconds()
            status["speed"] = speed
            return status
        cfg = _config

    db_counts = PresetIndexer(config=cfg, read_only=True).get_counts()
    with _state_lock:
        status = dict(_index_status)
        if not status["running"]:
            status.update(db_counts)
        status["logs"] = list(_index_status.get("logs", []))
        status["eta_seconds"] = _index_eta.eta_seconds() if status["running"] else None
        status["speed"] = speed
        return status


@app.post("/reveal")
def reveal_in_explorer(req: RevealRequest) -> dict[str, Any]:
    target = Path(req.path)
    if not target.exists():
        raise HTTPException(status_code=404, detail=f"Path not found: {target}")

    if sys.platform == "win32":
        subprocess.Popen(["explorer", "/select,", str(target)])
    elif sys.platform == "darwin":
        subprocess.Popen(["open", "-R", str(target)])
    else:
        subprocess.Popen(["xdg-open", str(target.parent)])
    return {"ok": True}


def _serve(server: uvicorn.Server) -> None:
    import asyncio

    # Windows' default (proactor) loop closes the listening socket for good when a client hangs up
    # before its connection is accepted (WinError 64): the process lives on but never answers again.
    loop = asyncio.SelectorEventLoop() if sys.platform == "win32" else asyncio.new_event_loop()
    asyncio.set_event_loop(loop)
    try:
        loop.run_until_complete(server.serve())
    finally:
        loop.close()


def main() -> None:
    cfg = load_config()
    _write_startup_status("binding")
    _exit_if_port_taken(cfg.backend_host, cfg.backend_port)  # taken while we were importing?
    has_tty = _is_tty(sys.stderr)
    server = uvicorn.Server(
        uvicorn.Config(
            app,
            host=cfg.backend_host,
            port=cfg.backend_port,
            log_level="info",
            log_config=uvicorn.config.LOGGING_CONFIG if has_tty else None,
        )
    )
    _serve(server)


if __name__ == "__main__":
    main()
