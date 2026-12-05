#!/usr/bin/env bash
# Validate owned paths before staging or artifact writes.
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
kind=build
case "${1:-}" in
  --artifact) kind=artifact; shift;;
  --verification-input) kind=verification-input; shift;;
esac
[[ $# -ge 1 ]] || { printf 'usage: require_build_path.sh [--artifact | --verification-input] <path>...\n' >&2; exit 2; }
if [[ $kind == verification-input ]]; then
  for directory; do
    physical=$(CDPATH= cd -- "$directory" && pwd -P) || exit 1
    case "$physical" in
      "$root/build/package-verify"|"$root/build/package-verify/"*)
        printf 'Verification inputs must be outside build/package-verify: %s\n' "$directory" >&2
        exit 1;;
    esac
  done
  exit 0
fi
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
