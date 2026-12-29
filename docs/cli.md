# cmdf

`cmdf` renders Markdown from a file or stdin. Write to stdout or select
a file with `--output`. Terminals use the current theme. Pipes and files
default to escape-free UTF-8 at 80 columns. Use `--width` to set the width,
`--ascii` or `--ansi off` to suppress terminal escapes, and `--ansi on` to
enable them even for a file. `--boring` controls decoration separately.

```sh
cmdf -w 80 --margin-left 2 --margin-right 2 README.md
cmdf --html --incremental --title "Project guide" README.md -o guide.html
cmdf --pager --pager-wrap on application.log
```

Run `cmdf --help` for the complete option reference. Detailed guides cover
[paging](pager.md), [HTML, fonts and branding](html.md),
[slide decks](html-slide-deck-mode.md), [charts](charts.md), and
[streaming and terminal links](streaming.md).

## Streaming

`--incremental` feeds each input chunk to the renderer, calls `flush` after
each chunk and finishes the document at EOF. HTML requires `--title` in
this mode. Decks use the synchronous source API. The pager always reads
on demand.

Use `--simulate` for small chunks and `--simulate-delay 20ms` to slow
the input. Durations also accept values such as `500us` and `1s`.
`--trace-writes` records each ANSI write as one NDJSON record with its
sequence number, format, byte length and base64 payload.

## Terminal links

`--osc8 auto` and `mdf_detect_osc8_support()` use environment hints without
terminal I/O. Specific terminal identifiers take precedence. Otherwise
`TERM=xterm` and `xterm-*` suggest support, including over SSH. `OSC8=0`
disables automatic detection. Use `--osc8 on` or `--osc8 off` to force a
choice. Disabling ANSI escapes also disables OSC8.

A multiplexer can interrupt the terminal's automatic detection of links
across visual rows. For explicit hyperlinks in tmux 3.4 or newer, enable
`hyperlinks` in `terminal-features` for the outer terminal and use
`--osc8 on`.
