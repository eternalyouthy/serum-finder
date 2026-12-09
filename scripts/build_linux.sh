#!/usr/bin/env bash
set -euo pipefail

# Build Serum Finder (VST3 + desktop app), Serum Finder Capture (VST3) and SerumFinderSetup for
# Linux x86_64, then pack dist/linux/SerumFinder-Linux-x86_64.tar.gz:
#   SerumFinder-Linux/SerumFinderSetup   setup wizard (reads payload.zip from its own folder)
#   SerumFinder-Linux/payload.zip        plugins, desktop app, models, Python backend
#   SerumFinder-Linux/README-Linux.txt
# Build on the oldest distro you want to support: the binaries need that glibc or newer
# (CI builds on Ubuntu 22.04, glibc 2.35).
#
# Debian / Ubuntu build dependencies:
#   sudo apt-get install build-essential cmake ninja-build python3 libasound2-dev libjack-jackd2-dev \
#     libfreetype-dev libfontconfig1-dev libx11-dev libxcomposite-dev libxcursor-dev libxext-dev \
#     libxinerama-dev libxrandr-dev libxrender-dev libglu1-mesa-dev mesa-common-dev
#
# Env: BUILD_DIR (default plugin/build-linux), OUT_DIR (default dist/linux), DEPS_DIR, JOBS

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

if [[ "$(uname -s)" != "Linux" ]]; then
    echo "Error: scripts/build_linux.sh must be run on Linux." >&2
    exit 1
fi

BUILD_DIR="${BUILD_DIR:-plugin/build-linux}"
OUT_DIR="${OUT_DIR:-dist/linux}"
DEPS_DIR="${DEPS_DIR:-plugin/_deps}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
PKG_NAME="SerumFinder-Linux"
TARBALL="${OUT_DIR}/SerumFinder-Linux-x86_64.tar.gz"

CMAKE_GEN_ARGS=()
if command -v ninja >/dev/null 2>&1; then
    CMAKE_GEN_ARGS=(-G Ninja)
fi

echo "==> Configuring CMake (Linux $(uname -m))"
cmake -S plugin -B "${BUILD_DIR}" \
    "${CMAKE_GEN_ARGS[@]}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DFETCHCONTENT_BASE_DIR="${DEPS_DIR}"

echo "==> Stage 1: Building Serum Finder VST3 + desktop app and Serum Finder Capture VST3"
cmake --build "${BUILD_DIR}" --config Release \
    --target SerumFinder_VST3 SerumFinder_Standalone SerumFinderCapture_VST3 \
    --parallel "${JOBS}"

echo "==> Stage 2: Packing payload & building SerumFinderSetup"
cmake --build "${BUILD_DIR}" --config Release --target SerumFinderSetup --parallel "${JOBS}"

# $1 = CMake target (artefacts folder), $2 = path inside it
locate() {
    local target="$1" sub="$2"
    local c
    for c in "${BUILD_DIR}/${target}_artefacts/Release/${sub}" "${BUILD_DIR}/${target}_artefacts/${sub}"; do
        if [[ -e "$c" ]]; then
            echo "$c"
            return
        fi
    done
    echo "Error: ${sub} not found under ${BUILD_DIR}/${target}_artefacts" >&2
    exit 1
}

VST3_BUNDLE="$(locate SerumFinder "VST3/Serum Finder.vst3")"
APP_BIN="$(locate SerumFinder "Standalone/Serum Finder")"
CAPTURE_VST3_BUNDLE="$(locate SerumFinderCapture "VST3/Serum Finder Capture.vst3")"
SETUP_BIN="$(locate SerumFinderSetup "SerumFinderSetup")"
PAYLOAD_ZIP="$(dirname "$SETUP_BIN")/payload.zip"
if [[ ! -f "$PAYLOAD_ZIP" ]]; then
    echo "Error: payload.zip was not copied next to ${SETUP_BIN}" >&2
    exit 1
fi

echo "==> Stage 3: Verifying binaries & payload"
for bin in "${VST3_BUNDLE}/Contents/x86_64-linux/Serum Finder.so" \
           "${CAPTURE_VST3_BUNDLE}/Contents/x86_64-linux/Serum Finder Capture.so" \
           "$APP_BIN" "$SETUP_BIN"; do
    if [[ ! -f "$bin" ]]; then
        echo "Error: missing ${bin}" >&2
        exit 1
    fi
    file -b "$bin" | grep -q "ELF 64-bit" || { echo "Error: ${bin} is not a 64-bit ELF" >&2; exit 1; }
    # Highest glibc symbol version each binary needs: users need this glibc or newer.
    glibc="$(objdump -T "$bin" 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1 || true)"
    echo "    $(basename "$bin"): $(file -b "$bin" | cut -d, -f1-2), needs ${glibc:-unknown}"
