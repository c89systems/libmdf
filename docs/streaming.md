# Streaming Markdown

Each ANSI output decision triggers one synchronous sink write. The renderer
makes the decision at the first input byte that fixes the output and its
placement. A feed can end anywhere, even inside a UTF-8 character.

For example, at width 80 with no margins, a plain paragraph produces these
writes. Quotes in the table delimit strings.

| Input fragment | New writes | Pending decision |
| --- | --- | --- |
| `"Hel"` | None | The word can grow. |
| `"lo "` | `"Hello"` | The separator can become a newline. |
| `"world"` | None | The second word can grow. |
| `" "` | `" "`, then `"world"` | The next separator depends on the next word. |
| EOF | `"\n"` | None |

Prose, list items and emphasis advance at word and inline decisions. A
style transition can split a word across writes. Each successful
ANSI write triggers one matching `write_trace` event with the same bytes,
in order. The sink accepts the whole write or fails the document. libmdf
never retries a write or revises output.

## Feeding a document

Bind the sink once. Pass each nonempty fragment to `feed` as it arrives.
Only `finish_document` signals EOF. `flush` leaves every pending decision
intact and writes nothing.

```c
static int stdout_write(void *userdata, const char *src, size_t len)
{
    return fwrite(src, 1, len, (FILE *)userdata) == len ? 0 : -1;
}

static mdf_status render_words(mdf *r)
{
    mdf_sink sink;
    mdf_status status;

    sink.userdata = stdout;
    sink.write = stdout_write;
    status = r->set_sink(r, &sink);
    if (status == MDF_OK) status = r->feed(r, "Hel", 3);
    if (status == MDF_OK) status = r->feed(r, "lo world ", 9);
    if (status == MDF_OK) status = r->finish_document(r);
    return status;
}
```

Call `begin_document` after successful completion to reuse the receiver.
After failure, reset it before starting again. The caller owns transport,
queueing and any source needed for a fresh render. See [C ownership](c-api.md)
and [Lua callbacks](lua.md).

Incremental [HTML](html.md) requires an explicit title. Automatic titles
require source read-ahead before the document head. [Decks](html.md#slide-decks)
use the source API and buffer one slide at a time.

## Retention limits

Limits apply per pending decision. They do not cap total memory or the
interval between writes. For example, a very long word can keep supplying
bytes after its storage fills, and blank lines can require no output.

| Input | Retention and overflow |
| --- | --- |
| Plain or styled word | 4 KiB in memory by default, then a temporary file up to 1 MiB. Drop excess bytes through the word boundary. |
| ANSI link label and destination together, inline code span or preformatted text awaiting layout | Up to 1 MiB per decision. Overflow returns `MDF_ERROR_PARSE`. |
| Full table | At 65,536 bytes or 1,024 rows, emit the buffered rows and continue in row mode. An individual row or candidate prefix that cannot fit returns `MDF_ERROR_PARSE`. |
| Incremental chart | Up to 65,536 bytes. Overflow returns `MDF_ERROR_PARSE`. |

Configure an idle renderer with `set_word_buffer(memory_bytes, disable_spooling)`.
Zero selects 4,096 bytes. The maximum memory setting is 65,536 bytes.
Disabling spooling drops excess bytes at the memory limit. With spooling,
the renderer reads the file in bounded chunks once the word resolves.
File I/O failures return `MDF_ERROR_IO`. Files close on word completion,
reset, failure or destruction.

A word storage limit never forces a write. Each part of a word shares its byte
budget, including a prefix that reaches the sink before a style change or
a rejected link. The parser still reads delimiters in discarded text.
Only retained bytes affect layout. A fixed emission buffer must fit each
individual write.

## Layout and resizing

`set_geometry(width, left, right)` changes width and margins together.
`set_width` keeps the margins. Leave at least three content columns.
Both setters preserve the document and write nothing. Pending code and links
use the new geometry. The current line keeps any prefix already on the sink.
Subsequent lines and documents use the new margins. If reflow runs out of
memory, the previous geometry remains in effect and the document fails.

A source callback can change geometry. Sink and trace callbacks cannot
change geometry, replace the sink or reset the renderer. Reset and sink
replacement also require any synchronous render call to return first.
Both close active terminal styles before discarding state. If terminal
cleanup fails during replacement, the new sink still takes effect.

Headings, quotes and lists reserve columns for their prefixes. If a hanging
indent leaves no space, the renderer drops it. Each continuation advances
by at least one base character and its combining marks, even when mandatory
quote markers or a wide character force an overrun. Fenced code wraps at
delimiters and uses an ellipsis for oversized segments. A fence belongs
to the quote and list that open it.

Full tables use the geometry at the end of the table, EOF or the retention
limit. Select `cmdf --table-buffer row` or set `table_buffer_mode` to emit
the header and first body row together, or the first two headerless rows.
Each subsequent row emits at its line boundary. Rows and the closing
border use the geometry in effect when they emit. HTML leaves column
layout to the browser. Inside a table cell, `\|` represents a literal pipe
even in inline code.

## Inline decisions

- A delimiter run may need the next Unicode character. At most three bytes
  of an incomplete character wait for the next feed. A period before a
  capital stays within the word, as in `x.USB`.
- Emphasis supports three levels. A nonbreaking space allows a new style
  but keeps both sides in one layout word. Unicode punctuation and symbols
  affect which markers open or close a span.
- Operators between spaces and underscores within identifiers stay literal.
  Escape ambiguous markers with a backslash. Once a word reaches the sink,
  the renderer cannot insert an unmatched opener before it.
- A soft break in a quote releases the word and can continue emphasis.
  A heading ends that inline context. Inline code keeps its contents literal.
  After code or a link the enclosing style resumes.

## Links

A Markdown label can mix styles, as in `[This **is** a link](https://example.com)`.
Only visible columns count toward its width. HTML uses one anchor per link.
With OSC8, the terminal receives the full target even when an autolink label
needs an ellipsis. The label and ellipsis share one write with complete UTF-8
characters. Without OSC8, a Markdown link shows its target in parentheses.

Outside tables, a zero right margin keeps visible URLs byte-contiguous for
terminal autowrap. Set the width to the physical terminal width for accurate
cursor tracking. A positive right margin requires hard wrapping.

Bare addresses start with `http://`, `https://`, `ftp://`, `git://`, `//`
or `www.` at a word boundary. Matching uses ASCII case folding and at most
eight prefix bytes. A dotted path such as `example.com/docs` wraps like
ordinary text. Wrapping cannot create an address inside a word.

Unicode whitespace ends an address. Brackets can enclose an IPv6 host or
appear in a query. An adjacent Markdown link starts a separate label.
Emphasis can enclose a whole address, as in `*https://example.com*`.
Stars and underscores inside it are literal. A closing run may precede
one trailing punctuation character. If the address continues, the markers
stay in the address. Overlapping styles and ambiguous punctuation inside
bare addresses have no special support. Use an explicit link for a styled
label. See [terminal detection](cli.md#terminal-links).
