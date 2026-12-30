#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
directories=("$root/build/debug/checks" "$root/build/x86_64-linux-gnu-release/checks"
  "$root/build/x86_64-linux-musl-release/checks" "$root/build/fuzz/checks" "$root/build/package-checks")
for directory in "${directories[@]}"; do
  "$root/scripts/require_build_path.sh" "$directory"
done
for directory in "${directories[@]}"; do
  if [[ -d $directory ]]; then find "$directory" -name '*.pass' -type f -delete; fi
done
