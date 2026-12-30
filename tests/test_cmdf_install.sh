#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
work="$root/build/test-cmdf-install"
"$root/scripts/require_build_path.sh" "$work/OFF/install" "$work/ON/install" \
  "$work/OFF.log" "$work/ON.log" "$work/relocated" "$work/installed.elf"
mkdir -p "$work"
runtime_env=$("$root/scripts/bootlin_x86_runtime.sh")
eval "$runtime_env"
for mode in OFF ON; do
  build="$work/$mode"
  rm -rf -- "$build/install"
  cmake -S "$root" -B "$build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$root/cmake/toolchains/x86_64-linux-gnu.cmake" \
    -DCMAKE_INSTALL_PREFIX="$build/install" \
    -DLIBMDF_BUILD_TESTS=OFF -DLIBMDF_BUILD_EXAMPLES=OFF \
    -DLIBMDF_CMDF_STATIC_RUNTIME="$mode" >"$work/$mode.log" 2>&1
  cmake --build "$build" >>"$work/$mode.log" 2>&1
  cmake --install "$build" >>"$work/$mode.log" 2>&1
  test -f "$build/install/lib/libmdf.a"
  if [[ "$mode" == OFF ]]; then
    cmake -DREADELF="$LIBMDF_BOOTLIN_READELF" -DEXECUTABLE="$build/cmdf" \
      -DINTERPRETER="$LIBMDF_BOOTLIN_INTERPRETER" -DRUNTIME_DIR="$LIBMDF_BOOTLIN_RUNTIME_DIR" \
      -P "$root/tests/assert_bootlin_runtime.cmake"
    test ! -e "$build/install/bin/cmdf"
  else
    rm -rf -- "$work/relocated"
    mv "$build/install" "$work/relocated"
    executable="$work/relocated/bin/cmdf"
    # Staged installs can select a target tool without a home directory.
    (
      unset HOME XDG_CACHE_HOME CPKT_TOOLCHAIN_CACHE LIBMDF_READELF CPKT_READELF CMAKE_READELF
      LIBMDF_READELF="$LIBMDF_BOOTLIN_READELF" "$root/scripts/check_cmdf_static.sh" "$executable"
      if LIBMDF_READELF="$LIBMDF_BOOTLIN_READELF" "$root/scripts/check_cmdf_static.sh" "$work/relocated/lib/libmdf.a"; then
        printf 'Static CLI check accepted a library\n' >&2
        exit 1
      fi
      selected=$("$root/scripts/discover_target_tools.sh" --target x86_64-linux-gnu --cache "$build/CMakeCache.txt" readelf)
      [[ "$selected" -ef "$LIBMDF_BOOTLIN_READELF" ]]
    )
    "$LIBMDF_BOOTLIN_READELF" -l -d "$executable" >"$work/installed.elf"
    if grep -E 'INTERP|RPATH|RUNPATH|NEEDED' "$work/installed.elf"; then
      printf 'Installed Linux cmdf must be static\n' >&2
      exit 1
    fi
    "$executable" --version
    printf '# portable\n' | "$executable" -b | grep -q portable
  fi
done
