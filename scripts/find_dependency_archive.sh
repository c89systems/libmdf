#!/usr/bin/env bash
# A renamed archive in a read-only dependency cache is usable in place.
set -euo pipefail
scripts=$(dirname -- "$0")
source "$scripts/cpkt-archive-cache.sh"
for candidate in "$1"/*; do
  [[ -f "$candidate" ]] || continue
  case "${candidate##*/}" in .*|*.tmp|*.tmp.*|*.part-*) continue ;; esac
  # The preferred path has already been checked. A renamed symlink
  # can have a different owner, so validate it before reading its target.
  if [[ -L $candidate ]]; then
    "$scripts/require_build_path.sh" --dependency-cache "$3" "$4" "$candidate"
  fi
  actual=$(cpkt_cached_archive_sha256 "$candidate")
  [[ $actual == "$2" ]] || continue
  printf '%s' "$candidate"
  break
done
