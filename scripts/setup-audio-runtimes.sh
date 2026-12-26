#!/usr/bin/env bash
# Fetches the pinned whisper.cpp source and sherpa-onnx libraries for Linux and macOS
# and prints the CMake options that use them. The Windows scripts setup-whisper-runtime.ps1
# and setup-sherpa-runtime.ps1 own the pins; update the checksums here when the sherpa pin moves.
set -euo pipefail

scripts="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="${1:-$scripts/../runtime}"
mkdir -p "$root"
root="$(cd "$root" && pwd)"

pin() { awk -F'"' -v name="[string]\$$1 " 'index($0, name) { print $2 }' "$scripts/$2"; }
whisper_revision="$(pin Revision setup-whisper-runtime.ps1)"
sherpa_version="$(pin Version setup-sherpa-runtime.ps1)"
header_checksum="$(pin HeaderSha256 setup-sherpa-runtime.ps1)"

case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) platform=linux-x64-shared checksum=941e4d2617bd6cc7a57c0b5db13d1066cecaf1972c500e885bbfd754d441f4d0 ;;
    Linux-aarch64) platform=linux-aarch64-shared-cpu checksum=e17a7c8a8871863f7d6ea5521d33b1ac9700dbf5ee131772834fbe17a1eced4e ;;
    Darwin-*) platform=osx-universal2-shared checksum=b1bc569a86bedb086561a3545eade4516387938b76c5ad28bbff092e61812e2a ;;
    *) echo "sherpa-onnx has no pinned package for $(uname -s) $(uname -m)" >&2; exit 1 ;;
esac

whisper="$root/whisper.cpp-src"
[ -d "$whisper/.git" ] || git init -q "$whisper"
if [ "$(git -C "$whisper" rev-parse -q --verify HEAD || true)" != "$whisper_revision" ]; then
    git -C "$whisper" fetch -q --depth 1 https://github.com/ggml-org/whisper.cpp.git "$whisper_revision"
    git -C "$whisper" checkout -q --detach FETCH_HEAD
fi

# Downloads $1 to $2 and stops when its SHA-256 is not $3.
download() {
    curl -fsSL -o "$2" "$1"
    local actual
    actual="$( (sha256sum "$2" 2>/dev/null || shasum -a 256 "$2") | cut -d' ' -f1)"
    if [ "$actual" != "$3" ]; then
        echo "checksum mismatch for $1: expected $3, got $actual" >&2
        exit 1
    fi
}

sherpa="$root/sherpa-onnx-v$sherpa_version-$platform"
header="$sherpa/include/sherpa-onnx/c-api/c-api.h"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
if [ ! -d "$sherpa/lib" ]; then
    download "https://github.com/k2-fsa/sherpa-onnx/releases/download/v$sherpa_version/$(basename "$sherpa").tar.bz2" \
        "$work/sherpa.tar.bz2" "$checksum"
    tar -xjf "$work/sherpa.tar.bz2" -C "$root"
fi
if [ ! -f "$header" ]; then
    download "https://raw.githubusercontent.com/k2-fsa/sherpa-onnx/v$sherpa_version/sherpa-onnx/c-api/c-api.h" \
        "$work/c-api.h" "$header_checksum"
    mkdir -p "$(dirname "$header")"
    cp "$work/c-api.h" "$header"
fi

echo "-DINFERDECK_WHISPER_ROOT=$whisper -DINFERDECK_SHERPA_ONNX_ROOT=$sherpa"
