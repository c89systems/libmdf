# Streaming and rendering decisions

ANSI output follows one decision buffer, one emission and one sink write.
When `write_trace` is configured, its event count, bytes and order describe
exactly the writes that succeeded. Input fragmentation never supplies a word
boundary. Source and sink callbacks are synchronous; the application owns any
nonblocking transport or bounded output queue above this interface.

## Incremental documents

Bind one sink and feed nonempty Markdown fragments. `feed` emits each
decision as soon as the input settles it. For example, a space normally
releases the preceding word. The separator waits until the next word
determines whether it fits. `flush` never resolves pending input or emits
output. Only `finish_document` applies EOF.

The sink must accept each complete emission synchronously or fail the
document. libmdf borrows the bound sink until replacement or destruction.

```c
static int stdout_write(void *userdata, const char *src, size_t len)
{
    FILE *out = (FILE *)userdata;
    return fwrite(src, 1, len, out) == len ? 0 : -1;
}

mdf_sink sink;

sink.userdata = stdout;
sink.write = stdout_write;

renderer->set_sink(renderer, &sink);
renderer->feed(renderer, "Hello\n\n", 7);
renderer->flush(renderer);                     /* still not EOF */
renderer->set_geometry(renderer, 80, 2, 0);    /* next line uses the new margin */
renderer->feed(renderer, "**world**", 9);
renderer->finish_document(renderer);           /* the sole EOF operation */
renderer->begin_document(renderer);            /* now a distinct document may start */
```

After successful finalization, further `feed`,
`flush`, or `finish_document` calls fail until `begin_document` succeeds.
Sink failure makes that document failed; libmdf never retries the write or queues
output. Receiver methods are the persistent-sink API: bind once with `set_sink`,
then call `render`, `write_token`, `finish`, `feed`, `flush`, or
`finish_document` without repeating the sink. The explicit free functions such
as `mdf_render`, `mdf_feed`, and `mdf_finish_document` instead borrow the sink
only for that call; they never install or replace the receiver binding.

To change total width and both ANSI margins atomically between incremental
feeds, call `renderer->set_geometry(renderer, width, left, right)` or the free
function `mdf_set_geometry`. `renderer->set_width` changes only total width and
keeps the current margins. Both setters preserve the active document, make no
sink write, and recompute retained inline code/link decisions under the new
geometry before they emit, including from a `render` source callback. A
left-margin prefix already written on the current line remains in place, and
a new margin is never inserted after text already emitted on that line;
subsequent line prefixes use the new margin. The resulting ANSI content width
must remain at least three columns. Setting unchanged geometry preserves
pending decisions. The new geometry also applies to later documents. If
pending-decision reflow runs out of memory, the previous geometry remains
configured, but callers must reset and replay the failed document. A
full-buffer ANSI table uses the geometry in effect when its terminating line,
EOF or retention limit makes it render, even if geometry changed while rows
were retained.
In row-buffered ANSI mode, the header and first body row (or the first two
headerless rows) emit once their layout can be decided; already-emitted rows
remain unchanged, while subsequent rows and the closing border refit the
latest geometry.

Neither setter reflows a completed sink write, so call
`renderer->reset` and replay caller-owned source for a complete reflow. Reset
and sink replacement close enabled ANSI terminal state before discarding
parser state; escape-free renderers discard state without terminal cleanup.
Reset and sink replacement are rejected while a synchronous `render` call is
active. A source callback may change geometry for later output. Sink and trace
callbacks cannot change geometry, reset, or move a live render to a different
sink. libmdf does not retain completed document input for reflow. If terminal cleanup on the old
sink fails during replacement, the renderer still discards state and binds the
new sink; replay remains the caller's responsibility.

ANSI and HTML tables retain at most 65536 bytes or 1024 rows before switching
from full buffering to row streaming. Column widths for ANSI are calculated
from the completed buffered rows at that point; subsequent rows use those
widths. The current row continues through the same table, with no repeated
header or inserted border. HTML retains its browser-managed column layout.
The limits apply to both source-callback and incremental rendering and are
currently fixed, with no public configuration option. A single pending row or
undecided table prefix that cannot fit still fails with `MDF_ERROR_PARSE`.
Incremental charts retain their 65536-byte limit and fail if it is exceeded.
These limits count retained decision data, not total allocated memory.
The incremental lifecycle supports ANSI and HTML documents; HTML callers must
set an explicit title before the first feed because automatic title detection
is a one-shot source feature.
HTML decks accept synchronous source rendering, with one slide buffered at a
time; manual tokens and incremental feeds are unsupported. See the
[deck guide](html-slide-deck-mode.md).

