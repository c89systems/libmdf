# Column layout

## Quantities

All horizontal comparisons use display columns.
A byte offset indexes stored text.
An emission length counts encoded bytes.
A cursor position counts occupied display columns.
Layout passes a byte offset and a column count separately.

The physical terminal width is `W`.
The configured margins are `L` and `R`.
The exclusive right edge is `E = W - R`.
Fresh text can occupy `E - L` columns before indentation.

Use the actual cursor on a line already in progress.
Use a continuation plan for a fresh line.
A planned indent dropped for lack of room
cannot be charged as if it were printed.

### Example

At width 12 with margins 2 and 1,
the exclusive edge is 11.
A fresh line has nine usable columns.
A quote marker and space use two.
A list continuation of two uses two more.
Five columns remain for a word.

A word of five columns fits that continuation.
A word of six needs a split under positive margins.
The same six columns can fit outside the list.
The left margin is charged once in each case.

## Prefix selection

Plan the next line before deciding how much text fits.
The plan determines which structural elements to emit.
The same plan supplies the measurement.

| Component | Placement |
| --- | --- |
| Left margin | Once at line start |
| Outer list indent | Before opening quote if owned there |
| Quote markers | At their structural depths |
| Intermediate padding | Between its owning markers |
| Inner list indent | After final quote marker |
| Heading continuation | After structural container |
| Code indent | Only on applicable code lines |

Avoid charging both a first-line marker
and its hanging continuation on the same line.
The marker itself uses the available first-line width.
The continuation applies after an actual break.

### Omitted indentation

If a hanging indent would exhaust the line,
omit that optional indent.
Keep the left margin and required quote prefix.
A narrow task continuation can therefore be wider
than the space following its initial marker.

Example with width eight and margins two and one.

```text
  - [x]
  text
```

The task marker uses five visible columns.
Another six columns of hanging indentation cannot fit.
The continuation can use the full five-column content area.
A prefix-only line test uses the printed prefix width.
The cursor cannot signal a prefix by coincidentally
matching an omitted indent after real text.

### Irreducible prefix

A deep quote can consume all usable columns.
Reissuing the same prefix cannot create more space.
Permit a minimum advance of one display unit.
Attach its combining marks before the next break.

This permits a documented physical overflow
when no valid placement can meet both requirements.
The exception is local to the indivisible unit.
Do not place the entire remaining word there.
Do not introduce a second prefix-only row.

## Display units

ASCII graphic characters normally occupy one column.
Control syntax used by the terminal occupies zero.
Wide characters can consume two.
Combining marks can extend a preceding base.
Use the renderer's width tables consistently.

| Text | Bytes | Typical display columns |
| --- | --- | --- |
| `a` | 1 | 1 |
| `é` | 2 | 1 |
| `界` | 3 | 2 |
| `é` | 3 | 1 |
| `…` | 3 | 1 |

A cut must be on a code point boundary.
A marked base stays with its supported combining marks.
A storage window can end inside the unit.
Read enough of the next window to classify it.
Advance the source by the exact consumed bytes.

### Progress proof

Let `remaining` count bytes of unresolved visible text.
For every iteration that splits a word,
one of the following must occur.

- Consume a nonempty prefix.
- Move from an occupied line to a fresh line.
- Finish the decision.
- Return an error.

A fresh line cannot move to another fresh line
without consuming text.
A zero-width unit still advances its byte offset.
A wide first unit that does not fit
must use the minimum-advance rule.

The same proof applies to labels,
plain URL labels and preformatted segments.
Number of structural writes is bounded
by the number of placements and actual container depth.

## Separators

Represent a breakable separator as a pending choice.
A space after a decided word releases that word.
The space can be a visible gap or a line break.
Wait for the next placement before writing it.

A separator following a quote marker
may be part of the prefix itself.
A list marker separator belongs to the item.
Do not lose it when emphasis is attached
to the first plain characters of the item.

For a new word at column `C`,
reserve the actual gap before comparing its width
with `E - C`.
A zero gap still requires the fit check.
A completed link can be directly adjacent
to another piece of content.

### Wrap outcomes

| Current state | Fit | Decision |
| --- | --- | --- |
| At start | Fits | Emit prefix and word |
| Pending gap | Fits | Emit gap and word |
| Pending gap | Miss | Newline replaces gap |
| Adjacent content | Fits | Emit without gap |
| Adjacent content | Miss | Wrap when the layout permits |
| Fresh line | Oversize | Split or use URL policy |
| Empty after clipping | No visible bytes | Settle lexical state |

A real separator may already be committed
when a geometry change arrives.
Do not remove it or reclassify the preceding group.
Use the committed column for the remaining decision.

## Word fitting

