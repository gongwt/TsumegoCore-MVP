#!/usr/bin/env bash
# Install or verify the frozen KataGo v1.18.2 engine for macOS Apple Silicon (T3.1).
#
# Thin wrapper around `python3 bench/scripts/katago_setup.py --os macos`; the logic lives there and is
# shared with setup_katago_windows.ps1 / setup_katago_linux.sh.
#
# v1.18.2 publishes no macOS binaries, so install mode builds the engine from the pinned tag commit
# (git clone, `cmake -G Ninja -DUSE_BACKEND=METAL`, target katago), copies the binary plus every
# non-system dylib it needs into <engine-root>/engine, rewrites the load commands to @rpath and ad-hoc
# signs the result, downloads the frozen b18c384nbt weights, checks every SHA-256 against
# scripts/katago_baseline.json, lets the engine report its own version and git revision, writes
# bench/manifests/engine_manifest.macos.json and re-verifies it.
#
# Prerequisites (Compiling.md at tag v1.18.2): Xcode command line tools (AppleClang + Swift >= 5.9) and
# `brew install cmake ninja protobuf abseil libzip`. `--backend eigen` builds the CPU fallback instead
# (`brew install eigen`, plus zlib and libzip).
#
#   ./scripts/setup_katago_macos.sh                 # build from the tag + freeze the manifest
#   ./scripts/setup_katago_macos.sh --verify-only   # re-check manifest, hashes and config locks
#   ./scripts/setup_katago_macos.sh --engine-root ~/tsumego-engine --build-dir build/macos-debug
#
# Exit codes: 0 OK, 1 hash, version or verification failure, 2 usage or environment error.
set -euo pipefail

os=macos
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
usage: scripts/setup_katago_macos.sh [--verify-only] [--engine-root DIR] [--manifest FILE] [--baseline FILE]
                                      [--backend metal|eigen] [--build-dir DIR] [--compiler TEXT]
                                      [--boost-version X.Y.Z] [--processes N] [--queue N] [--jobs N]
                                      [--allow-offline] [--force] [--benchmark] [--hostname]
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
