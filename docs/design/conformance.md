# Conformance

## Observable record

Observe each input byte, sink call and trace callback.
For each sink call record the number of bytes accepted
from the producer when the callback occurred.
Record the payload with its explicit length.
Keep writes as separate records.

The expected record comes from the decision rules.
It cannot be derived solely by running a bulk render.
A renderer delaying all words until EOF
can pass a concatenated output comparison.

Check these independently.

- Output bytes in order.
- Number of writes.
- Bytes belonging to each write.
- First source byte at which each write is due.
- No extra events at transport flush.
- Trace format, size, bytes and order.
- State after failure and reset.

The [decision goldens](../../testdata/goldens/streaming/)
describe the terminal contract.
The [contract suite](../../tests/test_contracts.c)
drives the renderer through actual callbacks.
The [word storage suite](../../tests/test_word_storage.c)
checks clipping, file-backed views and cleanup.

## Mixed stream

At width 80 with styling and OSC8 enabled,
use this block with a final blank line.

```markdown
# Plan now

- Try **bold** *soft* [docs](https://x) here
- Go again

Plain text ends.

```

Count source bytes from zero within each block.
For the first block the following cumulative counts
are due before the next input byte.

| Byte | Writes |
| --- | --- |
| 1 | 3 |
| 6 | 4 |
| 10 | 8 |
| 14 | 11 |
| 17 | 13 |
| 26 | 15 |
| 33 | 17 |
| 50 | 18 |
| 52 | 21 |
| 56 | 23 |
| 58 | 24 |
| 59 | 26 |
| 61 | 28 |
| 67 | 30 |
| 69 | 32 |
| 74 | 33 |
| 79 | 35 |
| 85 | 37 |

All intervening bytes preserve the preceding count.
Each later block also resolves two pending breaks.
For 2048 repetitions the pre-EOF count is 79870.
The largest gap is seventeen input bytes,
covering the explicit link.
Check finalization separately.

This gap describes this input.
It is not a universal bound on transport silence.
A long unresolved word can exceed its storage cap.
A stream of discarded controls may produce no text.
A long series of blank lines may have no further output.
Bound the retained evidence and check individual deadlines.

## Single paragraph

Use the words `Time`, `will`, `tell.` and `Yes!`
cyclically for 2048 words without closing the paragraph.
At widths 10, 20, 40, 80 and 120,
compute the next separator from occupied columns.

Until the following space, the word is open.
At that space, require the separator if applicable
and the exact word as its own write.
At every step compare the trace with the sink.
A sentence boundary must not batch earlier words.

## Rows

At the same five widths, use a single-column table.
Require the header and first row at the first row newline.
For each of 256 later rows, submit all but the newline.
Require no output from that unfinished row.
Submit the newline and require exactly that rendered row.
Only the closing border can remain at EOF.

Also check two headerless rows,
a final unterminated row, header-only input,
a candidate rejected by a different owner
and a transition from full buffering at the ceiling.
Compare both table modes at equal fixed geometry
where all rows admit the same layout.

## Partition invariance

Compare source delivery with incremental fragments
of 1, 2, 3, 7, 31 and 4096 bytes.
Include cuts inside UTF-8, escapes, delimiters,
scheme prefixes and table syntax.
A split source callback must not simulate EOF.

Use bytewise feeds to establish deadlines.
Use large feeds to detect opportunistic batching.
Use manual tokens to test grammar transitions
that the block parser usually groups together.
A flush after every byte must leave counts unchanged.

## Geometry transitions

For each retained placement,
compare the output before and after the setter.
Require no new write and no trace.
Check a real width change and a no-op.
Exercise a committed margin and a pending separator.
Check following content under the new geometry.

Include geometry changes before the first row,
between rows and before the bottom border.
Use a full table as a separate case.
Previously emitted bytes remain identical.
Allocation failure must prevent further rendering
until the failed document is discarded.

## Progress and resource checks

Exercise narrow positive margins, deep quote prefixes,
task hanging indents and wide display units.
Use a finite sink write bound to catch repeated rows.
A valid split consumes content on every fresh line.
Reject unrelated blank prefix rows.

Check at the word limit and one byte on either side.
Repeat with a multibyte character crossing the limit.
Verify syntax in the discarded suffix
and output of the next word.
A storage transition cannot itself deliver a word.

Check failure on a selected sink call.
The trace ends at the successful prefix.
Check failure in a trace after an accepted write.
The accepted write remains the final delivered group.
Check reset after a partial UTF-8 sequence.
No bytes can cross into the next document.

## Interpreting evidence

An output golden fixes the intended presentation.
A deadline golden fixes when that presentation is available.
A fragmentation comparison detects input-dependent behavior.
A progress check detects an unbounded loop.
None substitutes for the others.

A performance measurement must cover actual production paths.
Measure terminal and HTML output through C and Lua.
For a pager, count source reads and seeks during page turns.
A cached navigation action has no reason to reread input.
A large table should charge layout to ingestion
rather than each redraw.