done

python3 - "$PAYLOAD_ZIP" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "r") as zf:
    names = set(zf.namelist())
assert "payload_version.txt" in names, "missing payload_version.txt"
assert "models/timbre_encoder_v3.onnx" in names, "missing timbre_encoder_v3.onnx"
assert "models/basic_pitch_nmp.onnx" in names, "missing basic_pitch_nmp.onnx"
assert "server.py" in names and "requirements.txt" in names, "missing backend files"
assert "Serum Finder.vst3/Contents/x86_64-linux/Serum Finder.so" in names, "VST3 in payload.zip has no Linux binary"
assert "Serum Finder Capture.vst3/Contents/x86_64-linux/Serum Finder Capture.so" in names, "Capture VST3 has no Linux binary"
assert "Serum Finder" in names, "desktop app (Serum Finder) missing from payload.zip"
bad = [n for n in names
       if "x86_64-win" in n or "/Contents/MacOS/" in n
       or n.lower().endswith((".exe", ".dll", ".pdb", ".ico", ".icns", "desktop.ini"))
       or n.split("/")[0].endswith((".component", ".app"))]
assert not bad, f"Windows / macOS artifacts leaked into the Linux payload.zip: {bad[:10]}"
print(f"    payload.zip: {len(names)} entries")
PY

echo "==> Stage 4: Packaging ${TARBALL}"
rm -rf "${OUT_DIR}"
STAGE="${OUT_DIR}/${PKG_NAME}"
mkdir -p "$STAGE"
cp "$SETUP_BIN" "${STAGE}/SerumFinderSetup"
chmod 755 "${STAGE}/SerumFinderSetup"
cp "$PAYLOAD_ZIP" "${STAGE}/payload.zip"
cp -R "$VST3_BUNDLE" "${OUT_DIR}/Serum Finder.vst3"
cp -R "$CAPTURE_VST3_BUNDLE" "${OUT_DIR}/Serum Finder Capture.vst3"

cat > "${STAGE}/README-Linux.txt" <<'TXT'
Serum Finder for Linux (x86_64, experimental)
==============================================

Serum has no native Linux version. Serum Finder renders your presets through Serum, so Serum 1
and / or Serum 2 must already run on this machine through yabridge (Wine):
https://github.com/robbert-vdh/yabridge  (Serum then shows up as ~/.vst3/yabridge/Serum.vst3)

You also need:
- Python 3.12 (3.10-3.14 work) with its venv module.
    Debian / Ubuntu:  sudo apt install python3 python3-venv
    Fedora:           sudo dnf install python3
    Arch:             sudo pacman -S python
- A desktop with X11 or XWayland. glibc 2.35 or newer (Ubuntu 22.04+, Debian 12+, Fedora 36+).

Install
1. Extract this folder anywhere and run:   ./SerumFinderSetup
2. Check the Serum paths (yabridge wrappers in ~/.vst3/yabridge) and your preset folders. Presets
   are usually in the Wine prefix: ~/.wine/drive_c/users/<you>/Documents/Xfer/Serum Presets/Presets
3. Click Install. The plugins go to ~/.vst3 (Serum Finder.vst3, Serum Finder Capture.vst3), the
   backend, models and a Python venv to ~/.local/share/SerumFinder, and "Serum Finder" appears in
   your applications menu. The first install downloads several hundred MB of Python packages.
4. Keep the window open while it indexes your presets, then load "Serum Finder" as a VST3
   instrument in your DAW (Bitwig, Reaper, Ardour, Renoise, ...).

Recording the computer's audio output in the desktop app is Windows-only; on Linux use the
"Serum Finder Capture" effect in your DAW, or drop an audio file into Serum Finder.

When something fails, send these with your report:
- the output of ./SerumFinderSetup started from a terminal
- ~/.config/SerumFinder/server.log
TXT

tar -C "${OUT_DIR}" -czf "${TARBALL}" "${PKG_NAME}"
echo "==> Done: ${TARBALL}"
ls -lh "${TARBALL}"
