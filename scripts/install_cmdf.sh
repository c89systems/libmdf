#!/usr/bin/env sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
if [ -z "${BINDIR:-}" ] && [ -z "${PREFIX:-}" ]; then
  uid=$(id -u)
  if [ "$uid" = 0 ]; then
    PREFIX=/usr/local
  else
    PREFIX="${HOME:?Set HOME, PREFIX or BINDIR for a non-root install}/.local"
  fi
fi
BINDIR=${BINDIR:-"$PREFIX/bin"}
DESTDIR=${DESTDIR:-}
SRC="$ROOT/build/x86_64-linux-musl-release/cmdf"
DST="$DESTDIR$BINDIR/cmdf"

"$ROOT/scripts/require_build_path.sh" "$SRC"
if [ ! -x "$SRC" ]; then
  printf '%s\n' "cmdf has not been built for install; run make build first" >&2
  exit 1
fi
"$ROOT/scripts/check_cmdf_static.sh" "$SRC"

install -d "$(dirname "$DST")"
install -m 0755 "$SRC" "$DST"
printf '%s\n' "$DST"
