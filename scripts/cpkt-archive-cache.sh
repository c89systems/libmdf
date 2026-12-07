#!/usr/bin/env bash
case ${BASH_SOURCE[0]} in
  */*) source "${BASH_SOURCE[0]%/*}/require-host-bash.sh" ;;
  *) source ./require-host-bash.sh ;;
esac || exit $?
# Foreground helpers inherit the caller's job group. The caller cancels the whole
# job, not one wrapper PID; process supervision is outside this helper's contract.

# Read immutable caches without a lock on hits. Producers recheck under their
# cache lock before downloading; the caller owns extraction.

cpkt_toolchain_cache_root() {
  local shared= selected
  if [[ -n ${XDG_CACHE_HOME:-} ]]; then
    shared="${XDG_CACHE_HOME%/}/cpkt/toolchains"
  elif [[ -n ${HOME:-} ]]; then
    shared="${HOME%/}/.cache/cpkt/toolchains"
  fi
  selected=${CPKT_TOOLCHAIN_CACHE:-$shared}
  selected=${selected%/}
  if [[ $selected != /* ]]; then
    printf 'cpkt: toolchain cache requires an absolute CPKT_TOOLCHAIN_CACHE, XDG_CACHE_HOME or HOME\n' >&2
    return 1
  fi
  if [[ $selected != "$shared" ]]; then
    "$(dirname -- "${BASH_SOURCE[0]}")/require_build_path.sh" --local-cache \
      "$selected/roots" "$selected/archives" "$selected/locks" || return 1
  fi
  printf '%s\n' "$selected"
}

cpkt_cached_archive_sha256() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum < "$1" | awk '{print $1}'
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 < "$1" | awk '{print $1}'
  else
    printf 'cpkt-archive-cache: sha256sum or shasum is required\n' >&2
    return 1
  fi
}

# Print the first verified candidate, or an empty result on a genuine miss.
cpkt_find_cached_archive() {
  local directory=$1 expected=$2 candidate actual
  for candidate in "$directory"/*; do
    [[ -f "$candidate" && ! -L "$candidate" ]] || continue
    case "${candidate##*/}" in .*|*.tmp|*.tmp.*|*.part-*) continue ;; esac
    actual=$(cpkt_cached_archive_sha256 "$candidate") || return 1
    [[ "$actual" == "$expected" ]] || continue
    printf '%s' "$candidate"
    return 0
  done
}

# Leave a verified destination, or no destination on a genuine miss. Any I/O
# error is fatal: never hide a failed cache reuse behind a network download.
cpkt_restore_cached_archive() (
  local destination=$1 expected=$2 candidate actual temporary
  if [[ -f "$destination" ]]; then
    actual=$(cpkt_cached_archive_sha256 "$destination") || exit 1
    [[ "$actual" != "$expected" ]] || exit 0
    printf 'cpkt-archive-cache: discarding corrupt cached archive: %s\n' "$destination" >&2
    rm -f -- "$destination" || exit 1
  fi
  candidate=$(cpkt_find_cached_archive "$(dirname -- "$destination")" "$expected") || exit 1
  if [[ -n "$candidate" ]]; then
    temporary=$(mktemp "${destination}.tmp.XXXXXXXXXX") || exit 1
    trap 'rm -f -- "$temporary"' EXIT
    trap 'exit 1' HUP INT TERM
    cp -- "$candidate" "$temporary" || exit 1
    actual=$(cpkt_cached_archive_sha256 "$temporary") || exit 1
    if [[ "$actual" != "$expected" ]]; then
      printf 'cpkt-archive-cache: cached archive changed during reuse: %s\n' "$candidate" >&2
      exit 1
    fi
    mv -- "$temporary" "$destination" || exit 1
  fi
  exit 0
)

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
  set -euo pipefail
  cpkt_find_cached_archive "$@"
fi
