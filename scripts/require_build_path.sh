#!/usr/bin/env bash
# Validate owned paths before staging or artifact writes.
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
kind=build
case "${1:-}" in
  --toolchain-cache)
    shared=
    if [[ -n ${XDG_CACHE_HOME:-} ]]; then
      shared="${XDG_CACHE_HOME%/}/cpkt/toolchains"
    elif [[ -n ${HOME:-} ]]; then
      shared="${HOME%/}/.cache/cpkt/toolchains"
    fi
    cache=${CPKT_TOOLCHAIN_CACHE:-$shared}
    cache=${cache%/}
    [[ $cache == /* ]] || { printf 'Toolchain cache requires an absolute path\n' >&2; exit 1; }
    if [[ $cache == "$shared" ]]; then exit 0; fi
    kind=toolchain-cache
    set -- "$cache/roots" "$cache/archives" "$cache/locks"
    ;;
  --artifact) kind=artifact; shift;;
  --artifact-directory) kind=artifact-directory; shift;;
  --local-cache) kind=local-cache; shift;;
  --verification-input) kind=verification-input; shift;;
esac
outside=
if [[ $kind == artifact && ${1:-} == --outside && $# -ge 2 ]]; then
  outside=$2
  shift 2
fi
[[ $# -ge 1 ]] || { printf 'usage: require_build_path.sh [--artifact [--outside <staging>] | --artifact-directory | --local-cache | --verification-input] <path>...\n' >&2; exit 2; }
if [[ $kind == verification-input ]]; then
  for directory; do
    # Follow symlinks before ".." just as the archive reads do. Logical
    # cd can otherwise hide an input inside the scratch about to be reset.
    physical=$(CDPATH= cd -P -- "$directory" && pwd -P) || exit 1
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
    build:"$root"/build/*|artifact:"$root"/build/*|artifact-directory:"$root"/build/*) ;;
    artifact:"$root"/dist|artifact:"$root"/dist/*|artifact-directory:"$root"/dist|artifact-directory:"$root"/dist/*) ;;
    local-cache:"$root"/build/*|local-cache:"$root"/.cache/*) ;;
    toolchain-cache:"$root"/build/*|toolchain-cache:"$root"/.cache/*) ;;
    *) printf 'Expected an owned %s path under %s: %s\n' "$kind" "$root" "$path" >&2; exit 2;;
  esac
  case "/${path#"$root"/}/" in
    *'/../'*|*'/./'*|*'//'*) printf 'Expected a canonical owned path: %s\n' "$path" >&2; exit 2;;
  esac
  if [[ $kind == artifact* ]]; then
    case "$path/" in
      "$root/build/package-source/"*|"$root/build/lua-release/"*|"$root/build/package-verify/"*)
        printf 'Artifact output overlaps packaging staging: %s\n' "$path" >&2; exit 1;;
    esac
    if [[ $path == "$root/build/"* ]]; then
      relative=${path#"$root/build/"}
      case "${relative%%/*}:${relative#*/}/" in
        *-release:package/*) printf 'Artifact output overlaps packaging staging: %s\n' "$path" >&2; exit 1;;
      esac
    fi
    if [[ -n $outside && ( $path == "$outside" || $path == "$outside/"* ) ]]; then
      printf 'Artifact output overlaps packaging staging: %s\n' "$path" >&2; exit 1
    fi
  fi
  ancestor=$path
  while [[ $ancestor != "$root" ]]; do
    [[ ! -L $ancestor ]] || { printf 'Owned path cannot use a symlink: %s\n' "$ancestor" >&2; exit 1; }
    ancestor=${ancestor%/*}
  done
  if [[ $kind == toolchain-cache ]]; then
    # The resolver trusts each collection root and can reuse any archive
    # by digest. Check these entries and locks, leaving toolchain-internal
    # links (such as compiler aliases) to the pinned resolver.
    for entry in "$path"/*; do
      [[ ! -L $entry ]] || { printf 'Local toolchain cache entry cannot be a symlink: %s\n' "$entry" >&2; exit 1; }
    done
  fi
  if [[ $kind == artifact && -e $path && ! -f $path ]]; then
    printf 'Expected a regular artifact file: %s\n' "$path" >&2; exit 1
  fi
  if [[ $kind == artifact-directory && -e $path && ! -d $path ]]; then
    printf 'Expected an artifact directory: %s\n' "$path" >&2; exit 1
  fi
done
