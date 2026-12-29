#!/usr/bin/env bash
# The unmodified cpkt resolver reports the wrapper's usable SDK. Check identity
# at each libmdf consumer before accepting a tool or running the smoke build.
set -euo pipefail
[[ -v OSXCROSS_SDKROOT ]] || exit 0
reported=${1:?missing discovered Darwin sysroot}
requested=$OSXCROSS_SDKROOT
# Parent aliases are fine. The final SDK name selects the version even
# when that directory is a symlink, so resolving the whole path loses data.
if [[ $requested != /* || ! -d $requested || ! -d $reported ||
      $(basename -- "$requested") != "$(basename -- "$reported")" ||
      ! $(dirname -- "$requested") -ef $(dirname -- "$reported") ]]; then
  printf 'OSXCROSS_SDKROOT=%q does not match the discovered Darwin SDK %q\n' "$requested" "$reported" >&2
  exit 1
fi
