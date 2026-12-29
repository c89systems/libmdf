# Development and verification

Run `make help` for the authoritative local command list.

For a new Linux development checkout, run `make tools-native` before the first
Debug build to prepare its pinned toolchains and AFL++.

Run `make build-debug` before using clangd, and again after `make clean`. This
normal build prepares generated headers, the installed-SDK Lua facade and
`build/debug/compile_commands.json`, which `.clangd` discovers automatically.
Each file uses its owning CMake target's language and compile flags: C89 for
the library and C99 for the Lua binding. Public headers have their own C89
compile commands. The native `editor_clangd` check verifies normal discovery
for implementations and public headers; it includes the Lua implementation
when `LIBMDF_BUILD_LUA_TESTS` is enabled.

Keep API declarations and hover comments synchronized in
`include/libmdf/mdf.h` and `include/libmdf/mdf.h.in`. CMake generates the
installed header from the template with the build's version. The
`public_header_documentation_sync` test checks that all three agree except
for version macros.

## Toolchains and caches

`make build` prepares the pinned x86_64 musl toolchain before configuring its
static CLI, reusing the collection when already available. `make tools-native`
explicitly prepares both native GNU and musl collections plus AFL++; use
`make tools-cross` for the complete declared target matrix.
Toolchain files and runtime discovery never provision tools. Direct CMake and
other build entrypoints require their selected tools to be prepared first.
Linux uses the pinned complete
Bootlin collections; Darwin cross builds use the prepared osxcross SDK and pinned
host MIG helper. `CPKT_TOOLCHAIN_CACHE` and `CPKT_DEPENDENCY_CACHE` overrides use
this checkout's owned `build/` or `.cache/` paths, or the declared global cpkt cache
(default `~/.cache/cpkt`, with separate `toolchains/` and `deps/` directories).
An explicit `-DCPKT_DEPENDENCY_CACHE:PATH=...` persists across configurations.
With that setting empty, each configure checks the `CPKT_DEPENDENCY_CACHE`
environment variable, then `XDG_CACHE_HOME`, then `HOME`. To clear a stored
path, configure the same preset with `-UCPKT_DEPENDENCY_CACHE`.
When `XDG_CACHE_HOME` or `HOME` selects a cache in this checkout, the same
local ownership and symlink checks apply. An external alias into the checkout
cannot serve as a shared cache. This also applies to individual shared
toolchain collections, archives and locks.
Shared cache validation uses GNU `realpath -m` to resolve aliases even for
missing entries. On macOS, `brew install coreutils` provides `grealpath`,
which the helper selects before the system `realpath`.
Linux compiler collections resolve under `~/.cache/cpkt/toolchains/roots/` by
default; dependency archives use `~/.cache/cpkt/deps/`. Clang/LLVM and the
developer-prepared osxcross/Apple SDK remain workstation prerequisites.
Lua 5.5.1 uses its pinned SHA-256 archive directly from the dependency cache.
A verified hit needs read access only and makes no acquisition request, even
when the archive was cached under a different filename. Shared archive
symlinks are eligible when they resolve outside the checkout and the
target matches the pinned SHA-256 digest. Local dependency cache
paths must be free of symlinks. Local toolchain collections, archives and
locks must also be direct entries in the checkout's cache. The pinned
resolver handles links inside the toolchain itself.
The declared global cache and installed workstation prerequisites survive
`make clean`. Repo-local cache overrides are disposable. Cleanup removes the entire
local `build/`, `dist/` and `.cache/`, including hidden entries and local tools.
Each checkout owns its generated state; another checkout's sources, tools, build state
or caches cannot serve as shared prerequisites, even through overrides or symlinks.
The terminal or job runner cancels the entire operation. Commands use normal
incremental build state. For a required fresh run, use `make clean` once in this
checkout, then run the normal commands with the configured shared cache.

## Checks

Run commands from the source root.
`CMAKE_BUILD_PARALLEL_LEVEL` defaults to 2; Make and CTest serialize operations.

| Command | Coverage |
| --- | --- |
| `make build` | Static native musl CLI |
| `make test` | Native API/CLI, streaming contracts, pager PTYs, Lua, goldens and installed-consumer checks |
| `make test-musl` | Word-storage and rendering tests on a default musl worker thread using the canonical native musl Release build |
| `make valgrind` | Memory ownership, failures, word storage, pager and Lua checks |
| `make fuzz-smoke` | Bounded AFL++ run against the renderer corpus |
| `make fuzz` / `make fuzz-long` | Fresh longer fuzz jobs |
| `make test-corpus` | Extended native rendering checks across widths, themes and table layouts |
| `make test-all` | Native, musl worker, memory and fuzz smoke |
| `make test-hardening` | `test-all`, extended rendering corpus and performance gate |
| `make lua-test` | Installed-SDK Lua facade |
| `make example-smoke-local` | Basic embedding example |

## Renderer design

The [streaming contract](streaming.md) defines when output reaches the sink.
Trace a rendering decision through these parts of `src/`.

| Component | Responsibility |
| --- | --- |
| `render_parse.c` | Recognize blocks, map source indentation to list and quote prefixes, and choose table layout. |
| `word_storage.c` | Track syntax through truncation and expose only retained bytes for layout. |
| `render_ansi.c` and `render_ansi_blocks.c` | Resolve inline markers, measure display columns and place words within the margins. |
| `mdf.c` | Commit each emission to the sink and report successful writes to the trace. |
| `render_html.c` | Translate styled segments and link boundaries into HTML. |
| `pager.c` | Keep a bounded window and use source positions to restore the viewport on resize. |

