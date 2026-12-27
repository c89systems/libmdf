# Streaming and rendering decisions

ANSI output follows one decision buffer, one emission and one sink write.
When `write_trace` is configured, its event count, bytes and order describe
exactly the writes that succeeded. Input fragmentation never supplies a word
boundary. Source and sink callbacks are synchronous; the application owns any
nonblocking transport or bounded output queue above this interface.

## Incremental documents

For an event-loop or another producer that supplies Markdown fragments, keep
one renderer for one document and use the additive document lifecycle. `feed`
emits each final renderer decision as it is made. For example, a real input
space normally closes and emits the preceding word while the renderer retains
the separator until wrapping decides it. `flush` is an output-neutral
soft-boundary check: it never emits, resolves input, or acts as EOF. `feed`
resolves constructs when real input supplies their boundary; `finish_document`
applies EOF to anything still unfinished and closes output. The one
bound sink is synchronous and borrowed until it is replaced or the renderer is
destroyed, so its write callback must accept every complete decision emission
or fail the document. libmdf deliberately supplies no
partial-write, nonblocking-FD, or output-queue abstraction; an event-loop host
owns that bounded transport layer above this API.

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

Fragments must be nonempty. After successful finalization, further `feed`,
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

For ANSI output, measure progress at the sink during feeding. The mixed-stream
contract test feeds 2,048 repetitions of a heading, a list with bold, italic
and a link, and a paragraph, one byte at a time. It checks every input offset
and every write against the trace. In this 178,176-byte example, 79,870 writes
occur before EOF. The italic word emits on the space before the link. The
longest interval between writes covers the 17 input bytes of `[docs](https://x)`.
The decision goldens also resize the renderer immediately after a space to
check that storage limits cannot defer a closed span to the next width.

That interval depends on the input. A single word can continue indefinitely
even after storage fills. The renderer discards excess word bytes until it
reaches a real boundary. A run of blank lines can also require no output.
Neither case requires retaining the incoming stream.

A quote's source newline settles the current emphasized word. The style
can continue across a soft break, including a lazy continuation such as
`#tag`. A confirmed heading ends the span before its first marker, whether
the heading continues the quote or interrupts it.

A fence interrupts a quoted paragraph. Only quote markers on the opening
fence count toward its quote depth. After an unquoted opener, a line
starting with `>` followed by a space and three backticks is code. An
explicitly quoted fence starts its code on a fresh line. Quoted HTML
headings keep the quote markers in the prefix column, outside the heading
text, including at the end of the document. A heading link has one HTML
anchor across changes of label style. Adjacent links remain separate even
when they share a destination. Lists and quotes also preserve each link's
identity. A literal `>` in a label stays inside its anchor.

A fenced code line that fits between the margins after indentation emits as
a unit. Once it overflows, delimiters resolve individual segments. With five
content columns, the `f` in `abcdef` immediately commits `abcd…`. The renderer
skips the hidden tail through the next delimiter, including combining marks.
If a code marker fills the line, the next visible column starts a continuation.
If one column remains, an overlong segment attached to the marker can use it
for the ellipsis. A continuation counts the left margin and any quote markers
already written. It omits hanging indentation or a repeated quote prefix
when that prefix would leave no room for code.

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

