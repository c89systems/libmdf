#!/usr/bin/env sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BASE="$ROOT/build/test-cmake-options"
"$ROOT/scripts/require_build_path.sh" "$BASE"

unset CC CFLAGS CPPFLAGS LDFLAGS
export LIBMDF_RELEASE_VERSION=0.2.1

expect_rejected() {
  name=$1
  message=$2
  shift 2
  build="$BASE/$name"
  log="$BASE/$name.log"

  "$ROOT/scripts/require_build_path.sh" "$build" "$log"
  mkdir -p "$(dirname "$log")"
  if cmake -S "$ROOT" -B "$build" -G Ninja -DLIBMDF_BUILD_HOST_TESTS=OFF "$@" >"$log" 2>&1; then
    printf '%s\n' "expected CMake configure to reject $name" >&2
    exit 1
  fi
  grep -q "$message" "$log"
}

expect_configured() {
  name=$1
  shift
  build="$BASE/$name"
  log="$BASE/$name.log"

  "$ROOT/scripts/require_build_path.sh" "$build" "$log"
  mkdir -p "$(dirname "$log")"
  cmake -S "$ROOT" -B "$build" -G Ninja -DLIBMDF_BUILD_HOST_TESTS=OFF "$@" >"$log" 2>&1
}

write_consumer_sources() {
  dir=$1

  "$ROOT/scripts/require_build_path.sh" "$dir/main.c" "$dir/CMakeLists.txt"
  mkdir -p "$dir"
  cat >"$dir/main.c" <<'EOF'
#include <libmdf.h>

int main(void)
{
    mdf_options opts;
    mdf_options_init(&opts);
    return opts.width == 0 && opts.ansi_mode == MDF_ANSI_AUTO && opts.output_fd == -1 ? 0 : 1;
}

EOF

  cat >"$dir/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.24)
project(libmdf_consumer C)
find_package(libmdf ${minimum} CONFIG REQUIRED)
add_executable(consumer main.c)
libmdf_configure_development_runtime(consumer)
if(TARGET libmdf::mdf_static)
  target_link_libraries(consumer PRIVATE libmdf::mdf_static)
elseif(TARGET libmdf::mdf_shared)
  target_link_libraries(consumer PRIVATE libmdf::mdf_shared)
else()
  message(FATAL_ERROR "libmdf package exports no usable library target")
endif()
EOF
}

assert_bootlin_runtime() {
  executable=$1

  runtime_env=$("$ROOT/scripts/bootlin_x86_runtime.sh")
  eval "$runtime_env"
  cmake \
    -DREADELF="$LIBMDF_BOOTLIN_READELF" \
    -DEXECUTABLE="$executable" \
    -DINTERPRETER="$LIBMDF_BOOTLIN_INTERPRETER" \
    -DRUNTIME_DIR="$LIBMDF_BOOTLIN_RUNTIME_DIR" \
    -P "$ROOT/tests/assert_bootlin_runtime.cmake"
}

build_pkg_config_consumer() {
  executable=$1
  shift

  runtime_env=$("$ROOT/scripts/bootlin_x86_runtime.sh")
  eval "$runtime_env"
  "$LIBMDF_BOOTLIN_CC" "$@" \
    "-Wl,--dynamic-linker,$LIBMDF_BOOTLIN_INTERPRETER" \
    "-Wl,--disable-new-dtags,-rpath,$LIBMDF_BOOTLIN_RUNTIME_RPATH"
  assert_bootlin_runtime "$executable"
  "$executable"
}

