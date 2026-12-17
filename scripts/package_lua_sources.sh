#!/usr/bin/env bash
# CMake owns reuse; this producer stages one declared Lua artifact set.
set -euo pipefail
[[ $# == 3 ]] || { printf 'usage: package_lua_sources.sh <version> <dist> <build>\n' >&2; exit 2; }
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
version=$1 dist=$2 build=$3
name="libmdf-lua-$version"
rock="$build/srcrock"
"$root/scripts/require_build_path.sh" "$build" "$rock"
"$root/scripts/require_build_path.sh" --artifact --outside "$build" \
  "$dist/$name.tar.gz" "$dist/libmdf-$version-1.rockspec" "$dist/libmdf-$version-1.src.rock"
mkdir -p "$dist" "$build"
"$root/scripts/stage_lua_rock_sources.sh" "$version" "$build/stage"
"$root/scripts/archive.sh" "$build/stage" "$name" "$dist/$name.tar.gz"
"$root/scripts/render_release_rockspec.sh" "$dist/libmdf-$version-1.rockspec" "$version"
# Recreate the validated scratch so no stale member can redirect a copy.
rm -rf -- "$rock"
mkdir "$rock"
members=("libmdf-$version-1.rockspec" "$name.tar.gz")
for member in "${members[@]}"; do cp "$dist/$member" "$rock/"; done
rm -f "$dist/libmdf-$version-1.src.rock"
cd "$rock"
chmod 644 "${members[@]}"
TZ=UTC touch -t 198001010000 "${members[@]}"
TZ=UTC zip -Xq "$dist/libmdf-$version-1.src.rock" "${members[@]}"