## How long can a decision wait?

There is no fixed byte interval between writes. A word can extend past its
storage limit, and blank lines can require no output. Neither requires
retaining the rest of the document.

A quote's source newline settles the current word. Emphasis can continue
across a soft break. A heading ends that inline context before its first
marker. Fences use the quote depth of their opening line.

A fenced code line that fits between the margins after indentation emits as
a unit. On overflow, the renderer wraps at delimiters and shortens oversized
segments with an ellipsis. Continuations omit indentation or repeated
quote markers when they would leave no room for code.

An unresolved ANSI link label and destination together, an inline code span,
or pending preformatted text awaiting a wrap decision can each retain up to
**1 MiB** of syntax payload in memory. Crossing that limit reports `MDF_ERROR_PARSE`.
Already emitted bytes remain committed. This limit applies to both callback
and incremental input. It is independent of word storage, which has its own
overflow policy below. These per-decision limits do not bound total renderer
memory or the number of source bytes between writes.

## Pending words

An undecided ordinary or emphasis word retains up to **4 KiB in memory** by
default. Larger words use an automatically deleted temporary file containing
at most **1 MiB**. Filling either limit never forces a rendering decision.
Once a real boundary or EOF resolves the word, file-backed input replays through
bounded reads and normal decision emissions, preserving wrapping and styles.
After the file cap is reached, further bytes of that word are discarded.
Temporary-file creation or I/O failure returns `MDF_ERROR_IO`.

Configure an idle renderer with
`renderer->set_word_buffer(renderer, memory_bytes, disable_spooling)`.
Zero selects 4096 bytes. The maximum is 65536 bytes.
With spooling disabled, a word retains only its memory-limit prefix and drops
excess bytes until its normal boundary. The parser still tracks delimiters in
discarded text. Only a complete address prefix within the retained bytes
can enable terminal autowrap.

If a possible link turns out to be literal, any preceding text released
while parsing it still counts toward the same word limit.

```c
renderer->set_word_buffer(renderer, 8192, 0); /* spool beyond 8 KiB */
renderer->set_word_buffer(renderer, 4096, 1); /* truncate beyond 4 KiB */
```

Lua handles and document streams provide `:set_word_buffer(bytes, disabled)`.
Files close on word completion, reset, rendering failure and destruction.
These are pending-word limits; inline syntax decisions, table modes and the
per-instance emission buffer retain their separate contracts. A fixed emission
buffer must still fit each individual decision emission.

### Wrapping

Headings, quotes and lists reserve space for their prefixes. Heading
markers do not consume the text word's byte budget. With zero margins,
a word that fits the terminal by itself can use terminal autowrap. With
margins, the renderer splits oversized words to fit the content area.
Inline code and link labels use the same available continuation width.

If a hanging indent would leave no room for text, the renderer drops the
indent and keeps the margin and quote markers. Even when those markers
fill the line, each continuation prints at least one base character and
its combining marks. That can exceed the requested width.

Punctuation decisions use the next visible character, even across feeds
or text tokens. A period before a capital belongs to the same word, as in
`x.USB`. Once a boundary releases a word, later input cannot change it.

### Emphasis

The renderer supports up to three nested spans. A style change can emit
part of a word. All parts share the word's byte limit, including any
already emitted prefix. The parser continues to classify delimiters in
discarded text so the next word starts with the correct style and budget.

Opening and closing runs depend on the surrounding characters. Unicode
whitespace, punctuation and symbols participate in this decision. An
ambiguous run waits for the next code point, with at most three incomplete
UTF-8 bytes retained between feeds. A nonbreaking space permits a new
style while keeping both sides in one layout word. ANSI and HTML preserve
literal U+00A0.

