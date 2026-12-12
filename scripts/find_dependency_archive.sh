#!/usr/bin/env bash
# A renamed archive in a read-only dependency cache is usable in place.
set -euo pipefail
source "$(dirname -- "$0")/cpkt-archive-cache.sh"
for candidate in "$1"/*; do
  [[ -f "$candidate" && ! -L "$candidate" ]] || continue
  case "${candidate##*/}" in .*|*.tmp|*.tmp.*|*.part-*) continue ;; esac
  actual=$(cpkt_cached_archive_sha256 "$candidate")
  [[ $actual == "$2" ]] || continue
  printf '%s' "$candidate"
  break
done
