#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
build="$root/build/lua-release"
dist=${LIBMDF_DIST_DIR:-$root/dist}
dist=${dist%/}
"$root/scripts/require_build_path.sh" "$build"
"$root/scripts/require_build_path.sh" --artifact-directory "$dist"
cmake -S "$root/cmake/lua-package" -B "$build" -G Ninja -DLIBMDF_DIST_DIR="$dist"
cmake --build "$build" --target package
