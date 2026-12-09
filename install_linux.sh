#!/usr/bin/env bash
# Serum Finder for Linux (x86_64): build, install and index, from the project folder.
#
# Put this file in the Serum Finder project folder (next to server.py) and run:
#   bash install_linux.sh                 everything: packages, Python, build, install, indexing
#   bash install_linux.sh --no-deps       skip installing system packages (no sudo)
#   bash install_linux.sh --no-index      install only, index later with --index-only
#   bash install_linux.sh --index-only    only (re)run indexing; it resumes where it stopped
#
# Serum has no native Linux version: Serum 1 / Serum 2 must already run through yabridge (Wine),
# https://github.com/robbert-vdh/yabridge  (Serum then shows up as ~/.vst3/yabridge/Serum.vst3).
#
# Paths are found automatically; override them if needed:
#   SERUM1_PATH=~/.vst3/yabridge/Serum.vst3  SERUM2_PATH=~/.vst3/yabridge/Serum2.vst3 \
#   PRESET_DIRS="/path/to/presets:/another/path"  bash install_linux.sh
#   SF_PYTHON=/usr/bin/python3.12   Python to use (3.10-3.14, 3.12 recommended)
#   VST3_DIR=~/.vst3                where the plugins go
#
# Everything is logged to install_linux.log in the project folder: send it with bug reports.
set -euo pipefail

# ---------------------------------------------------------------- setup
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -f "$SCRIPT_DIR/server.py" && -f "$SCRIPT_DIR/plugin/CMakeLists.txt" ]]; then
    REPO="$SCRIPT_DIR"
elif [[ -f "$PWD/server.py" && -f "$PWD/plugin/CMakeLists.txt" ]]; then
    REPO="$PWD"
else
    echo "Error: put install_linux.sh in the Serum Finder project folder (next to server.py) and run it there." >&2
    exit 1
fi
cd "$REPO"

LOG="$REPO/install_linux.log"
exec > >(tee -a "$LOG") 2>&1
echo
echo "===== Serum Finder Linux install, $(date '+%Y-%m-%d %H:%M:%S') ====="

DO_DEPS=1
DO_BUILD=1
DO_INDEX=1
for arg in "$@"; do
    case "$arg" in
        --no-deps) DO_DEPS=0 ;;
        --no-index) DO_INDEX=0 ;;
        --index-only) DO_DEPS=0; DO_BUILD=0 ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        *) echo "Unknown option: $arg (see --help)" >&2; exit 1 ;;
    esac
done

step() { echo; echo "==> $*"; }
warn() { echo "WARNING: $*" >&2; }
die() { echo; echo "ERROR: $*" >&2; echo "Full log: $LOG" >&2; exit 1; }

[[ "$(uname -s)" == "Linux" ]] || die "this script is for Linux."
[[ "$(uname -m)" == "x86_64" ]] || die "only x86_64 is supported (found $(uname -m)): Serum and yabridge need x86_64."
[[ $EUID -ne 0 ]] || die "do not run this as root (sudo). Run it as your normal user; it asks for sudo itself."
for f in server.py index_library.py requirements.txt models/timbre_encoder_v3.onnx models/basic_pitch_nmp.onnx; do
    [[ -f "$f" ]] || die "missing $f: this is not a complete Serum Finder project folder."
done

VENV="$REPO/.venv"
VENV_PY="$VENV/bin/python3"
BUILD_DIR="$REPO/plugin/build-linux"
VST3_DIR="${VST3_DIR:-$HOME/.vst3}"
DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}"
CONF_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/SerumFinder"
APP_DIR="$DATA_HOME/SerumFinder/app"
export PYTHONUTF8=1 PYTHONIOENCODING=utf-8

stop_backend() {
    # The plugin starts server.py on demand; stop this folder's copy so it picks up the new files.
    pkill -f "$REPO/server.py" >/dev/null 2>&1 || true
    pkill -f "$REPO/index_library.py" >/dev/null 2>&1 || true
}

