# Installation and linking

Download the package for your target from
[GitHub Releases](https://github.com/c89systems/libmdf/releases).

| Archive | Contents |
| --- | --- |
| `libmdf-<version>.tar.gz` | Sources for the library, CLI, Lua binding and tests |
| `libmdf-<version>-<target>.tar.gz` | C SDK with static and shared libraries, headers, CMake config and pkg-config metadata |
| `cmdf-<version>-<target>.tar.gz` | `bin/cmdf` and `bin/cmdf.lua` |
| `libmdf-lua-<version>.tar.gz` | Lua 5.5 facade and binding sources |
| `libmdf-<version>-1.rockspec` and `libmdf-<version>-1.src.rock` | LuaRocks build inputs |

Prebuilt Linux targets cover GNU libc and musl on `x86_64`, `aarch64`
and `armhf`. Linux CLI binaries are static. macOS packages use
`arm64-apple-darwin`. SDK, CLI and Lua source archives include the README
and guides.

## Install the CLI from source

```sh
make build
make install
```

`make install` verifies and copies the static binary at
`build/x86_64-linux-musl-release/cmdf`. The default destination is
`$HOME/.local/bin/cmdf` for regular users and `/usr/local/bin/cmdf` for root.
Override `PREFIX` or `BINDIR` to choose the destination and use `DESTDIR`
for staging.

```sh
make install PREFIX="$HOME/opt"
make install PREFIX=/usr DESTDIR="$PWD/stage"
```

A non-root install without `HOME` requires `PREFIX` or `BINDIR`.
`LIBMDF_READELF` can select an explicit target inspection tool.

CMake installs the Linux CLI when `LIBMDF_CMDF_STATIC_RUNTIME=ON` and
`LIBMDF_INSTALL_BINARY=ON`. The Debug CLI uses its toolchain's local
loader and runtime paths, so the CMake install excludes it.

## Link the C SDK

Point `libmdf_DIR` at the extracted SDK's `lib/cmake/libmdf` directory.
Linux consumers use their own pinned Bootlin toolchain. Setting
`libmdf_DIR` explicitly finds the external SDK even when the toolchain
restricts ordinary package lookup to the sysroot.

```cmake
find_package(libmdf CONFIG REQUIRED)

add_executable(app app.c)
target_link_libraries(app PRIVATE libmdf::mdf_static)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  libmdf_configure_development_runtime(app)
endif()
```

```sh
cmake -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE=/path/to/project/cmake/toolchains/x86_64-linux-gnu.cmake \
  -Dlibmdf_DIR=/path/to/sdk/lib/cmake/libmdf
cmake --build build
```

Consumers can select `libmdf::mdf_shared` when it is installed. On Linux,
the development-runtime helper requires `LIBMDF_BOOTLIN_LOADER` and
`LIBMDF_BOOTLIN_RUNTIME_RPATH` from the consuming toolchain. SDK metadata
carries no local toolchain paths. For versioned `find_package` requests,
0.x packages check compatibility within the requested minor series.
Shared-library ABI versioning is independent.

For pkg-config, set `PKG_CONFIG_PATH` to the SDK's `lib/pkgconfig`
directory and use the same target compiler. Provide the development
loader and runtime search paths in the consuming project. For example,
after selecting a Bootlin compiler and its runtime paths:

```sh
export PKG_CONFIG_PATH="$SDK_PREFIX/lib/pkgconfig"
"$CC" app.c $(pkg-config --cflags --libs libmdf) \
  "-Wl,--dynamic-linker,$BOOTLIN_LOADER" \
  "-Wl,--disable-new-dtags,-rpath,$SDK_PREFIX/lib:$BOOTLIN_RUNTIME_RPATH"
```
