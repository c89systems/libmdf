#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
binary="$root/build/x86_64-linux-musl-release/cmdf"
"$root/scripts/require_build_path.sh" "$binary"
"$root/scripts/require_build_path.sh" --toolchain-cache
"$root/scripts/cpkt-toolchains.sh" ensure x86_64-linux-musl
"$root/scripts/build.sh" x86_64-linux-musl-release --target cmdf
"$root/scripts/check_cmdf_static.sh" "$binary"
printf '%s\n' "$binary"