# ---------------------------------------------------------------- 1. system packages
install_deps() {
    step "1/6 Installing build tools and libraries (asks for your sudo password)"
    command -v sudo >/dev/null 2>&1 || { warn "sudo not found: install the packages listed in this script yourself."; return; }
    if command -v apt-get >/dev/null 2>&1; then
        local ft=libfreetype6-dev
        apt-cache show libfreetype-dev >/dev/null 2>&1 && ft=libfreetype-dev
        sudo apt-get update
        sudo apt-get install -y build-essential cmake ninja-build git pkg-config file curl \
            python3 python3-venv python3-dev \
            libasound2-dev "$ft" libfontconfig1-dev libx11-dev libxcomposite-dev libxcursor-dev \
            libxext-dev libxinerama-dev libxrandr-dev libxrender-dev libglu1-mesa-dev mesa-common-dev \
            libcurl4-openssl-dev \
            || warn "some packages failed to install; the build below shows what is missing."
    elif command -v dnf >/dev/null 2>&1; then
        sudo dnf install -y gcc-c++ make cmake ninja-build git pkgconf-pkg-config file curl \
            python3 python3-devel \
            alsa-lib-devel freetype-devel fontconfig-devel libX11-devel libXcomposite-devel libXcursor-devel \
            libXext-devel libXinerama-devel libXrandr-devel libXrender-devel mesa-libGLU-devel mesa-libGL-devel \
            libcurl-devel \
            || warn "some packages failed to install; the build below shows what is missing."
    elif command -v pacman >/dev/null 2>&1; then
        sudo pacman -S --needed --noconfirm base-devel cmake ninja git pkgconf file curl python \
            alsa-lib freetype2 fontconfig libx11 libxcomposite libxcursor libxext libxinerama libxrandr \
            libxrender glu mesa \
            || warn "some packages failed to install; the build below shows what is missing."
    elif command -v zypper >/dev/null 2>&1; then
        sudo zypper --non-interactive install gcc-c++ make cmake ninja git pkg-config file curl \
            python3 python3-devel \
            alsa-devel freetype2-devel fontconfig-devel libX11-devel libXcomposite-devel libXcursor-devel \
            libXext-devel libXinerama-devel libXrandr-devel libXrender-devel glu-devel Mesa-libGL-devel \
            libcurl-devel \
            || warn "some packages failed to install; the build below shows what is missing."
    else
        warn "unknown package manager. Install yourself: C++ compiler, cmake, git, pkg-config, python3 + venv,"
        warn "and the dev packages of alsa, freetype, fontconfig, X11 (xcomposite xcursor xext xinerama xrandr xrender), GLU."
    fi
}

# ---------------------------------------------------------------- 2. Python
py_ok() {
    "$1" -c 'import sys, struct
v = sys.version_info[:2]
gil = getattr(sys, "_is_gil_enabled", lambda: True)()
import venv, ensurepip
sys.exit(0 if (3, 10) <= v <= (3, 14) and struct.calcsize("P") == 8 and gil else 1)' >/dev/null 2>&1
}

find_python() {
    local c p
    if [[ -n "${SF_PYTHON:-}" ]]; then
        py_ok "$SF_PYTHON" && { echo "$SF_PYTHON"; return 0; }
        return 1
    fi
    for c in python3.12 python3.11 python3.13 python3.10 python3 python3.14; do
        p="$(command -v "$c" 2>/dev/null)" || continue
        if py_ok "$p"; then echo "$p"; return 0; fi
    done
    # No usable system Python: uv (https://docs.astral.sh/uv/) can provide one without root.
    if command -v uv >/dev/null 2>&1; then
        uv python install 3.12 >&2 && p="$(uv python find 3.12)" && py_ok "$p" && { echo "$p"; return 0; }
    fi
    return 1
}

