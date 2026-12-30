#!/usr/bin/env bash
set -euo pipefail

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
binary=$1
readelf=$("$root/scripts/discover_target_tools.sh" --target x86_64-linux-musl --preset x86_64-linux-musl-release readelf)
headers=$(LC_ALL=C "$readelf" -W -h -l -d "$binary")
if grep -Eq '^[[:space:]]*INTERP[[:space:]]|\(NEEDED\)' <<<"$headers"; then
  printf 'cmdf install binary must be static: %s; run make build\n' "$binary" >&2
  exit 1
fi
if [[ $headers != 'ELF Header:'* ]] ||
   ! grep -Eq '^[[:space:]]*Machine:[[:space:]]+Advanced Micro Devices X86-64$' <<<"$headers" ||
   ! grep -Eq '^[[:space:]]*Type:[[:space:]]+EXEC[[:space:]]' <<<"$headers"; then
  printf 'cmdf install binary must be an x86-64 ELF executable: %s; run make build\n' "$binary" >&2
  exit 1
fi
