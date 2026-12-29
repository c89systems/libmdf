# Source structure

## Flow of input

Source and incremental input use the same parser.
The producer can divide a code point, marker or newline
between two calls.
Keep all incomplete decisions on the instance.
A chunk ending halfway through a prefix
has no structural meaning.

The parser processes these questions in order.

1. Does the destination require terminal control filtering?
2. Can initial bytes still be document metadata?
3. Is the parser inside literal code or a chart?
4. Is a table line under consideration?
5. Which containers own the next block?
6. Has the block type been decided?
7. Can content pass to its consumer?

Each ordinary byte proceeds as far as possible
during the current call.
A rejected candidate can supply bytes to the next owner.
Only undecided input can take this path.

### Transport

Escape-free ANSI filters terminal controls.
Track escape introduction, control sequence,
control string and string terminator states.
A string can span arbitrarily many reads.
Discard its payload while recognizing its terminator.
Keep a possible multibyte control prefix
until its continuation distinguishes data from control.
Normal multibyte characters must pass intact.

A transport flush cannot end a control string.
EOF settles a remaining partial prefix.
Reset discards transport state unconditionally.

### Initial metadata

Restrict metadata detection to the document start.
Account for a possible byte order mark.
Recognize the supported repeated marker lines.
A mismatch releases the provisional source
to the ordinary block path in order.

The opening delimiter alone can be ambiguous.
Inspect the necessary metadata lines.
An incompatible line disproves the candidate.
An accepted section ends at its matching delimiter.
Use the bounded front matter probe.
Its exhaustion cannot become an unbounded line allocation.

Title selection for a source HTML document
is an independent operation before document output.
The title selection cursor cannot become
the body parser's starting position.

## Line state

A fresh source line starts with a prefix decision.
Line-local state includes the undecided bytes,
explicit quote count and marker probes.
Document state includes the active list stack,
previous paragraph, open literal block and pending breaks.

Separate the following events.

| Event | Information made available |
| --- | --- |
| First nonindent byte | Possible block starts |
| Recognized marker | Block kind and source offset |
| First incompatible byte | Candidate rejection |
| First separator | End of preceding visible word |
| Source newline | End of a physical input line |
| Start of next block | Disposition of a deferred break |
| EOF | No more possible continuations |

A newline can decide a word
without deciding the next line's prefix.
A soft break can become a visible space
or disappear at a block transition.
Retain the break rather than the completed word.

### Prefix advancement

Use a bounded ordinary prefix.
Count repetition where no byte copy is required.
The normal prefix capacity is 256 bytes.
A longer possible closing fence has a separate rule.

A recognized heading has one through six hashes
followed by a separator.
More hashes disprove that heading.
A literal hash inside code bypasses this test.
A thematic break candidate needs the remainder
of the line to satisfy its marker grammar.

An unordered list marker waits for its separator.
An ordered marker requires one to nine decimal digits,
marker punctuation and a separator.
A space or tab directly after either marker
contributes one column to the item’s continuation indent.
A tenth source digit establishes ordinary text.
A generated ordinal can widen as numbering advances.
An incompatible byte settles ordinary text.
Once ordinary text is known,
subsequent words flow directly to inline parsing.

## Containers

Represent list ancestry once.
Use an entry for each active list level.
The stack supports sixteen nested levels.
A quote depth identifies where an entry applies.

| Field | Unit | Meaning |
| --- | --- | --- |
| Marker offset | Source columns | List level selection |
| Content offset | Source columns | Indent owned by this item |
| Visual offset | Output columns | Rendered marker position |
| Padding | Output columns | Rendered continuation offset |
| Quote depth | Containers | Position among quote markers |
| Next number | Ordinal | Ordered marker to print |

Never use a printed ordinal to consume source bytes.
Never print source indentation as a substitute
for a normalized continuation width.

### Example of the mapping

A quoted ordered list starts with `9. a`.
The next source item starts with `1. b`.
Its printed ordinal is ten.

| Quantity | First item | Second item |
| --- | --- | --- |
| Marker bytes before space | 2 | 2 |
| Source content offset | 3 | 3 |
| Printed marker width | 2 | 3 |
| Continuation padding | 3 | 4 |

For a child indented three source spaces,
remove those three and use four output spaces.
For five source spaces, the remaining two are content
on a quoted continuation or after a hard break.
An ordinary unquoted paragraph starts at the item's printed
offset and normalizes leading whitespace.
For a narrower printed ordinal the mapping reverses.
An ordered sublist normally takes a compact two-column step.
When renumbering widens its parent marker,
use the full parent padding for that child as well.
Ending a line or an intervening quote leaves this alignment intact.

An indentation tab advances to the next four-column stop.
A tab immediately following a quote marker supplies its separator.
Any remaining columns become indentation inside the quote.
Use the same source position for text, fences and tables.
Return the number of source bytes consumed separately
from the number of columns traversed.
Do not expand literal code tabs while stripping
a different structural part of the prefix.

### Several quote levels

A list can occur before the first quote marker,
between two markers or after the last.
At each depth use the matching list owner.
Indent before the first marker is an outer prefix.
Indent between markers is a quote gap.
Indent after the final marker belongs to its child.

