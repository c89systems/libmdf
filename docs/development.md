# Development

Run commands from the source root. `make help` lists supported targets.

```sh
make tools-native
make build-debug
make test
```

The Debug build generates public headers and `build/debug/compile_commands.json`
for clangd. Keep `include/libmdf/mdf.h` and `include/libmdf/mdf.h.in` in sync.
The library uses C89 and the Lua binding uses C99. The build also prepares
the local Lua interpreter, binding and `build/debug/cmdf.sh`. Run
`make lua-env` for the interpreter and module paths.

## Toolchains and caches

`make tools-native` prepares the pinned native GNU and musl toolchains
and AFL++. `make tools-cross` prepares the selected cross targets.
`make build` prepares the native musl toolchain for the static CLI.
Direct CMake commands require prepared tools. Darwin cross builds use
osxcross and an Apple SDK installed on the host.

`CPKT_TOOLCHAIN_CACHE` and `CPKT_DEPENDENCY_CACHE` select cache paths.
Defaults are `$XDG_CACHE_HOME/cpkt` or `$HOME/.cache/cpkt`, with separate
`toolchains` and `deps` directories. The build accepts the shared defaults
or owned paths under this checkout's `build/` or `.cache/`.
Shared cache entries must resolve outside checkouts. Local cache paths
and direct toolchain entries must be free of symlinks. Verified shared
dependency archives can be read through symlinks. Shared path validation
uses GNU `realpath -m`, available as `grealpath` with Homebrew coreutils.

A CMake `CPKT_DEPENDENCY_CACHE` value takes precedence over the environment.
Clear it with `cmake --preset <preset> -UCPKT_DEPENDENCY_CACHE`. When the
compiler collection or its cache location changes, reconfigure the affected
build with `cmake --fresh --preset <preset>`. `make clean` removes local
`build/`, `dist/` and `.cache/` and preserves the shared cache.

For Darwin, `OSXCROSS_ROOT` or `CPKT_OSXCROSS_HOST` selects the collection.
Set `OSXCROSS_SDKROOT` to an absolute versioned SDK directory to require
that SDK. The compiler wrapper must report the same selection.
Set `MACOSX_DEPLOYMENT_TARGET` to configure the minimum OS version.

## Verification

| Command | Coverage |
| --- | --- |
| `make test` | Fast native API, CLI, streaming, Lua, pager PTYs and exact goldens |
| `make check-native` | Full native Debug suite, including corpus, pager matrices and host checks |
| `make test-release` | Native tests in the optimized Release build |
| `make test-musl` | Rendering and word storage on a default musl worker thread in the canonical Release build |
| `make valgrind` | Allocation failures and memory checks across rendering, pager and Lua |
| `make fuzz-smoke` | Bounded AFL++ check of the renderer corpus |
| `make test-corpus` | Extended coverage across widths, themes and table layouts |
| `make prerelease-hardening` | Extended rendering parity and benchmark gates |
| `make prerelease` | Full native Debug and Release, musl, Valgrind, fuzz smoke and incremental binary and Lua archive verification |
| `make release` | Clean build from the signed and tagged commit, required tests and final archive verification |
| `make format-check` and `make shell-check` | C formatting and shell syntax |
| `make package` and `make package-verify` | Build and verify SDK and CLI archives for `LIBMDF_TARGETS` |
| `make release-lua-artifacts` and `make verify-lua-artifacts` | Build and verify Lua artifacts using the native SDK archive |

Invoke `make prerelease-hardening` separately from `make test`, `make prerelease`
and `make release`.

Native glibc tests use 128 KiB worker stacks and disable glibc's
thread-stack cache in CTest, including for CLI and Lua children. Installed
programs and the main thread use their normal settings. Isolated PTYs
exercise pager behavior and OSC8 on, off and auto. AFL++ run data and
reproducers live under `build/fuzz/runs/`.

CMake suite checks reuse successful runs when their prerequisites are
unchanged. Records live under `build/*/checks/`. Test failures clear the
corresponding record. Run `make check-clean` to force fresh checks.

Archive verification checks the packaged documentation and consumers.
After `make package-source`, `scripts/verify_source_archive.sh` extracts and
builds the source archive using the shared cpkt cache. It runs the native
contract tests and checks the rebuilt CLI and installed SDK versions. The
final archive checks include this verification.
GNU tar is required for packaging. On macOS set `LIBMDF_TAR=gtar`.
`LIBMDF_ABI_VERSION` sets the shared-library ABI version independently of
the release version.

### macOS diagnostics

The `macOS arm64 diagnostics` workflow runs on branch pushes. It builds
libmdf and cmdf with Xcode on Apple Silicon, runs the native C and CLI
tests, and verifies installed CMake and pkg-config consumers before and
after relocation. GitHub also offers manual dispatch when the workflow
is present on `trunk`. Release builds and verification run locally, with
osxcross for the shipped Darwin packages.

## Renderer checks and goldens

`render_parse.c` resolves block boundaries. `render_ansi.c` and
`render_ansi_blocks.c` handle inline decisions and terminal layout. The
word store tracks syntax through truncation. `mdf.c` writes emissions
and traces, and `render_html.c` turns styled text and links into HTML.

Feed one byte at a time to test the input boundary that triggers a write.
Call `flush` after each feed and compare exact sink and trace sequences.
Feed the same source in one chunk to check that fragmentation leaves
those sequences intact. See the [streaming contract](streaming.md).

`make golden-test` and `make cmdf-golden-test` compare checked-in output
snapshots. Use `make golden-update` or `make cmdf-golden-update` only for
intentional output changes. `testdata/goldens/libmdf/REQUIRED_CASES.txt`
pins corpus inputs and widths. The optional fourth ANSI field selects a
right margin, with zero as the default. Keep styled and plain outputs
and the exact streaming checks for each case.

## Benchmarks

`make benchmark` measures C and Lua API rendering. `make benchmark-cmdf`
measures ANSI, HTML and deck CLI output. Pass options with `BENCH_ARGS`.

`make bench-check` measures the four C/Lua ANSI and HTML API paths
against `testdata/benchmarks/libmdf-baseline.json`. The best median from
three attempts must meet the baseline with zero allowance. Each attempt
uses 10 warmups and 50 samples of 32 renders. `make prerelease-hardening`
uses these settings. Standalone `bench-check` accepts `BENCH_CHECK_ARGS` for
diagnostics. Compare results with the same input, host and toolchain.
