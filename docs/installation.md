# Installation and linking

Choose a [release](https://github.com/c89systems/libmdf/releases) for your
target. To build and install the CLI from source, see the [README](../README.md).

| File | Contents |
| --- | --- |
| `libmdf-<version>.tar.gz` | Sources for the library, CLI, Lua binding and tests |
| `libmdf-<version>-<target>.tar.gz` | C headers, static and shared libraries, CMake config, pkg-config file and package metadata |
| `cmdf-<version>-<target>.tar.gz` | `bin/cmdf` and `bin/cmdf.lua` |
| `libmdf-lua-<version>.tar.gz` | Lua 5.5 facade and native binding sources |
| `libmdf-<version>-1.rockspec` and `libmdf-<version>-1.src.rock` | LuaRocks build inputs |

SDK and CLI archives include the README, guides, license and JetBrains Mono
attribution under `share/doc/libmdf/` and `share/doc/cmdf/` respectively.
The library embeds the font for self-contained HTML and decks.

Prebuilt targets:

```text
x86_64-linux-gnu
x86_64-linux-musl
aarch64-linux-gnu
aarch64-linux-musl
armhf-linux-gnu
armhf-linux-musl
arm64-apple-darwin
```

Linux `cmdf` binaries are static.

## CMake

After extracting an SDK archive, point CMake at the archive prefix. On Linux,
the consuming project must use its pinned Bootlin CMake toolchain. The SDK does
not export a compiler, ELF interpreter, RPATH, or cache path. Apply the
package's development-runtime helper to every local executable; it selects the
same direct Bootlin runtime policy as libmdf's own examples and tests.

```cmake
find_package(libmdf 0.23 CONFIG REQUIRED)

add_executable(app app.c)
target_link_libraries(app PRIVATE libmdf::mdf_static)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  libmdf_configure_development_runtime(app)
endif()
```

Request the oldest libmdf release your application supports. The installed
CMake package accepts compatible patch releases within the requested 0.x
minor line. The shared-library ABI version is independent of this source
compatibility check.

For example, a native Linux consumer configures with its own lifecycle-owned
Bootlin toolchain and the extracted SDK prefix:

```sh
cmake -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE=/path/to/your-project/cmake/toolchains/x86_64-linux-gnu.cmake \
  -Dlibmdf_DIR=/path/to/libmdf-sdk/lib/cmake/libmdf
cmake --build build
```

Set `libmdf_DIR` directly: the Bootlin toolchain intentionally restricts
package lookup to its sysroot, so `CMAKE_PREFIX_PATH` alone cannot find an SDK
prefix outside that sysroot.

The consuming toolchain must set `LIBMDF_BOOTLIN_LOADER` and
`LIBMDF_BOOTLIN_RUNTIME_RPATH`; `libmdf_configure_development_runtime` rejects
a Linux consumer that has not done so. Do not copy a path from libmdf's pinned
collection into a consumer or release artifact.

The package exports `libmdf::mdf_static` and `libmdf::mdf_shared` when both
library variants are present.

When building from source, the main CMake options are:

```text
LIBMDF_BUILD_STATIC=ON|OFF
LIBMDF_BUILD_SHARED=ON|OFF
LIBMDF_BUILD_BINARY=ON|OFF
LIBMDF_BUILD_EXAMPLES=ON|OFF
LIBMDF_BUILD_TESTS=ON|OFF
LIBMDF_BUILD_FUZZERS=ON|OFF
LIBMDF_INSTALL=ON|OFF
LIBMDF_INSTALL_BINARY=ON|OFF
LIBMDF_CMDF_STATIC_RUNTIME=ON|OFF
```

The project presets and `Makefile` targets are the preferred local entry points
for development and release builds.

On Linux, `cmake --install` excludes the development `cmdf`, whose interpreter
and RPATH refer to the local Bootlin collection. To install the CLI, use
`make install` or configure `LIBMDF_CMDF_STATIC_RUNTIME=ON` together with
`LIBMDF_INSTALL_BINARY=ON`. That executable is fully static and relocatable.

`make install` defaults `PREFIX` to `$HOME/.local` for regular users and
`/usr/local` for root. `BINDIR` defaults to `$(PREFIX)/bin`. Set either variable
in the environment or on the Make command line to override the destination.
Use `DESTDIR` for staging. The installer copies `build/x86_64-linux-musl-release/cmdf`
to `$(DESTDIR)$(BINDIR)/cmdf` without rebuilding it. For a staged install
without `HOME`, set `PREFIX` or `BINDIR`. The static-link check can use
`LIBMDF_READELF` or the target tool from the configured build. Only the
pinned toolchain resolver needs a toolchain cache location.

```sh
make install PREFIX="$HOME/opt"
BINDIR="$HOME/bin" make install
make install PREFIX=/usr DESTDIR="$PWD/stage"
```

## pkg-config

The SDK also ships relocatable pkg-config metadata. On Linux, use it with the
same consuming-project Bootlin compiler and direct ELF runtime policy shown
above; the `.pc` file deliberately contains no local toolchain paths or runtime
link flags. This development-only example assumes the consuming project vendors
the lifecycle resolver and uses an SDK with the usual `lib` directory.

```sh
SDK_PREFIX=/path/to/libmdf-sdk
toolchain_env=$(./scripts/cpkt-toolchains.sh env x86_64-linux-gnu) || exit 1
eval "$toolchain_env"
loader=$(find "$CPKT_TOOLCHAIN_SYSROOT/lib" -maxdepth 1 -type f \
  \( -name 'ld-linux*.so*' -o -name 'ld-musl-*.so*' \) -print | sort | head -n 1)
libgcc_dir=$(dirname -- "$("$CC" -print-file-name=libgcc_s.so.1)")
export PKG_CONFIG_PATH="$SDK_PREFIX/lib/pkgconfig"
"$CC" app.c \
  $(pkg-config --cflags --libs libmdf) \
  "-Wl,--dynamic-linker,$loader" \
  "-Wl,--disable-new-dtags,-rpath,$SDK_PREFIX/lib:$CPKT_TOOLCHAIN_SYSROOT/lib:$CPKT_TOOLCHAIN_SYSROOT/usr/lib:$libgcc_dir"
```