Use the visible width of the retained source.
Syntax delimiters have no width when consumed.
A literal recovered delimiter has its ordinary width.
Pending punctuation can reserve its own columns
when it must stay with the word.

Try the occupied line with the actual separator.
If necessary, evaluate a fresh continuation.
Use its available width for ordinary ASCII and UTF-8.
Keep the same style mapping when splitting.
A change of backing store cannot alter this calculation.

When a word contains several styles,
associate each portion with its own start and end.
Split by display units first.
Then emit the applicable style pieces within that range.
Continuation must reopen the style of the first unit
on that line, even when the previous piece was plain.

### Heading markers

Heading hashes are structural.
Use the available first-line capacity for the marker.
Move to the correct fresh line after quoted text.
Emit a fitting marker as a unit.
Keep the following gap separate.
Use the heading continuation only for later content.

A heading's style resumes after an inline reset.
At a line break, restore structure before styling text.
The quote marker has a separate role from heading text.

## Address placement

A visible address with zero right margin
can rely on terminal autowrap.
Keep the address byte sequence contiguous.
Do not insert continuation prefixes inside it.
Include an existing left margin in the starting column.

A positive right margin requires explicit wrapping.
Use the same fresh continuation plan as ordinary text.
A table cell has its own layout budget.
A hidden OSC8 target contributes no display width.

### Cursor at the physical edge

At exactly the terminal width
the final cell has been occupied.
The next positive-width glyph causes terminal wrap.
A combining mark does not cause that wrap.
After a wrap, advance by the displayed glyph width.

For a destination ending exactly at width seventeen,
a following period occupies column one of the next row.
A space and a short word can fit on that row.
An extra explicit newline would create a spurious row.

### Autolink fitting

Reserve the actual structural prefix on the destination line.
Use the full visible form when it fits.
Consider a display form without the scheme when needed.
Reserve an ellipsis before shortening the label further.
Cut at a complete character within the remaining columns.

The shortened display is already fitted.
Do not clip it again through ordinary word storage.
Use the full target when opening the terminal link.
An enclosing style resumes after the link's framing.

### Fallback punctuation

Visible destinations can be followed by a period
or by the closing parenthesis of surrounding prose.
A pending destination and its punctuation
can share an output group.
A committed destination cannot take back bytes.

Check the remaining columns before writing punctuation
at a positive right margin.
With terminal autowrap, update the actual cursor.
Resume enclosing styles in either case.
A consumed fallback has no outstanding punctuation claim.

## Inline code placement

Code has literal content and optional surrounding styling.
A retained closing delimiter can wait for a neighbor.
The neighbor can affect whether code moves
to a fresh line with punctuation.

Keep the cursor at the last committed output.
A geometry setter checks capacity for a fitting span
when the current tick count could end it.
It cannot close the run or emit a speculative separator.
If the code consumes an adjacent opening parenthesis,
retain the same visible ordering on reflow.
A standalone opening parenthesis and multiword code
use plain style when they cannot fit on a fresh line.
Code following an attached word retains its own style.
Both use the same segment boundaries.

Use structural prefix width, excluding the margin,
to decide when a prefix must stay with code.
Use total occupied width, including the margin,
for all fit comparisons.
Apply delimiter-aware splits when allowed.
Shorten an overlong unsplittable segment with an ellipsis.

## Preformatted lines

A fitting code line forms one decision.
An overflow can prove that a segment must be shortened
before the input line ends.
Stop retaining elided payload once it cannot affect output.
Continue scanning for a delimiter or line boundary.

The first line can include a quote, a list continuation
and literal leading whitespace.
Charge structural elements once.
A previous list item's text must already be finished.
Keep literal indentation in the visible code.

For each continuation measure the columns actually printed.
If indentation would leave no room, omit optional padding.
Preformatted continuations can also omit repeated quote markers
when the code could not otherwise advance.
An ellipsis consumes a column too.
Do not append it beyond a full prefix.

## Style state

A pending reset describes terminal state still active.
It belongs before the next incompatible style.
A heading or quote can need restoration after that reset.
A plain suffix cannot inherit a closed nested span.

The emitted SGR sequence and the logical active style
must describe the same terminal state.
An OSC8 close and a style reset are distinct operations.
Reopening a link after a hard wrap
preserves the original target.
Closing a link cannot close its enclosing emphasis.

## Grouping

Preserve the output groups associated with each decision.
A style prefix can share its word's write.
A line prefix can require its own write.
A file-backed word can require several bounded writes
after the word becomes decidable.
Their order and trace correspondence remain exact.

A renderer can count display columns before writing.
It cannot compare a proposed replacement with prior output
and then revise a committed line.
All layout choice ends before public delivery.
