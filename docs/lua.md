# Lua 5.5 API

`require("libmdf")` loads the facade and native binding. Use `mdf.render`
for a complete string, `mdf.render_stream` for synchronous read/write
callbacks, or `mdf.document_stream` to push input fragments. See the
[installation guide](installation.md) for packages and the
[development guide](development.md) for the local interpreter and module paths.

## Source callbacks

```lua
local mdf = require("libmdf")
local input = "# hello\n\nworld\n"
local pos = 1

assert(mdf.render_stream(function(cap)
  if pos > #input then return nil end
  local chunk = input:sub(pos, pos + math.min(cap, 8) - 1)
  pos = pos + #chunk
  return chunk
end, function(chunk)
  assert(io.write(chunk))
end, { output_fd = mdf.file_descriptor(io.stdout) }))
```

A reader returns at most `cap` bytes and signals EOF with `nil` or an empty
string. A writer can return `false` to signal failure. An optional
`write_trace` callback observes successful ANSI writes. See
[streaming](streaming.md) for output decisions and storage limits.

## Receiver handles

`mdf.new(opts)` makes a handle. Use `handle:render(markdown)` for a string
or bind a writer with `handle:set_sink(write)` before calling
`handle:render_stream(read)`. For manual tokens, pass
`{ type = "text", text = "hello" }` to `handle:write_token`. Token types
also accept numeric `mdf.token` constants and can carry a `level`.
`handle:write_literal` bypasses Markdown syntax. End manual-token input
with `handle:finish()`. Use `mdf.escape_markdown` or the receiver method
to build an escaped string for a later render. Close handles with `close`.

The handle captures options and font configuration at creation.
Callback errors propagate after native cleanup, preserving the original
Lua error. Active readers, writers and trace callbacks cannot close the
handle. C-string arguments require strings without embedded NUL bytes.
Length-aware input and font byte strings can contain NULs.

## Incremental documents

```lua
local mdf = require("libmdf")
local stream = mdf.document_stream({ ansi_mode = "off" }, function(chunk)
  assert(io.write(chunk))
end)

assert(stream:write("Hello "))
assert(stream:flush())
assert(stream:write("world"))
assert(stream:finish_document())
stream:close()
```

Call `begin_document` after a successful finish to reuse the receiver.
Set an HTML title with `html_title` or `set_html_title` before the first
write. `error()` returns the latest core diagnostic. `set_width` and
`set_geometry` affect pending layout and future output, as described in
[streaming](streaming.md#layout-and-resizing).

`reset` and `set_sink` discard the current document and may call the old
writer to close ANSI state. Sink replacement still takes effect if
terminal cleanup fails. Rebinding the same Lua function is a no-op.
Retain input in the caller if you need to resend it. Writers and traces
run on the Lua state making the current method call.

## Pager

`mdf.pager(path, opts)` uses the [same layouts and navigation as cmdf](cli.md#pager).
Select `format = "markdown"`, `"text"` or `"raw"` to override filename
selection. Markdown also accepts `"text/markdown"` with an optional UTF-8
charset. Set `cache_budget` to configure rendered content capacity.

Pass a `should_cancel` function for cooperative cancellation. Normal
quit returns `true`. Cancellation returns `false, "cancelled"`.
Callback errors propagate after the pager restores the terminal.

## Options and helpers

The [annotated facade](https://github.com/c89systems/libmdf/blob/trunk/lua/libmdf.lua)
lists render options, methods and constants. In particular, `theme` maps
to C's `theme_name` and `c89` to `html_c89`. HTML options use `font_*` and
`dump_font*` names. See [font references and dump paths](html.md#fonts-and-asset-files).

`ansi_mode` accepts `"auto"`, `"on"` and `"off"`. Automatic mode reads
`output_fd` once at creation. Use `mdf.file_descriptor(file)` to borrow
the descriptor of an open Lua file, or let an unknown destination default
to escape-free UTF-8 at width 80. A positive `width` overrides width
detection. ANSI policies and `boring` are independent.

Asset wrappers can call `mdf.html_font_dump_paths` and
`mdf.html_c89_dump_paths` to resolve enabled dumps without writing files.
`mdf.paths_alias` checks whether paths share a destination.
`mdf.path_aliases_stdout` checks against active stdout. Use
`mdf.path_relative_to` to build a URI-escaped path relative to a local
directory.
