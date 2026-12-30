# cmdf and pager

`cmdf` reads Markdown from a named file or stdin. It writes to stdout
unless you pass `--output`. Terminal output uses the selected theme.
Pipes and files default to escape-free UTF-8 at width 80. Override width
with `--width` and reserve columns with `--margin-left` and `--margin-right`.
`--ansi on` enables escapes for any destination. `--ansi off` and `--ascii`
suppress escapes. `--boring` controls decoration separately.

```sh
cmdf -w 80 --margin-left 2 --margin-right 2 document.md
cmdf --html --incremental --title "Project guide" document.md -o guide.html
cmdf --pager --pager-wrap on application.log
```

Use `--html` for browser documents and `--deck` for presentations. See
[HTML output](html.md) and [chart fences](charts.md). Run `cmdf --help` for all
flags and `cmdf --list-themes` for available themes.

## Streaming and tracing

`--incremental` feeds chunks, calls `flush` after each one and signals EOF
after reading the input. HTML requires `--title` in this mode. Decks use
the source API. The pager reads on demand in either mode.

`--simulate-chunk N` limits bytes per read. `--simulate-delay 20ms` pauses
between reads and implies `--simulate`. Delays also accept units such as
`us` and `s`. `--trace-writes PATH` records one NDJSON record per ANSI sink
write with its sequence number, format, byte length and base64 payload.
Use `-` to write the trace to stderr. See the [streaming contract](streaming.md).

## Terminal links

`--osc8 auto` and `mdf_detect_osc8_support()` use environment hints without
terminal I/O. Specific terminal identifiers take precedence. Otherwise
`TERM=xterm` and `xterm-*` suggest support, including over SSH. `OSC8=0`
disables automatic detection. Force a choice with `--osc8 on` or `--osc8 off`.
Disabling ANSI escapes also disables OSC8. A multiplexer needs hyperlink
support enabled for the outer terminal to pass OSC8 links through.

## Pager

`cmdf -p FILE` opens a named file on the terminal's alternate screen. It
requires terminal stdin and stdout. It cannot be combined with HTML or deck
output, `--output`, input simulation or write tracing.

| Keys | Action |
| --- | --- |
| Up / Down, `k` / `j` | Scroll one row |
| Page Up / Page Down | Scroll a page |
| Ctrl-U / Ctrl-D | Scroll half a page |
| Home / End, `g` / `G` | Go to the beginning or end |
| `/` | Search case-insensitively and highlight matches while typing |
| `n` / `N` or `p` | Go to the next or previous match, wrapping at the ends |
| `q` / Esc | Leave search or quit the pager |

`--pager-format auto` selects the layout by filename, ignoring case.

| Extension | Mode | Layout |
| --- | --- | --- |
| `.md` | `markdown` | Render Markdown with its own wrapping rules |
| `.txt` | `text` | Wrap literal words at spaces and tabs, splitting overlong words by display columns |
| Other names | `raw` | Hard-wrap literal text at the terminal edge |

Set `--pager-format` to choose a mode explicitly. `--pager-wrap on`
(`true`, `yes`) selects text layout for literal input, and `off` (`false`,
`no`) selects raw layout. Markdown ignores this override. Both literal
modes display control bytes safely. Text honors the width cap and margins
when they fit the terminal. Raw uses the full terminal width. The pager
uses the file size at open time. Keep those bytes stable until it exits.

### Cache, resize and search

The pager reads on demand and retains a bounded window. The default cache
holds 1 MiB of rendered bytes, including newlines and ANSI sequences.
`--pager-cache BYTES` accepts at least 65536 bytes, or zero for the default.
Search and indexes have separate bounded workspace. Renderer decision
limits also apply independently. Large files need no temporary input copy.

The read-ahead limit applies even if undecided input leaves the opening
screen short. Navigation resumes reads. Repainting and query edits reuse
available content. Markdown cache misses can reread a source prefix, and
`G` can scan to EOF. These scans remain cancellable. The pager returns
`MDF_ERROR_TERMINAL_SIZE` if the viewport or a rendered row cannot fit
in the cache.

The pager coalesces resize events for 250 ms before reflow. It
preserves the viewed passage or selected match while recomputing wrapping
and search positions. Search crosses wrapped rows and ignores display
margins. The status shows `--%` until EOF is known. Search ordinals and
totals apply to the entire file, with `?` for an unknown count. A new
query or width resets those counts. The total becomes known when the
query covers the full file. If no match exists, navigation restores the
original viewport.

### Embedding

Use `mdf_pager_file` or the ANSI handle's `pager_file` method. Use
`mdf_pager_file_with_options` or the corresponding method to set
`mdf_pager_options.cache_budget`. Callback sources can supply borrowed read
and absolute seek callbacks through `mdf_pager_seekable_source`. Offsets
use high/low 32-bit halves for C89 portability. The forward-only
`mdf_pager_source` buffers up to 1 MiB before opening the pager and returns
`MDF_ERROR_NOMEM` for larger inputs. See [Lua paging](lua.md#pager).

An optional `mdf_pager_control.should_cancel` callback runs on the calling
thread during input, rendering and navigation. Cancellation restores
terminal and signal state and returns `MDF_CANCELLED`. A blocked callback
or terminal write must return before cancellation can finish. Ctrl+C
restores the terminal before forwarding SIGINT to the application's
restored handler. If that handler returns or ignores SIGINT, the pager
returns `MDF_CANCELLED`.