ANSI recognizes a bare address at the start of a word by a contiguous
`http://`, `https://`, `ftp://`, `git://`, `//` or `www.` prefix. Matching is
ASCII case-insensitive. This needs at most eight bytes of prefix information
from the current word. Whitespace ends the address, even when a nonbreaking
space keeps the following text in the same layout word. This includes Unicode
spaces such as U+2003, U+202F and U+3000, plus line and paragraph separators
U+2028 and U+2029. In plain mode the input filter strips C1 controls, including
U+0085, before parsing. Markdown styling and address recognition restart
after visible whitespace. The joined text shares one word budget. When
ordinary text before an address exceeds the content width, complete rows
of that text still wrap with their margins. The remaining text stays
attached to the address for terminal autowrap. A dotted path such as
`example.com/docs` wraps as ordinary text. Use `<https://example.com/docs>`
to request an explicit link.
With both margins zero, ordinary words that fit the terminal width on
their own stay intact even when a heading, quote or list prefix causes
terminal autowrap. This preserves the heading and task-list behavior pinned
in the native API tests. Heading hashes are a structural prefix in both
plain and styled output. They use the available first-line columns and
do not spend the text word's byte budget. For longer words, each hard-wrapped piece leaves
room for its prefix. A positive margin reserves that space even when deciding
whether to split the word. If hanging indentation would leave no room for
text, the continuation omits that indentation and keeps the left margin
and any quote markers. If the quote markers alone fill the available
width, each continuation still advances by at least one base character
and its combining marks. This can exceed the requested width. At width
8 with margins 2 and 1, `- [x] text`
fills the five available columns with `- [x]` and puts `text` on the next
line. With `- [x] foo!abc`, the renderer emits `foo!` when it sees `a`.
That leaves one column, so `abc` starts a new line at its word boundary.
Autolinks use the same five columns, so `- [x] <https://a.com>`
shows `a.com` on the continuation. A resize recalculates the available
width for a pending link and leaves every prior write intact.
Inline code uses the same continuation width. At width 8 with one column
on each side, each occurrence of ``- [x] `abc` `` puts the code on a fresh line
with just the left margin, even after a blank line between tasks.

A later word cannot turn an earlier decision into a URL. For example, with
a four-byte limit and spooling disabled, `a.b?one:two` emits `a.b?` on the
`o`, `one:` on the `t`, and `two` at the final boundary. In contrast,
`https://example.com?one:two` is one URL and shares one word limit.

A period before a capital stays inside the same word for source input,
incremental feeds and manual text tokens. This keeps names like `x.USB` and
hosts like `example.COM/path` intact. For example, `abc.Def` uses one word
budget even if the caller splits the tokens after the dot. With a four-byte
limit and spooling disabled, the retained prefix is `abc.`. The next word
gets a fresh budget. This is an intentional exception to the earlier manual
token behavior that split the word only when the capital was in the same
token. Revisit it only if the dotted-word rule changes across all input
paths. The native contract tests cover both the list and manual token cases.

An attached emphasis opener followed immediately by whitespace stays
literal. For example, `What?_ Next` keeps both the underscore and the space.
After a question mark or exclamation mark, the first space resolves
the word. After a colon, comma or semicolon, the marker already commits
the preceding word. In `Required:* this field`, the renderer writes
`Required:` at the star and the literal star at the first space.
Other openers such as `hello*` stay undecided while the parser holds trailing whitespace across `mdf_flush()`. A marker with content, such
as `What?_now_`, still styles that content.
In `*Use:**bold** here*`, the second star after the colon commits `Use:`.
The following text starts nested strong emphasis. In `*Use:***both*** now*`,
the third star extends the nested opener after punctuation. The word
`both` is bold and italic, and `now` resumes italics. In
`**Note:***important*** text**`, the third star commits `Note:`. The
letter that follows starts nested bold italics, and `text` resumes bold.
In `**Note:****bold** end`, the fourth star splits the run into adjacent
strong spans. Both spans share the word budget. Only the marker count
remains undecided after `Note:` reaches the sink.
In `**See (**Note:** read this) carefully** now`, the opening parenthesis
allows the next pair to open a nested span. The first letter of `Note:`
settles that decision. The inner span suspends bold, `read` resumes it,
and `now` is plain. In `*one***two**`, the third star instead establishes
an adjacent strong span. In `*first one***two** next`, the third star
after `one` settles that word in italics. The adjacent bold `two` shares
the same word budget. In `_word__.`, the period confirms the first
underscore closed the style. The second underscore stays literal. A closing
quote in `_word__”` makes the same decision. For an ambiguous pair the
renderer retains at most three incomplete UTF-8 bytes between feeds and
classifies the next character as soon as its final byte arrives. A pair
after punctuation can still open nested text as in `*Use:**(bold)** now*`.
In `***Use:**“yes”** now***`, the opening quote after the colon and
stars confirms the nested span. A closing quote at the same position
instead confirms a partial closer.
An opening bracket on the left also permits nesting before punctuation.
In `***see (**$10**) last*** end`, the dollar sign confirms the inner
opener. The same decision happens at `<` in
`***see (**<https://a.com>**) last*** end`. The outer style lasts through
`last` in both cases.

