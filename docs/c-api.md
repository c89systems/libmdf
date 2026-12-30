# C API

Include `<libmdf.h>` or `<libmdf/mdf.h>` and create an `mdf` handle with
`mdf_create`. Use `mdf_options_init` before setting options, or pass
`NULL` for defaults. The installed header documents fields and receiver
methods. See the [header template](https://github.com/c89systems/libmdf/blob/trunk/include/libmdf/mdf.h.in)
and the [minimal C example](../README.md#embed-in-c).

| Task | Interface |
| --- | --- |
| Render to an allocated string | `render_cstr` |
| Stream from a read callback | `set_sink` and `render`, or `mdf_render` with an explicit sink |
| Feed arbitrary Markdown fragments | [Incremental lifecycle](streaming.md) |
| Write parser tokens | `write_token` and `finish` |
| Render to a browser | [HTML and decks](html.md) |
| View a file or seekable source | [Pager embedding](cli.md#embedding) |

Release returned strings with `string_free` before destroying the handle.
A source callback returns bytes read, returns zero at EOF and sets `*err`
on failure. A sink callback returns zero on success or nonzero on failure.
Callback byte spans are valid for that call. A bound sink's callback and
context must remain valid until replacement or destruction. Functions
that take an explicit sink borrow it for the call. Call receiver methods
serially on each handle.

## Literal text and escaping

`write_literal` and `MDF_TOKEN_LITERAL_TEXT` preserve Markdown punctuation,
entities and backslashes while applying normal word wrapping and margins.
Use structural tokens to set heading or quote context. Bind a sink and
call `finish` at manual-token EOF. Successive literal fragments can form
one word.

```c
renderer->write_literal(renderer, "**bo", 4);
renderer->write_literal(renderer, "ld** ", 5); /* writes literal **bold** */
renderer->finish(renderer);
```

Literal fragments cannot interrupt unresolved inline Markdown syntax.
They can settle pending sentence punctuation from a text token.
`mdf_write_literal` takes an explicit sink. ANSI and HTML support literal
input.

To produce Markdown for a later render, call `escape_markdown`. The helper
backslash-escapes ASCII punctuation, including existing backslashes, and
preserves UTF-8 bytes and whitespace. The result still follows Markdown
indentation and line-break rules. Release it with `string_free`.

## Themes

`mdf_theme_count`, `mdf_theme_name` and `mdf_theme_exists` query built-in
themes. Names are case-insensitive. `cmdf --list-themes` lists the themes
in the current build.

`mdf_theme_get_palette(name, &palette)` copies the 19 semantic foregrounds
into fixed, NUL-terminated ANSI SGR arrays in a caller-owned
`mdf_theme_palette`. Empty arrays represent slots without a foreground.
The canonical name is borrowed until library unload. Use
`mdf_theme_heading_foreground` for one heading level from 1 through 6.

```c
mdf_theme_palette palette;
if (renderer->get_theme_palette(renderer, &palette) == MDF_OK)
    printf("%sCommand%s\n", palette.heading[1], "\033[39m");
```

The receiver query returns the configured palette even when ANSI escapes
are disabled. C89 HTML defaults to `one-dark`. A deck theme from front
matter applies to the rendered deck and leaves the configured palette
unchanged.
