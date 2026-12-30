# Changelog

## 0.24.1

- The pager startup test waits for the full terminal redraw before checking the
  status bar, so partial PTY reads no longer cause false failures on macOS.

## 0.24.0

- `cmdf` pagers render Markdown for `.md`, word-wrap literal text within the
  configured margins for `.txt`, and hard-wrap other files at the terminal
  edge. Use `--pager-wrap` to override the literal layout. The C and Lua
  APIs expose raw mode.
- Large Markdown tables scroll with less layout work. Pager resize preserves
  the viewed passage and selected search match through word wrapping and
  tab expansion.
- ANSI rendering emits list words sooner and improves wrapping of nested
  emphasis, code and links around Unicode text and structural prefixes.
  Bare addresses use contiguous URL prefixes and preserve literal stars
  and underscores inside the address.
- Fenced code stays preformatted, including pipe diagrams in lists and
  quotes. Table parsing keeps comparison operators and code spans in their
  cells and preserves adjacent block boundaries.
- HTML preserves inline styling and links in headings and keeps linked slide
  headings intact. Slide boundaries respect code fences and table rows.
- `make install` verifies that the Linux CLI is static and defaults to
  `$HOME/.local` for regular users and `/usr/local` for root. The C shared
  library retains ABI version 7.
- `make test` runs the fast native development suite with exact streaming
  goldens. `make prerelease` runs full native, musl, Valgrind, and artifact
  checks. `make prerelease-hardening` runs extended parity and benchmarks.