setup_python() {
    step "2/6 Python environment ($VENV)"
    if [[ -x "$VENV_PY" ]] && py_ok "$VENV_PY"; then
        echo "    reusing the existing environment ($("$VENV_PY" --version))"
    else
        local base
        base="$(find_python)" || die "no usable Python found. Install Python 3.12 (3.10-3.14 work) with its venv module:
    Debian/Ubuntu: sudo apt install python3 python3-venv     Fedora: sudo dnf install python3
    Arch: sudo pacman -S python
  or install uv (https://docs.astral.sh/uv/) and run this script again; or set SF_PYTHON=/path/to/python3."
        echo "    using $base ($("$base" --version))"
        rm -rf "$VENV"
        "$base" -m venv "$VENV" || die "could not create the Python environment (on Debian/Ubuntu: sudo apt install python3-venv)."
    fi
    echo "    installing Python packages (first time: several hundred MB, 5-15 min)"
    "$VENV_PY" -X utf8 -m pip install --disable-pip-version-check --upgrade pip
    # CPU build of torch: the PyPI default pulls ~3 GB of CUDA libraries the backend never uses.
    "$VENV_PY" -X utf8 -m pip install --disable-pip-version-check --prefer-binary \
        --extra-index-url https://download.pytorch.org/whl/cpu -r requirements.txt \
        || die "installing the Python packages failed (see the pip error above)."
    "$VENV_PY" -X utf8 -c "import numpy, librosa, soundfile, torch, transformers, onnxruntime, dawdreamer, pedalboard, fastapi, uvicorn, serum2_preset_loader, dotenv, multipart" \
        || die "the Python packages installed but do not import (see the error above)."
    echo "    Python packages OK"
}

# ---------------------------------------------------------------- 3. build
cmake_ok() {
    command -v cmake >/dev/null 2>&1 || return 1
    local v
    v="$(cmake --version | head -1 | grep -oE '[0-9]+\.[0-9]+' | head -1)"
    [[ "$(printf '%s\n3.22\n' "$v" | sort -V | head -1)" == "3.22" ]]
}

build_plugins() {
    step "3/6 Building the plugins (first time: 10-30 min, downloads JUCE)"
    if ! cmake_ok; then
        echo "    cmake 3.22+ not found, installing it into the Python environment"
        "$VENV_PY" -m pip install --disable-pip-version-check cmake ninja || die "could not get cmake."
        export PATH="$VENV/bin:$PATH"
    fi
    command -v git >/dev/null 2>&1 || die "git is needed to download JUCE (install git and run again)."
    local gen=()
    command -v ninja >/dev/null 2>&1 && gen=(-G Ninja)
    if [[ -f "$BUILD_DIR/CMakeCache.txt" ]] && ! grep -q "^CMAKE_HOME_DIRECTORY:INTERNAL=$REPO/plugin$" "$BUILD_DIR/CMakeCache.txt"; then
        rm -rf "$BUILD_DIR"  # folder was moved: CMake refuses an old cache
    fi
    # Compiling with LTO takes ~1.5 GB per job: do not run more jobs than memory allows.
    local cpus mem_gb jobs
    cpus="$(nproc 2>/dev/null || echo 2)"
    mem_gb="$(awk '/MemAvailable/ {printf "%d", $2 / 1024 / 1024}' /proc/meminfo 2>/dev/null || echo 4)"
    jobs=$(( mem_gb * 2 / 3 ))
    (( jobs < 1 )) && jobs=1
    (( jobs > cpus )) && jobs=$cpus
    cmake -S plugin -B "$BUILD_DIR" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release -DFETCHCONTENT_BASE_DIR="$REPO/plugin/_deps" \
        || die "CMake configuration failed (usually a missing -dev package, see above)."
    cmake --build "$BUILD_DIR" --config Release --parallel "$jobs" \
        --target SerumFinder_VST3 SerumFinderCapture_VST3 SerumFinder_Standalone \
        || die "the build failed (see the compiler error above)."
}

locate() {
    local c
    for c in "$BUILD_DIR/$1_artefacts/Release/$2" "$BUILD_DIR/$1_artefacts/$2"; do
        [[ -e "$c" ]] && { echo "$c"; return 0; }
    done
    die "built file not found: $BUILD_DIR/$1_artefacts/.../$2"
}

# ---------------------------------------------------------------- 4. install
install_plugins() {
    step "4/6 Installing the plugins and the desktop app"
    local vst3 capture app
    vst3="$(locate SerumFinder "VST3/Serum Finder.vst3")"
    capture="$(locate SerumFinderCapture "VST3/Serum Finder Capture.vst3")"
    app="$(locate SerumFinder "Standalone/Serum Finder")"
    stop_backend

    mkdir -p "$VST3_DIR"
    rm -rf "$VST3_DIR/Serum Finder.vst3" "$VST3_DIR/Serum Finder Capture.vst3"
    cp -R "$vst3" "$VST3_DIR/"
    cp -R "$capture" "$VST3_DIR/"
    echo "    $VST3_DIR/Serum Finder.vst3"
    echo "    $VST3_DIR/Serum Finder Capture.vst3"

    mkdir -p "$APP_DIR"
    cp "$app" "$APP_DIR/Serum Finder.new"
    chmod 755 "$APP_DIR/Serum Finder.new"
    mv -f "$APP_DIR/Serum Finder.new" "$APP_DIR/Serum Finder"  # replaces it even while it is running
    local icon="$DATA_HOME/icons/hicolor/256x256/apps/serum-finder.png"
    mkdir -p "$(dirname "$icon")" "$DATA_HOME/applications"
    cp plugin/Resources/app-icon.png "$icon" 2>/dev/null || true
    cat > "$DATA_HOME/applications/serum-finder.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Serum Finder
Comment=Find Serum presets by sound
Exec="$APP_DIR/Serum Finder"
Path=$APP_DIR
Icon=$icon
Terminal=false
Categories=AudioVideo;Audio;
EOF
    echo "    desktop app: $APP_DIR/Serum Finder (also in your applications menu)"
}

# ---------------------------------------------------------------- 5. configuration
write_config() {
    step "5/6 Finding Serum and your presets"
    mkdir -p "$CONF_DIR"
    # backend.json tells the plugin where the backend lives (the plugin starts it on demand).
    "$VENV_PY" -X utf8 - "$REPO" "$VENV_PY" "$CONF_DIR/backend.json" <<'PY'
import json, sys
from pathlib import Path
root, py, out = Path(sys.argv[1]), sys.argv[2], Path(sys.argv[3])
data = {
    "project_root": str(root),
    "python_exe": py,
    "pythonw_exe": py,
    "server_script": str(root / "server.py"),
    "host": "127.0.0.1",
    "port": 8765,
}
out.write_text(json.dumps(data, indent=2), encoding="utf-8")
print(f"    {out}")
PY

    # config.json: Serum paths + preset folders. Keeps an existing config's other settings.
    "$VENV_PY" -X utf8 - "$REPO/config.json" <<'PY'
import json, os, sys
from pathlib import Path

cfg_path = Path(sys.argv[1])
home = Path.home()
try:
    cfg = json.loads(cfg_path.read_text(encoding="utf-8-sig")) if cfg_path.exists() else {}
except Exception:
    cfg = {}
if not isinstance(cfg, dict):
    cfg = {}

def first(paths):
    return next((p for p in paths if p.exists()), None)

roots = [home / ".vst3" / "yabridge", home / ".vst3", Path("/usr/local/lib/vst3"), Path("/usr/lib/vst3")]
subs = ["", "Xfer", "Xfer Records"]
# VST3 only: the renderer cannot load a yabridge VST2 (.so) wrapper.
found_s1 = first([r / s / "Serum.vst3" for r in roots for s in subs])
found_s2 = first([r / s / "Serum2.vst3" for r in roots for s in subs])

def pick(env_name, key, found):
    env = os.environ.get(env_name, "").strip()
    if env:
        p = Path(os.path.expanduser(env))
        if not p.exists():
            print(f"    WARNING: {env_name}={env} does not exist")
        return str(p)
    old = str(cfg.get(key) or "")
    if old and Path(old).exists():
        return old
    return str(found) if found else ""

s1 = pick("SERUM1_PATH", "serum1_plugin_path", found_s1)
s2 = pick("SERUM2_PATH", "serum2_plugin_path", found_s2)

def count(folder):
    n1 = n2 = 0
    for _dirpath, _dirs, files in os.walk(folder):
        for f in files:
            fl = f.lower()
            if fl.endswith(".fxp"):
                n1 += 1
            elif fl.endswith(".serumpreset"):
                n2 += 1
    return n1, n2

def library(path, name=None):
    n1, n2 = count(path)
    return {"name": name or path.name, "synth": "serum2" if n2 > n1 else "serum1", "path": str(path), "enabled": True}, n1 + n2

libs = []
env_dirs = os.environ.get("PRESET_DIRS", "").strip()
if env_dirs:
    for d in env_dirs.split(":"):
        p = Path(os.path.expanduser(d.strip()))
        if p.is_dir():
            libs.append(library(p))
        elif d.strip():
            print(f"    WARNING: preset folder {p} does not exist")
elif cfg.get("preset_libraries"):
    for lib in cfg["preset_libraries"]:
        p = Path(str(lib.get("path", "")))
        if p.is_dir():
            entry, n = library(p, lib.get("name"))
            entry["enabled"] = bool(lib.get("enabled", True))
            libs.append((entry, n))
if not libs and not env_dirs:
    # Nothing configured (or a config from another computer): Serum under Wine keeps presets in
    # the prefix's Documents folder.
    docs = [home / "Documents"]
    prefixes = [Path(os.environ["WINEPREFIX"])] if os.path.isabs(os.environ.get("WINEPREFIX", "")) else []
    prefixes.append(home / ".wine")
    for prefix in prefixes:
        users = prefix / "drive_c" / "users"
        if users.is_dir():
            for u in sorted(users.iterdir()):
                docs += [u / "Documents", u / "My Documents"]
    for sub, name in (("Serum Presets", "Serum 1 Presets"), ("Serum 2 Presets", "Serum 2 Presets")):
        d = first([doc / "Xfer" / sub / "Presets" for doc in docs])
        if d is not None:
            libs.append(library(d, name))

cfg["serum1_plugin_path"] = s1
cfg["serum2_plugin_path"] = s2
cfg["preset_libraries"] = [entry for entry, _n in libs]
cfg_path.write_text(json.dumps(cfg, indent=2, ensure_ascii=False), encoding="utf-8")

print(f"    Serum 1: {s1 or 'NOT FOUND'}")
print(f"    Serum 2: {s2 or 'NOT FOUND'}")
if libs:
    for entry, n in libs:
        print(f"    presets: {entry['path']} ({n} presets)")
else:
    print("    presets: NO FOLDER FOUND")
print(f"    written to {cfg_path}")
PY
}

# ---------------------------------------------------------------- Linux fix for the renderer
patch_renderer() {
    # In this version src/renderer.py turns Serum.vst3 into the .so inside it on Linux, and then
    # rejects that file type, so nothing can be indexed. Load the .vst3 folder itself, as on macOS.
    # Changes only this copy of the project; does nothing once the project has the fix.
    "$VENV_PY" -X utf8 - "$REPO/src/renderer.py" <<'PY'
import sys
from pathlib import Path
p = Path(sys.argv[1])
raw = p.read_bytes().decode("utf-8")
CRLF, LF = chr(13) + chr(10), chr(10)
crlf = CRLF in raw
text = raw.replace(CRLF, LF)
old = """        else:
            linux_dir = plugin_path / "Contents" / "x86_64-linux"
            if linux_dir.is_dir():
                matches = sorted(linux_dir.glob("*.so"))
                if matches:
                    return matches[0]
"""
new = """        else:
            # Linux: pedalboard and DawDreamer load the .vst3 bundle folder itself, as on macOS
            return plugin_path
"""
if text.count(old) == 1:
    text = text.replace(old, new)
    p.write_bytes((text.replace(LF, CRLF) if crlf else text).encode("utf-8"))
    print("    src/renderer.py: Linux plugin loading fixed")
PY
}

# ---------------------------------------------------------------- 6. indexing
serum_loads() {
    # Indexing renders every preset through Serum; load it once the same way the indexer does.
    local kind="$1" path="$2"
    echo "    loading $path through yabridge (can take a minute the first time)"
    timeout 300 "$VENV_PY" -X utf8 - "$kind" "$path" <<'PY'
import sys
from pathlib import Path
from src.renderer import BatchHostSession
session = BatchHostSession(synth_kind=sys.argv[1], plugin_path=Path(sys.argv[2]))
print(f"    OK: {sys.argv[1]} loaded ({session._mode})")
PY
}

run_index() {
    step "6/6 Indexing your presets (can take hours for big libraries; Ctrl+C is safe, run --index-only to continue)"
    local s1 s2 nlibs
    s1="$("$VENV_PY" -c 'import json; print(json.load(open("config.json")).get("serum1_plugin_path", ""))')"
    s2="$("$VENV_PY" -c 'import json; print(json.load(open("config.json")).get("serum2_plugin_path", ""))')"
    nlibs="$("$VENV_PY" -c 'import json; print(len(json.load(open("config.json")).get("preset_libraries", [])))')"
    if [[ -z "$s1" && -z "$s2" ]]; then
        warn "Serum was not found, so presets cannot be indexed. Set up Serum with yabridge, then run:"
        warn "  SERUM1_PATH=/path/to/Serum.vst3 bash install_linux.sh --index-only"
        return
    fi
    if [[ "$nlibs" == "0" ]]; then
        warn "no preset folder was found. Run with your folder(s):"
        warn "  PRESET_DIRS=\"/path/to/Serum Presets/Presets\" bash install_linux.sh --index-only"
        return
    fi
    local ok=0
    if [[ -n "$s1" ]]; then
        if serum_loads serum1 "$s1"; then ok=1; else warn "Serum 1 could not be loaded from $s1 (error above): its presets will fail."; fi
    fi
    if [[ -n "$s2" ]]; then
        if serum_loads serum2 "$s2"; then ok=1; else warn "Serum 2 could not be loaded from $s2 (error above): its presets will fail."; fi
    fi
    if (( ok == 0 )); then
        die "Serum could not be loaded outside a DAW, so indexing cannot work on this machine.
  Send install_linux.log to the developer. The plugin is installed, but it finds nothing without an index."
    fi
    stop_backend
    nice -n 10 "$VENV_PY" -X utf8 index_library.py || die "indexing stopped with an error (see above). Run 'bash install_linux.sh --index-only' to continue."
}

# ---------------------------------------------------------------- main
if (( DO_DEPS )); then install_deps; else echo "(skipping system packages)"; fi
if (( DO_BUILD )); then
    setup_python
    build_plugins
    install_plugins
    patch_renderer
    write_config
else
    [[ -x "$VENV_PY" ]] || die "not installed yet: run 'bash install_linux.sh' first."
    patch_renderer
    if [[ -n "${SERUM1_PATH:-}${SERUM2_PATH:-}${PRESET_DIRS:-}" ]]; then write_config; fi
fi
if (( DO_INDEX )); then run_index; else echo; echo "(skipping indexing: run 'bash install_linux.sh --index-only' later)"; fi

echo
echo "===== Done ====="
echo "Open your DAW (Bitwig, Reaper, Ardour, Renoise, ...), rescan VST3 plugins and load \"Serum Finder\""
echo "as an instrument. Without a DAW: start \"Serum Finder\" from your applications menu."
echo "Keep this folder ($REPO): the plugin runs its backend from here."
echo "Problems? Send $LOG and ~/.config/SerumFinder/server.log"
