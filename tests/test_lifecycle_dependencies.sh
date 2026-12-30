#!/usr/bin/env bash
# Exercise Lua against supported build layouts and inspect the installed CLI.
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
work="$root/build/test-lifecycle-dependencies"
mkdir -p "$work/shared" "$work/layout"
cmake --preset debug -S "$root" -B "$work/shared" -DLIBMDF_BUILD_STATIC=OFF -DLIBMDF_BUILD_HOST_TESTS=OFF > "$work/shared.log" 2>&1
cmake --build "$work/shared" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-2}" \
  --target lua-sdk libmdf_lua_core lua test_destination_policy >> "$work/shared.log" 2>&1
ctest --test-dir "$work/shared" -R '^lua_(destination_policy|runtime)$' \
  --output-on-failure --stop-on-failure --no-tests=error -j1 >> "$work/shared.log" 2>&1
cmake --preset debug -S "$root" -B "$work/layout" -DLIBMDF_BUILD_HOST_TESTS=OFF \
  -DCMAKE_INSTALL_LIBDIR=lib64 -DCMAKE_INSTALL_INCLUDEDIR=api/include \
  -DLIBMDF_INSTALL_BINARY=ON -DLIBMDF_CMDF_STATIC_RUNTIME=ON > "$work/layout.log" 2>&1
cmake --build "$work/layout" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-2}" \
  --target libmdf_lua_core lua lua-cli test_destination_policy cmdf cmdf_test_runtime >> "$work/layout.log" 2>&1
ctest --test-dir "$work/layout" -R '^(c89_cli|lua_(smoke|destination_policy|cli_destination_policy|runtime))$' \
  --output-on-failure --stop-on-failure --no-tests=error -j1 >> "$work/layout.log" 2>&1
nm=$("$root/scripts/discover_target_tools.sh" --cache "$work/layout/CMakeCache.txt" nm)
cmake --install "$work/layout" --component cli --prefix "$work/cli-install" >> "$work/layout.log" 2>&1
test -x "$work/cli-install/bin/cmdf.lua"
"$nm" "$work/cli-install/bin/cmdf" > "$work/installed-symbols.txt"
if grep -q ' configure_test_worker_stack$' "$work/installed-symbols.txt"; then
  printf 'Installed cmdf contains the worker-stack test initializer\n' >&2
  exit 1
fi