verify_install_tree() {
  name=$1
  pcdir=$2
  cmakedir=$3
  includedir=$4
  shift
  shift
  shift
  shift
  build="$BASE/$name/build"
  case "$name" in
    static-only|multiarch-libdir|multi-component-include) build="$BASE/static-producer";;
  esac
  install="$BASE/$name/install"
  consumer="$BASE/$name/consumer"
  pkg="$BASE/$name/pkg"
  log="$BASE/$name.log"

  "$ROOT/scripts/require_build_path.sh" "$build" "$install" "$log" \
    "$consumer/build" "$consumer/host-build" "$consumer/host-build.log" "$pkg/consumer"
  rm -rf -- "$install"
  mkdir -p "$BASE/$name"
  cmake -S "$ROOT" -B "$build" -G Ninja -DLIBMDF_BUILD_HOST_TESTS=OFF \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchains/x86_64-linux-gnu.cmake" \
    -DCMAKE_INSTALL_PREFIX="$install" \
    -DCMAKE_INSTALL_LIBDIR="${pcdir%/pkgconfig}" \
    -DCMAKE_INSTALL_INCLUDEDIR="$includedir" \
    -DLIBMDF_BUILD_BINARY=OFF \
    -DLIBMDF_BUILD_TESTS=OFF \
    -DLIBMDF_BUILD_EXAMPLES=OFF \
    -DLIBMDF_BUILD_FUZZERS=OFF \
    "$@" >"$log" 2>&1
  cmake --build "$build" >>"$log" 2>&1
  cmake --install "$build" >>"$log" 2>&1

  test -f "$install/$includedir/libmdf.h"
  test -f "$install/$includedir/libmdf/mdf.h"
  test -f "$install/$cmakedir/libmdfConfig.cmake"
  test -f "$install/$cmakedir/libmdfTargets.cmake"
  test -f "$install/$pcdir/libmdf.pc"
  test -f "$install/share/doc/libmdf/OFL.txt"
  libdir=$(dirname "$install/$pcdir")
  if test -f "$libdir/libmdf.so"; then
    test -f "$libdir/libmdf.so.7"
  fi

  write_consumer_sources "$consumer/src"
  version=$(sed -n 's/^Version: //p' "$install/$pcdir/libmdf.pc")
  major=${version%%.*}
  minor_patch=${version#*.}
  minor=${minor_patch%%.*}
  patch=${version##*.}
  baseline="$major.$minor.0"
  if [ "$major" -gt 0 ]; then baseline="$major.0.0"; fi
  if cmake -S "$consumer/src" -B "$consumer/host-build" -G Ninja \
    -Dlibmdf_DIR="$install/$cmakedir" >"$consumer/host-build.log" 2>&1; then
    printf '%s\n' 'CMake package consumer unexpectedly accepted a host runtime' >&2
    exit 1
  fi
  grep -q 'require a Bootlin CMAKE_TOOLCHAIN_FILE' "$consumer/host-build.log"
  cmake -S "$consumer/src" -B "$consumer/build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchains/x86_64-linux-gnu.cmake" \
    -Dlibmdf_DIR="$install/$cmakedir" "-Dminimum=$baseline" >>"$log" 2>&1
  cmake --build "$consumer/build" >>"$log" 2>&1
  assert_bootlin_runtime "$consumer/build/consumer"
  "$consumer/build/consumer"
  if [ "$name" = static-only ]; then
    reject_consumer_version "$consumer" "$install/$cmakedir" "$major.$minor.$((patch + 1))"
    if [ "$major" -eq 0 ] && [ "$minor" -gt 0 ]; then
      reject_consumer_version "$consumer" "$install/$cmakedir" "0.$((minor - 1)).0"
    fi
  fi

  mkdir -p "$pkg"
  build_pkg_config_consumer "$pkg/consumer" \
    $(PKG_CONFIG_PATH="$install/$pcdir" pkg-config --cflags libmdf) \
    "$consumer/src/main.c" \
    $(PKG_CONFIG_PATH="$install/$pcdir" pkg-config --libs libmdf) \
    -o "$pkg/consumer" \
    "-Wl,-rpath,$libdir" >>"$log" 2>&1
}

reject_consumer_version() {
  "$ROOT/scripts/require_build_path.sh" "$1/build" "$1/version-$3.log"
  if cmake -S "$1/src" -B "$1/build" -G Ninja "-Dlibmdf_DIR=$2" "-Dminimum=$3" >"$1/version-$3.log" 2>&1; then
    printf 'CMake accepted incompatible libmdf baseline %s\n' "$3" >&2
    exit 1
  fi
  grep -Fq "with requested version \"$3\"" "$1/version-$3.log"
  grep -Fq "$2/libmdfConfig.cmake, version:" "$1/version-$3.log"
}

verify_absolute_pkg_config() {
  name=$1
  # Layout changes affect installation metadata, not library object code.
  # Reconfigure the static producer while keeping each installed tree isolated.
  build="$BASE/static-producer"
  install="$BASE/$name/install"
  abs_lib="$BASE/$name/absolute-lib"
  pcdir="$abs_lib/pkgconfig"
  consumer="$BASE/$name/consumer"
  pkg="$BASE/$name/pkg"
  log="$BASE/$name.log"

  "$ROOT/scripts/require_build_path.sh" "$build" "$install" "$abs_lib" "$log" "$pkg/consumer"
  rm -rf -- "$install" "$abs_lib"
  mkdir -p "$BASE/$name"
  cmake -S "$ROOT" -B "$build" -G Ninja -DLIBMDF_BUILD_HOST_TESTS=OFF \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchains/x86_64-linux-gnu.cmake" \
    -DCMAKE_INSTALL_PREFIX="$install" \
    -DCMAKE_INSTALL_LIBDIR="$abs_lib" \
    -DCMAKE_INSTALL_INCLUDEDIR=include \
    -DLIBMDF_BUILD_STATIC=ON \
    -DLIBMDF_BUILD_SHARED=OFF \
    -DLIBMDF_BUILD_BINARY=OFF \
    -DLIBMDF_BUILD_TESTS=OFF \
    -DLIBMDF_BUILD_EXAMPLES=OFF \
    -DLIBMDF_BUILD_FUZZERS=OFF >"$log" 2>&1
  cmake --build "$build" >>"$log" 2>&1
  cmake --install "$build" >>"$log" 2>&1

  test -f "$abs_lib/libmdf.a"
  test -f "$pcdir/libmdf.pc"
  write_consumer_sources "$consumer/src"
  mkdir -p "$pkg"
  build_pkg_config_consumer "$pkg/consumer" \
    $(PKG_CONFIG_PATH="$pcdir" pkg-config --cflags libmdf) \
    "$consumer/src/main.c" \
    $(PKG_CONFIG_PATH="$pcdir" pkg-config --libs libmdf) \
    -o "$pkg/consumer" >>"$log" 2>&1
}

expect_rejected no-libraries 'libmdf requires LIBMDF_BUILD_STATIC or LIBMDF_BUILD_SHARED' \
  -DLIBMDF_BUILD_STATIC=OFF \
  -DLIBMDF_BUILD_SHARED=OFF \
  -DLIBMDF_INSTALL=OFF \
  -DLIBMDF_BUILD_BINARY=OFF \
  -DLIBMDF_BUILD_TESTS=OFF \
  -DLIBMDF_BUILD_EXAMPLES=OFF \
  -DLIBMDF_BUILD_FUZZERS=OFF

expect_configured library-tests-without-cmdf \
  -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchains/x86_64-linux-gnu.cmake" \
  -DLIBMDF_BUILD_STATIC=ON \
  -DLIBMDF_BUILD_SHARED=OFF \
  -DLIBMDF_BUILD_BINARY=OFF \
  -DLIBMDF_BUILD_TESTS=ON \
  -DLIBMDF_BUILD_EXAMPLES=OFF \
  -DLIBMDF_BUILD_FUZZERS=OFF \
  -DLIBMDF_INSTALL=OFF

expect_rejected host-only-libraries 'Linux builds require a Bootlin CMAKE_TOOLCHAIN_FILE' \
  -DLIBMDF_BUILD_BINARY=OFF \
  -DLIBMDF_BUILD_TESTS=OFF \
  -DLIBMDF_BUILD_EXAMPLES=OFF

expect_configured shared-only-internal-tests \
  -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchains/x86_64-linux-gnu.cmake" \
  -DLIBMDF_BUILD_STATIC=OFF \
  -DLIBMDF_BUILD_SHARED=ON \
  -DLIBMDF_BUILD_BINARY=OFF \
  -DLIBMDF_BUILD_TESTS=ON \
  -DLIBMDF_BUILD_EXAMPLES=OFF \
  -DLIBMDF_BUILD_FUZZERS=OFF \
  -DLIBMDF_INSTALL=OFF
cmake --build "$BASE/shared-only-internal-tests" --target test_internal_api

if grep -q -- '-std=c90' "$BASE/library-tests-without-cmdf/build.ninja"; then
  printf '%s\n' 'project targets must not compile through CMake C90 mode' >&2
  exit 1
fi
if ! grep -q -- '-std=c89' "$BASE/library-tests-without-cmdf/build.ninja"; then
  printf '%s\n' 'project targets must compile with explicit C89 mode' >&2
  exit 1
fi

verify_install_tree static-only lib/pkgconfig lib/cmake/libmdf include \
  -DLIBMDF_BUILD_STATIC=ON \
  -DLIBMDF_BUILD_SHARED=OFF

verify_install_tree shared-only lib/pkgconfig lib/cmake/libmdf include \
  -DLIBMDF_BUILD_STATIC=OFF \
  -DLIBMDF_BUILD_SHARED=ON

verify_install_tree static-and-shared lib/pkgconfig lib/cmake/libmdf include \
  -DLIBMDF_BUILD_STATIC=ON \
  -DLIBMDF_BUILD_SHARED=ON

verify_install_tree multiarch-libdir lib/x86_64-linux-gnu/pkgconfig lib/x86_64-linux-gnu/cmake/libmdf include \
  -DCMAKE_INSTALL_LIBDIR=lib/x86_64-linux-gnu \
  -DLIBMDF_BUILD_STATIC=ON \
  -DLIBMDF_BUILD_SHARED=OFF

verify_install_tree multi-component-include lib/pkgconfig lib/cmake/libmdf include/libmdf-sdk \
  -DCMAKE_INSTALL_INCLUDEDIR=include/libmdf-sdk \
  -DLIBMDF_BUILD_STATIC=ON \
  -DLIBMDF_BUILD_SHARED=OFF

verify_absolute_pkg_config absolute-libdir