In `**Use _** here`, the space after the closing pair confirms that the
underscore is literal. The renderer emits it in bold and leaves `here`
plain. In `**Use _**“wow”**_ end** now`, the opening quote starts nested
text instead. The decision uses the two marker counts and the next
character, including when its UTF-8 bytes arrive in separate feeds.

In `**Use _**[docs](https://example.com) next`, the pair matches the
enclosing style exactly. The opening bracket settles the literal underscore
and closes the style before the label. This decision stands even if the
bracket later proves literal. A longer run can still open a nested style
around a link, as in `*see _**[docs](https://example.com)**_ here*`.

Unicode whitespace also permits an opener before punctuation. In
`*first **(beta)** end* next`, the nonbreaking space (U+00A0) prevents
the stars from closing the outer italics. The second star commits
`first` and the nonbreaking space. The nested text shares the same
word budget, even if the space itself was discarded at the byte limit.
In `_Note:_important_, please_`, the first letter after the colon and
underscore confirms a nested opener. The renderer emits `Note:` then,
leaves `important` plain and resumes italics on the comma. A space or
closing quote after that underscore instead closes the outer style.
The same rule applies to strong pairs in `__Note:__important__, please__`.
A fourth consecutive marker settles adjacent spans, as in
`*first:****second*** next`. Inline code inside a nested span keeps its
contents literal. In `` **See (**`[a](https://example.com)`**) now** ``, the closing
backtick commits the code and the enclosing emphasis resumes.

Unicode punctuation and symbols count as delimiter boundaries. In
`**Cost:**€10.00` and `*Done!*🎉`, the symbol follows the closed style.
In `` *foo.*`code` ``
and `*foo.*<https://bar>`, the backtick or opening angle closes the
preceding emphasis and starts the next inline construct.
In `*[link](https://example.com)**bold** and more* next`, the link still counts as
preceding text once it has been emitted. The first star after the link
settles the visible destination when OSC8 is off. The pair opens
nested strong emphasis, and `and more` resumes italics. A completed code
span provides the same context in `` *see `x`**bold** and more* next ``.
For `*see (**[link](https://example.com)**) now*.` with OSC8 off, the first
closing star settles a pending destination. Once it reaches the sink,
later punctuation belongs to the text that follows it. The final period
leaves with `now`, outside the emphasis style.

In `*See <https://a>.**bold** rest* more`, the period can leave with the
address. It still counts as punctuation before the nested opener. When
a visible destination wraps onto its own line, the left margin adds no
source whitespace. A following space waits for the next word to fit.

When a shorter closing run reaches a boundary, it can establish two
adjacent spans. In `*[x](https://example.com)**text* after`, the single closer makes
`text` italic and leaves `after` plain. In `**Note:***important* text`,
the third star commits the bold `Note:`. The space after the single
closer commits `important` in italics and ends the style. A literal
unmatched marker stays with its own word before the separator.

In single underscore italics, an underscore pair between ASCII letters or
digits stays literal. In `_foo__bar__baz_`, the second underscore of the
first pair still commits `foo`. The next letter confirms that both
underscores belong to the identifier. Nested italics follow the same rule.
In `**_foo__bar__baz_**`, each pair commits the text before it without
changing the style of the identifier. A single closer can still end the
style before an attached suffix, as in `_c_suffix`.
One underscore between ASCII letters or digits stays literal inside
double or triple underscore emphasis. In `__snake_case__`, the full identifier is bold.
In `__See *foo_bar* now__` and `__See *foo__bar* now__`, the identifier
is bold italic. The renderer keeps at most three possible closing
underscores until the next character or word boundary settles the run.
In `__hello _world___`, the space before the underscore lets `world`
open a nested italic span.