The width calculation includes each gap exactly once.
A child cannot remove the parent's quote marker.
Optional alignment can disappear at narrow widths.
Removal of structural padding leaves literal spaces alone.

### Explicit and lazy quotes

An explicit line starts with actual quote syntax.
A lazy continuation inherits a text context
when ordinary paragraph rules permit it.
The two can display the same prefix.
Only the explicit count determines fence ownership.

| Previous line | Following line | Decision |
| --- | --- | --- |
| Quoted text | More ordinary text | Allow lazy continuation |
| Quoted text | Unquoted heading | Finish the quote |
| Quoted text | Quoted heading | Fresh line in the quote |
| Quoted text | Unquoted fence | Start an independent block |
| Quoted text | Quoted fence | Keep explicit depth |
| Pending emphasis | Heading | Finish inline content first |

A pending quote end can wait for the next block kind.
It cannot let earlier payload pass the new block marker.
Close unfinished inline state before changing owners.

## Lists

Emit a confirmed ordered marker promptly.
An unordered marker may introduce a task.
The task probe inspects at most the bracketed check
and the following separator.

| Received bytes after marker | Decision |
| --- | --- |
| A letter | Ordinary item immediately |
| `[` | Check still possible |
| `[q` | Ordinary item, preserve both bytes |
| `[x` | Closing bracket required |
| `[x]` | Need separator |
| `[x] ` | Checked item |
| `[ ] ` | Unchecked item |

Disproof does not consume the deciding byte twice.
Send the original pending text to the inline grammar.
In particular, an opening bracket can begin a link.
The probe must not wait for four ordinary letters.

Treat the check marker as structural output.
Its fixed width affects later continuation lines.
Emit the marker before charging it as a hanging indent.
A task continuation still uses source indentation
to determine block ownership.

### Words inside items

A space after a list word releases the word.
A source newline after a list word also releases it.
A possible future nested list affects following layout.
It cannot change the prior word.
A list marker after a blank line may need a gap.
That gap remains separate from the item text.

Nested lists can change visual indentation
without changing the original source bytes.
A completed item cannot keep a previous list's indentation
active on an unrelated block.

## Code blocks

Indented code and fenced code use literal payload.
Bypass table candidates, headings, inline links,
emphasis, HTML-like tags and task recognition.
A diagram line containing pipes is code.
A syntactically complete table inside code is code.

### Fence opening

Record the opening delimiter and its explicit container.
An opener may have up to three extra indentation columns
relative to an applicable list continuation.
A previous list separated by a blank line
does not own an unindented opening fence.

The information string decides whether the block is a chart.
Unknown chart options fall back to code.
Plain language labels do not enable Markdown parsing.
Finish preceding list text before measuring code columns.

### Closing probe

Consume only the opening container's quote depth.
A further literal quote marker belongs to code.
A mismatch with the opening depth rejects closure.
Discount the applicable list indentation once.
Four additional spaces disprove a fence at that depth.
Wait while a wider possible list indent is incomplete.

Three backticks can start a closing candidate.
Trailing permitted padding can extend beyond
the ordinary prefix capacity.
A disqualifying byte turns the candidate into literal data.

The retained prefix includes enough information
to reproduce a rejected candidate exactly.
Count a final uniform padding run without copying it.
Retain mixed runs in compact bounded form.
The mixed tail has a 65536-byte retention ceiling.
Identify overflow before writing beyond the ceiling.
A retention error cannot silently turn code into prose.

### Rejected candidate

1. Establish actual quote markers for this code line.
2. Remove the source list component at its depth.
3. Apply the printed continuation padding if it fits.
4. Send remaining prefix bytes as literal code.
5. Restore retained padding in its original order.
6. Continue directly with literal code bytes.

Quote markers already emitted for this physical line
do not appear a second time.
Group quoted padding with the code when required
by the preformatted output protocol.
An unquoted list prefix can have its own emission.

An underindented content line may have only part
of the structural whitespace available.
Do not consume beyond the first literal character.
A line's literal indentation begins after the owner.

### Accepted candidate

Do not emit the closing delimiter or padding as code.
Finish the current code block.
Release the closing probe and any temporary file.
The next source line resumes ordinary block detection.
A following table must be eligible immediately.

### Indented code

An indented code line consumes the owning list indent
and four structural columns.
Retain additional content indentation.
Use the same printed padding as a fenced child.
Continuation requires the same quote depth.
A blank line, a different quote container or ordinary text
ends indented code before the following block emits a prefix.

## Charts

A chart requires data from its whole block.
Its scale can depend on the last row.
Do not route its data through the Markdown table filter.
Strip the structural quote and list markers first.
Retain chart syntax separately from word storage.

An incremental chart has a 65536-byte limit.
An oversized chart reports a parse error.
The output unit is a rendered chart line.
A chart line can contain several styled cells.
Its newline belongs to the chart rendering protocol.

## End of input

Finish the transport filter.
Resolve initial metadata still under consideration.
Settle any table candidate before the enclosing paragraph.
Supply the final unterminated physical line.
Resolve remaining block and list boundaries.
Complete pending chart or code state.
Close inline state and the document.

Each step runs only after its predecessor succeeds.
Failure preserves the already committed prefix.
The next document starts with a fresh line probe.
