#!/usr/bin/env bash
# Validate owned paths before staging or artifact writes.
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
kind=build
shared=
cache=
case "${1:-}" in
  --toolchain-cache)
    if [[ -n ${XDG_CACHE_HOME:-} ]]; then
      shared="${XDG_CACHE_HOME%/}/cpkt/toolchains"
    elif [[ -n ${HOME:-} ]]; then
      shared="${HOME%/}/.cache/cpkt/toolchains"
    fi
    cache=${CPKT_TOOLCHAIN_CACHE:-$shared}
    cache=${cache%/}
    [[ $cache == /* ]] || { printf 'Toolchain cache requires an absolute path\n' >&2; exit 1; }
    kind=toolchain-cache
    set -- "$cache/roots" "$cache/archives" "$cache/locks"
    ;;
  --artifact) kind=artifact; shift;;
  --artifact-directory) kind=artifact-directory; shift;;
  --dependency-cache) kind=local-cache; cache=$2; shared=$3; shift 3;;
  --verification-input) kind=verification-input; shift;;
esac
outside=
if [[ $kind == artifact && ${1:-} == --outside && $# -ge 2 ]]; then
  outside=$2
  shift 2
fi
[[ $# -ge 1 ]] || { printf 'usage: require_build_path.sh [--artifact [--outside <staging>] | --artifact-directory | --dependency-cache <selected> <default> | --verification-input] <path>...\n' >&2; exit 2; }
if [[ -n $cache && $cache == "$shared" && $cache != "$root" && $cache != "$root/"* ]]; then
  # XDG_CACHE_HOME and HOME select a default, not an ownership exemption.
  # Resolve aliases even before provisioning has created the final paths.
  paths=("$cache" "$@")
  if [[ $kind == toolchain-cache ]]; then
    # A shared directory can contain a collection, archive or lock that
    # points back into this checkout. Only direct aliases need resolution.
    for directory; do
      for entry in "$directory"/*; do
        if [[ -L $entry ]]; then paths+=("$entry"); fi
      done
    done
  fi
  # Cache entries may not exist yet. macOS ships a realpath without -m,
  # and Homebrew installs the GNU implementation as grealpath.
  resolver=realpath
  if command -v grealpath >/dev/null 2>&1; then resolver=grealpath; fi
  if ! physical=$("$resolver" -m -- "${paths[@]}"); then
    printf 'Cannot resolve shared cache paths with %s -m. Use GNU realpath (brew install coreutils on macOS).\n' "$resolver" >&2
    exit 1
  fi
  while IFS= read -r entry; do
    if [[ $entry == "$root" || $entry == "$root/"* ]]; then
      printf 'Shared cache resolves inside the checkout: %s\n' "$entry" >&2
      exit 1
    fi
  done <<< "$physical"
  exit 0
fi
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