In `*one**two words* next`, the space after `two` commits that word in
bold italics because the double marker can open a nested span. The single
closer followed by a space ends both styles. The renderer keeps `words`
in the same style as `two` and emits `next` as plain text. It never waits
for the end of the span to emit `two`.

In `*a **b _c_ d**, e* f`, the inner underscore suspends italics for
`c` while keeping it bold. The space after the closing underscore
commits `c`. Both styles resume on `d`, only italics apply to `, e`,
and `f` is plain. In `*a **b ***c*** d** e* f`, the space before the
triple run rules out a closer. The renderer counts the opening markers
and starts the third span at `c`. It saves the enclosing marker, its count
and whether that span crossed a space. It retains no extra text for nesting.
In `*a **b ***c*** d** e* f`, a nonbreaking space after `b` also permits
a third span. The second star commits `b` and the space. The following
`c` still shares their word budget. In `*a **2 * 3** e* f`, whitespace
on the right makes the star literal. A split UTF-8 character uses the
same four-byte lookahead as other emphasis decisions. When both spaces
are nonbreaking, `2 * 3` remains one word.

Inside emphasis, an entity-shaped suffix such as `&amp;` stays literal.
Its terminating semicolon does not start a nested style.
After an earlier word has streamed, the space or end of input in
`*hello world**` confirms the longer closing run.
Markers between spaces are literal inside emphasis. In `*2 * 3 = 6* rest`,
the first space commits `2` and the second commits the literal star.
The entire expression stays italic. The same rule applies in bold and
triple emphasis. A marker immediately after text can close one style,
as in `***A* b**`. In `***abc**(def)* rest` the opening parenthesis confirms
the end of bold. The full-width parenthesis in `***abc**（def）* rest`
makes the same decision as soon as its last UTF-8 byte arrives.
Plain text ends the run. In `*hello world*-test* next`, the first space
after `-test*` commits `world-test*` and leaves the separator for `next`.
The existing escape recovery for a malformed mixed run still treats a
single escaped marker as part of the run (`_*(_\*__ ]` gives `*(*]`).

Nested emphasis emits decided words at word boundaries. The storage limit
applies to each word across all of its styles. With a four-byte
limit and spooling disabled, `*ab**cd**ef**gh** end* now` renders as
`abcd end now`. The renderer still reads the delimiters around discarded
text, so `end` stays italic and `now` is plain. Literal stars and underscores
also count after the cut. With a three-byte limit and spooling disabled,
`*p foo__bar__**bold** xy* z` renders as `p foo xy z`, with `xy` still
italic. Once a nested word, link or code span has been emitted, a missing
closing marker ends the style at the outer boundary or EOF. The renderer
cannot reinsert the unmatched opener. Both `*foo _bar baz*` and
`` *foo _`bar` baz* `` display `foo bar baz`. Use `*foo \_bar baz*` to
request the literal `foo _bar baz`.

Configure an idle renderer with
`renderer->set_word_buffer(renderer, memory_bytes, disable_spooling)`:
zero selects 4096 bytes, and the largest accepted memory limit is 65536 bytes.
With spooling disabled, a word retains only its memory-limit prefix and drops
excess bytes until its normal boundary. The parser still tracks delimiters in
discarded text. Only a complete address prefix within the retained bytes
can enable terminal autowrap.

Inside emphasis, a possible link can release the preceding text immediately.
If the link turns out to be literal, those emitted bytes still count toward
the same word limit. With a four-byte limit and spooling disabled,
the first `[` in `*abcd[0][1][2]* next` releases `abcd`. The bracketed text
is discarded and `next` gets its own budget.

```c
renderer->set_word_buffer(renderer, 8192, 0); /* spool beyond 8 KiB */
renderer->set_word_buffer(renderer, 4096, 1); /* truncate beyond 4 KiB */
```

