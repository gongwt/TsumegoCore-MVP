#!/usr/bin/env bash
# Install or verify the frozen KataGo v1.18.2 engine for Linux x64 (T3.1).
#
# Thin wrapper around `python3 bench/scripts/katago_setup.py --os linux`; the logic lives there and is
# shared with setup_katago_windows.ps1 / setup_katago_macos.sh.
#
# Install mode downloads the official katago-v1.18.2-cuda12.8-cudnn9.8.0-linux-x64.zip (an AppImage),
# the cuDNN / cuBLAS / NVRTC redistrib archives and the frozen b18c384nbt weights, checks every SHA-256
# against scripts/katago_baseline.json, extracts the AppImage without FUSE, assembles
# <engine-root>/engine and <engine-root>/model, lets the engine report its own version and git revision,
# writes bench/manifests/engine_manifest.linux.json and re-verifies it.
#
#   ./scripts/setup_katago_linux.sh                          # install + freeze the manifest
#   ./scripts/setup_katago_linux.sh --verify-only            # re-check manifest, hashes and config locks
#   ./scripts/setup_katago_linux.sh --engine-root ~/tsumego-engine --build-dir build/linux-release
#   ./scripts/setup_katago_linux.sh --backend tensorrt       # source build from the v1.18.2 tag
#
# The engine loads libcublas.so.12 / libcudnn.so.9 / libnvrtc.so.12 from <engine-root>/engine, so a
# launcher starts it with LD_LIBRARY_PATH=<engine-root>/engine. Exit codes: 0 OK, 1 hash, version or
# verification failure, 2 usage or environment error.
set -euo pipefail

os=linux
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(dirname "$here")"
interpreter=''
for candidate in python3 python; do
  if command -v "$candidate" >/dev/null 2>&1; then interpreter="$candidate"; break; fi
done
if [ -z "$interpreter" ]; then
  echo "setup_katago_${os}.sh: Python 3.10+ is required (python3 on PATH)." >&2
  exit 2
fi
if ! "$interpreter" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)'; then
  echo "setup_katago_${os}.sh: Python 3.10 or newer is required (found $("$interpreter" -c 'import sys; print(sys.version.split()[0])'))." >&2
  exit 2
fi

usage() {
  cat >&2 <<EOF
usage: scripts/setup_katago_linux.sh [--verify-only] [--engine-root DIR] [--manifest FILE] [--baseline FILE]
                                      [--backend cuda-cudnn|tensorrt|eigen|opencl-eigen] [--build-dir DIR]
                                      [--compiler TEXT] [--boost-version X.Y.Z] [--processes N] [--queue N]
                                      [--jobs N] [--allow-offline] [--force] [--benchmark] [--hostname]
                                      (--help prints every option with its description)
EOF
  exit "${1:-2}"
}

args=(--os "$os" --created-by "scripts/setup_katago_${os}.sh")
while [ $# -gt 0 ]; do
  case "$1" in
    --verify-only|--allow-offline|--force|--benchmark|--hostname) args+=("$1") ;;
    --engine-root|--manifest|--baseline|--backend|--build-dir|--compiler|--boost-version|--processes|--queue|--jobs)
      [ $# -ge 2 ] || usage
      args+=("$1" "$2")
      shift
      ;;
    -h|--help) exec "$interpreter" "$repo/bench/scripts/katago_setup.py" --help ;;
    *) echo "setup_katago_${os}.sh: unknown argument: $1" >&2; usage ;;
  esac
  shift
done

exec "$interpreter" "$repo/bench/scripts/katago_setup.py" "${args[@]}"