When changing a decision, test the byte that resolves it. Feed one byte at a
time, call `flush` after each feed and check the exact sink and trace sequence.
A final output snapshot alone cannot detect a late write. Use the same input
in a single feed to check that chunk boundaries do not change output.

## Runtime checks

Native glibc Debug tests run with 128 KiB default worker stacks and glibc's
thread-stack cache disabled. Test programs and the CLI and Lua interpreter
they launch apply the setting when started by CTest. The worker-stack check
exercises nested workers, an explicit larger stack, and a guard-page fault.
The main thread and installed programs keep their normal stack settings.
`make test-musl` opts into the worker test in the canonical musl Release build.
Ordinary musl Release builds leave the test disabled.

AFL++ uses the pinned Bootlin loader/runtime directly. A saved crash fails the
gate even if AFL++ reaches its time limit normally. Runs and reproducers remain
under `build/fuzz/runs/`.

The native suite compares source callbacks with incremental feeds across
ANSI widths and both table modes. It checks wrapping down to three content
columns and verifies sink writes against traces. Isolated PTYs exercise
OSC8 on, off and auto. `make test-corpus` extends coverage to every ANSI
table wire style, all built-in themes, boring mode and ANSI-off rendering.

## Reusing proof

`make test` forces the native suite. `make check-native`, `make valgrind`,
`make fuzz-smoke` and `make test-corpus` reuse suite success only when their native
CMake prerequisites are unchanged. Records live under `build/*/checks/`; failed
runs remove their record and preserve CTest diagnostics. CMake does not cache
individual CTest cases. Keep the checkout, configured tools and execution modes
stable during a check. After restoring timestamps, changing unrepresented
execution environment options, or replacing prepared tools, run `make check-clean`.
If a compiler collection or its cache location changes, first reconfigure each
affected build directory with `cmake --fresh --preset <preset>`. CMake's automatic
compiler-change reset can discard preset options; a fresh configure reapplies them.
Keep unrelated build directories and shared tool caches intact.
Verify lifecycle changes through the normal commands and inspect their test,
build or artifact results. Installed-consumer and alternate-layout tests use
owned scratch in this checkout.

## Documentation

Keep the README focused on getting started and link detailed usage from `docs/`.
The `documentation_links` check validates local file links without network access.
SDK, CLI and Lua source packages ship this same README and complete guide set;
artifact verification rejects missing, stale or unexpected guide files. Use
`make package` to refresh binary archives after changing shipped guides.

## Goldens and local Lua CLI

`make golden-test` and `make cmdf-golden-test` compare the library/CLI outputs
against the checked-in snapshots. Regenerate with `make golden-update` or
`make cmdf-golden-update` only for an intentional behavior change. The coverage list in
`testdata/goldens/libmdf/REQUIRED_CASES.txt` pins the inputs and widths
that must retain snapshots. The optional fourth field on ANSI rows pins
the right margin, which defaults to zero. ANSI cases require both styled
and plain output and run through the incremental sink/trace checks.

`make build-debug` also creates `build/debug/cmdf.sh`, a development wrapper
for the generated Lua CLI, local module tree and pinned interpreter. It can run
from another working directory. `make lua-env` prints the interpreter and module
paths.

## Benchmarks

`make benchmark` measures C and Lua API ANSI/HTML paths. `make benchmark-cmdf`
measures C/Lua CLI ANSI, HTML and deck output. Pass options through `BENCH_ARGS`.
`make bench-check` runs fresh measurements of the Debug C and Lua APIs
against `testdata/benchmarks/libmdf-baseline.json`. The same check runs
during hardening, prerelease and release. For each of the four paths,
the fastest of three medians must meet or beat the recorded libmdf time.
Each attempt uses 10 warmups and 50 samples of 32 renders. The default
allowance is zero. Timing varies by machine and load. Investigate misses
with the same input, host and toolchain before changing code or baselines.
Only standalone `make bench-check` accepts `BENCH_CHECK_ARGS` for local diagnostics.
Hardening, prerelease and release always use the checked-in benchmark settings.

## ABI and package builds

The shared-library ABI is independent of the release version.
`LIBMDF_ABI_VERSION` in `CMakeLists.txt` sets the SONAME. Lua-only changes
do not require a C ABI bump.

`make package` builds SDK and CLI archives for the targets selected by
`LIBMDF_TARGETS`. Run `make package-verify` to check the selected archives.
GNU tar is required. On macOS set `LIBMDF_TAR=gtar`.

Darwin builds use the newest complete prepared `arm64-apple-darwin25.x`
collection. Select a collection with `OSXCROSS_ROOT` or `CPKT_OSXCROSS_HOST`.
To select a specific SDK, set `OSXCROSS_SDKROOT` to its absolute versioned
directory. The compiler wrapper must report the same SDK.
Use `make tools-cross LIBMDF_TARGETS=arm64-apple-darwin` to prepare and
check that selection. The standalone cpkt helpers probe the SDK reported
by the wrapper. libmdf verifies its identity during preparation, target
discovery, CMake configuration and before the packaging smoke check.
