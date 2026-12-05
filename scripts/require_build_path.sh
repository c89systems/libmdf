#!/usr/bin/env bash
# Validate owned paths before staging or artifact writes.
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
kind=build
if [[ ${1:-} == --artifact ]]; then kind=artifact; shift; fi
[[ $# -ge 1 ]] || { printf 'usage: require_build_path.sh [--artifact] <owned-path>...\n' >&2; exit 2; }
for path; do
  case "$kind:$path" in
    build:"$root"/build/*|artifact:"$root"/build/*|artifact:"$root"/dist|artifact:"$root"/dist/*) ;;
    *) printf 'Expected an owned %s path under %s: %s\n' "$kind" "$root" "$path" >&2; exit 2;;
  esac
  case "/${path#"$root"/}/" in
    *'/../'*|*'/./'*|*'//'*) printf 'Expected a canonical owned path: %s\n' "$path" >&2; exit 2;;
  esac
  ancestor=$path
  while [[ $ancestor != "$root" ]]; do
    [[ ! -L $ancestor ]] || { printf 'Owned path cannot use a symlink: %s\n' "$ancestor" >&2; exit 1; }
    ancestor=${ancestor%/*}
  done
done