Lua handles and document streams provide `:set_word_buffer(bytes, disabled)`.
Files close on word completion, reset, rendering failure and destruction.
These are pending-word limits; inline syntax decisions, table modes and the
per-instance emission buffer retain their separate contracts. A fixed emission
buffer must still fit each individual decision emission.

## Tables and terminal links

Table cells render an escaped pipe (`\|`) as a literal `|`, including inside
inline code. Other code backslashes remain literal, as do pipe escapes in
code outside tables.

ANSI link wrapping considers the final label word together with attached
closing parentheses and punctuation. With OSC8 enabled, literal parentheses
outside the Markdown label remain outside the hyperlink, and enclosing
emphasis, heading, and blockquote styles resume after the link. These
decisions are preserved across fragmented input and line wraps.

An explicit autolink such as `<https://example.com/é>` fits its visible
label in display columns. The label and any ellipsis form one write,
independent of the ordinary word byte limit. OSC8 retains the full target.
In `**Visit <https://example.com>, please**`, the comma is bold. With
OSC8 off, the renderer can restore bold and append the comma in the same
write as the pending address.

Without OSC8, destinations are printed after the label. When `margin_right` is
zero, visible URLs outside table cells remain byte-contiguous: no newline,
indentation or style reset is inserted inside a URL. The terminal wraps long
URLs naturally, allowing direct terminals to detect the complete address. This
applies regardless of the left margin; natural continuation rows have no
inserted left margin.

With a positive right margin, a wrapped destination must fit after the left
margin and any continuation prefix. The destination contributes one pair of
parentheses. In `([link](https://example.com) and more)`, the outer closing
parenthesis belongs after `more`. Only a closing parenthesis received
immediately after the link can join the pending destination write.

Markdown link labels can mix plain and emphasized text, as in
`[This **is** a link](https://example.com/a*b*c)`. The target stays intact.
The first word of the label fits by its visible columns, even when a style
changes within the word. For example, `See [qu**ick** start](development.md)`
needs nine columns for `See quick`. Unmatched markers count as visible text.
With OSC8 off, the `s` in `**[call](https://example.com)**s.` commits the
pending destination before the suffix, giving `call (https://example.com)s.`.

### Bare address boundaries

Bare address recognition uses a prefix and does not validate destinations.
Pathological combinations of address text, punctuation and overlapping
emphasis markers are unsupported. The renderer makes a local decision
and preserves the order of literal bytes. Stray markers may remain visible
or an unmatched style may continue to the block boundary. It never waits
for a later word to repair ambiguous input. Use an explicit Markdown link
to separate label styling from the destination.

Hard wrapping never starts a new address. For example, a continuation
starting with `//` inside `/var/log//application/logs` still wraps as plain
text, while a word starting with `//application/logs` is a bare address.

The colon in `https:"foo"` is ordinary punctuation. A literal ASCII quote
after a colon, comma or semicolon stays in the same word. In `a:&amp;`,
the `&` immediately decides the preceding `a:` and the entity gets a fresh
word budget. A supported scheme followed by `:/` needs just one more byte
to decide whether the slash starts a new word or completes the prefix.

ANSI supports emphasis around a whole address. **Partial styling inside a
bare address is intentionally unsupported.** Stars and underscores there
are literal. The same rule applies in a hostname, path and query. Use a
Markdown link with a styled label when only part of the text needs emphasis.
After Unicode whitespace, stars and underscores can start Markdown styles
again even if the address contained literal copies of those markers.
A nonbreaking space still keeps both sides in the same layout word with
one shared byte limit.

| Markdown | Visible text |
| --- | --- |
| `*https://example.com*` | `https://example.com` in italics |
| `https://x/a*b*c` | `https://x/a*b*c` |
| `*https://cdn*.example.com/path*` | `https://cdn*.example.com/path` in italics |
| `**https://example**.com/path` | `https://example**.com/path` |
| `*https://x/a*?!` | `https://x/a*?!` |