- Markers surrounded by spaces stay literal, as in `*2 * 3 = 6*`.
- Underscores within identifiers such as `snake_case` remain visible in
  plain text and strong emphasis. Repeated underscores inside plain
  identifiers also stay literal.
- Inline code keeps its contents literal. Emphasis resumes after code
  and links. Closing a nested span restores the enclosing style.

The renderer never waits for the end of a span to emit a decided word.
An unmatched opener cannot be reinserted after its content has reached
the sink. Escape a marker with a backslash to display it literally.

## Tables and terminal links

Table cells render an escaped pipe (`\|`) as a literal `|`, including inside
inline code. Other code backslashes remain literal, as do pipe escapes in
code outside tables.

Markdown link labels can mix plain and emphasized text, as in
`[This **is** a link](https://example.com)`. Layout uses the label's
visible columns. Styling never changes the destination. HTML preserves
one anchor per link, including in headings and quoted lines.

With OSC8 enabled, the terminal receives the full target. An explicit
autolink such as `<https://example.com/é>` can have a shortened display
label. The renderer fits complete characters and emits the label and
any ellipsis in one write. Enclosing styles resume after the link.
With OSC8 disabled, the destination appears in parentheses after the label.

With a zero right margin, visible URLs outside table cells stay
byte-contiguous. The terminal wraps them without inserted indentation.
Set `width` to the physical terminal width so subsequent words start at
the correct cursor position. A positive right margin requires hard
wrapping within the available columns.

### Bare address boundaries

ANSI recognizes a contiguous `http://`, `https://`, `ftp://`, `git://`,
`//` or `www.` prefix at the start of a word. Matching is ASCII
case-insensitive and uses at most eight prefix bytes. The prefix determines
layout without validating the destination. A dotted path such as
`example.com/docs` wraps as ordinary text. A hard wrap cannot create
a new address in the middle of a word.

Whitespace ends an address, including Unicode spaces and line separators.
A nonbreaking space still joins the surrounding text for layout and word
storage. Brackets can enclose an IPv6 host or occur in a query. An
adjacent Markdown link starts a separate label.

Emphasis can enclose a whole bare address, as in `*https://example.com*`.
Stars and underscores inside the address are literal. Use a Markdown
link for a partially styled label. A matching closing run can precede
one trailing punctuation character at the address boundary. If the
address continues, those markers remain part of the address.

Overlapping emphasis and ambiguous punctuation inside bare addresses
are unsupported. The renderer resolves delimiters locally in source
order. Unmatched markers may stay visible or leave a style active until
the block ends. It never waits for later words to reinterpret a URL.

### Terminal detection

`cmdf --osc8 auto` and `mdf_detect_osc8_support()` use environment hints.
When specific terminal identifiers are absent, `TERM=xterm` and `xterm-*`
(including `xterm-256color`) provide an optimistic compatibility fallback.
This also works over SSH without forwarding `TERM_PROGRAM` or `VTE_VERSION`:
[OpenSSH forwards TERM for terminal sessions by default](https://man.openbsd.org/ssh_config#SendEnv).
Specific terminal information, including old VTE versions, retains precedence;
`OSC8=0` disables automatic OSC8, and `--osc8 off` disables it explicitly.
Detection performs no terminal I/O and is a heuristic rather than capability
negotiation. ANSI destination policy still keeps ordinary pipes escape-free.

Plain-text link detection also depends on the terminal and multiplexer. tmux
pane redraws can prevent an outer terminal from joining a wrapped address even
when libmdf emitted its bytes contiguously. Use `cmdf --osc8 on` for explicit
hyperlink targets through a supporting tmux/terminal combination. tmux 3.4 and
newer support OSC8; `hyperlinks` must be enabled in tmux's `terminal-features`
for the outer terminal. This is separate from libmdf's zero-right-margin
byte/layout contract.

## Checking streaming behavior

Native goldens pin exact output. Contract tests check which input byte makes
each decision possible and compare each ANSI sink write with its trace event.
The corpus test compares source-callback rendering with incremental rendering
using fragments of 1, 2, 3, 7, 31 and 4096 bytes, flushing after each feed.
It checks both table modes and preserves UTF-8 bytes split between feeds.