A triple opener applies both bold and italic. At a boundary, one or two
matching markers close the corresponding style and leave the other active.
For example, in `***https://x/a**, abc*` the comma and abc stay italic.

Each enclosing span contributes its own closing markers. In
`*a **b _https://example.com_** e* f`, the space after `_**` confirms
the end of the address and closes the two nested spans. The outer
italics continue through `e`. A run of `_***` closes all three spans.
If a path continues after those markers, they remain literal URL bytes.

A matching run closes the enclosing style at a boundary, optionally before
one trailing punctuation character (`.`, `,`, `;`, `:`, `!`, `?`, `)`, `]` or `}`).
That character stays outside the closed style. For example, the period in
`**https://x/a**.` is plain. A second punctuation character continues the address. In `cdn*.example` the
`e` settles `*.` as literal. The renderer never searches the rest of the
address for another delimiter. Whitespace, a closing quote, adjacent inline
code, an explicit link or the end of input can settle a closing run.
A no-break space or a recognized space or quote entity can also end the
style. A query such as `*https://x/a*&q=v*` preserves `*&q=v`.

In `**See _https://example.com_.** Done`, the period stays bold and the
space confirms both closers. The renderer counts only as many markers
after the punctuation as the outer style requires. If the run continues
into address text, the markers and punctuation remain literal URL bytes.
When all markers are identical, the trailing run can still close the
entire span. Mixed runs fall back to source order without searching
for another interpretation.

The last two rows of the table leave the opening style unmatched. As with other
streamed emphasis, the next ordinary space emits the word immediately.
The style continues until a matching closer or the block ends. The renderer
never restores an opener after emission. The terminal-wrapped-links goldens
and native sink and trace tests pin this behavior. Revisit it only if the
project explicitly adopts partial URL styling.

A prefix split by Markdown, as in `ht**tps**://example.com`, follows ordinary
inline rules. The colon decides the preceding styled text immediately.
No later slash, dot or style can change that emission. Only a byte count
carries forward for the word limit. Query brackets such as `?a[]=1` remain
part of the address.
A complete Markdown link immediately after a URL path or query still renders
as a link, including after a literal wildcard or underscore. The byte after
the closing bracket determines whether a link destination can follow.
When the link closes, its first label word must fit in the columns left
after placing the address, even with no separating space.
Literal brackets share the URL's word limit. Brackets immediately after
the two slashes in a recognized prefix can enclose an IPv6 host. The parser
tracks this position even if the word limit discards part of the prefix.
After the first host byte, a bracket can start a separate Markdown link,
even when that host byte was discarded.

Set `width` to the terminal's physical column count so subsequent words wrap
from the actual cursor, including delayed wrapping at an exact right edge.
For example, with OSC8 off and zero margins, `**[x](https://a.com)**. Hi`
fills 17 columns through the closing parenthesis. At width 17 the terminal
wraps the period onto the next row, leaving room there for ` Hi`. At width
18 the period fills the first row and the renderer starts `Hi` on a new line.
A positive right margin retains hard URL wrapping. OSC8 remains optional and
off by default in the library.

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

Literal U+00A0 NO-BREAK SPACE is preserved in ANSI and HTML, keeping its
non-breaking meaning in browser layout and copied text. Plain intraword
underscores remain literal, including repeated runs in identifiers and
math-like text such as `$I_{k,j}(F)$`.

## Checking streaming behavior

Native goldens pin exact output. Contract tests check which input byte makes
each decision possible and compare each ANSI sink write with its trace event.
The corpus test compares source-callback rendering with incremental rendering
using fragments of 1, 2, 3, 7, 31 and 4096 bytes, flushing after each feed.
It checks both table modes and preserves UTF-8 bytes split between feeds.

Styled link labels stay inside their OSC8 hyperlinks. Unequal emphasis
delimiters follow CommonMark. A table consumes the pipe escape even in
inline code, leaving other code backslashes intact. HTML output streams
to the sink and tables rely on browser layout for alignment.
