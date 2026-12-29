# Tables

## Selection

A line with a leading structural pipe
can begin a table.
A pipe in ordinary paragraph text cannot by itself
hold up the rest of that paragraph.
A line inside a fence never starts a table.
An indented code line remains literal.

Use a single filter before block dispatch.
It can pass source through, retain a first row,
compare a second row or collect confirmed rows.
A candidate is private to the current document.

| Phase | Input | Action |
| --- | --- | --- |
| Outside | Impossible prefix | Give source to block parser |
| Outside | Eligible leading pipe | Collect first row |
| First row | No cells | Release as ordinary source |
| First row | Complete candidate | Retain original line |
| Second row | Different owner | Release first candidate |
| Second row | Wrong column count | Release first candidate |
| Second row | Matching delimiter | Establish header |
| Second row | Matching data | Establish headerless table |
| Body | Compatible row | Add or render row |
| Body | Incompatible line | End table and process line |
| Body | EOF | Complete last row and table |

An incompatible second row can itself start a table.
Retain its original input until its ownership is settled.
Never emit a provisional header and then withdraw it.

## Prefix scan

Track source offset and indentation in columns separately.
A prefix candidate includes a list level,
the quote depth and the indentation at that depth.
Resolve a list level from source columns.
Use its printed padding for layout.

Before table ownership is established,
the scan can consume quote markers and indentation
leading to the structural opening pipe.
Compact and separated quote markers are both possible.
The first ordinary character ends the opening probe.

Inside a table the required quote depth is known.
After the owner's markers, the first cell can be unpiped.
A greater-than sign is a valid first cell character.
The same sign can introduce a deeper table.
Keep the start of the possible cell until the distinction
is visible in the current prefix.

### Structural proof

A compatible row needs no new opening pipe.
A deeper table does need an opening pipe.
For a run of additional greater-than signs,
whitespace alone cannot prove a new table.
A following operand makes the run part of the row.
A structural pipe after the run and its optional spacing
establishes a new quoted candidate.

Examples below use complete physical lines.

```text
| expr | value |
| --- | --- |
>> 2 | right
<< 2 | left
```

Both data lines have two columns.
The first cell of the first row starts with two signs.
Its internal space separates the operator and operand.
The space cannot cause an empty preceding table.

```text
> | expr | value |
> | --- | --- |
> >> 2 | right
> << 2 | left
```

Remove exactly the outer quote marker and padding.
Preserve the two signs starting the first cell.
The same distinction applies within a list item.

```text
| a |
|---|
| b |
>> | c |
>> |---|
>> | d |
```

The opening pipe after the additional quote depth
belongs to the second candidate.
Finish the first table once before the second.
If the second candidate fails,
ordinary source recovery owns its full prefix.

### Ownership changes

A decrease in required quote depth ends the table.
A change of the owning list level also ends it.
Indentation insufficient for a surrounding list
can expose an independent table outside that list.
Excess structural indentation can instead select code.

Keep the accepted owner stable through the table.
Do not recompute the displayed marker number per row.
A resize changes available columns,
never the number of source bytes stripped.

## Row boundaries

A complete line supplies the row grammar.
Trim surrounding table whitespace.
Distinguish optional edge pipes from separators.
Respect protected regions while selecting separators.

- Escaping a pipe produces a visible pipe.
- Matching backtick runs protect code.
- A literal unmatched backtick cannot consume another row.
- Brackets group label text.
- A link destination can contain punctuation.
- Angle forms can contain characters resembling separators.
- Quoted attribute text belongs to its tag.

A protected pipe is part of the selected cell.
A structural pipe is absent from both adjacent cells.
Cell preprocessing can unescape table pipes inside code.
Preserve other literal backslashes in code.
Do not use the table escape rule outside tables.

An empty cell has width zero before padding.
An empty cell still occupies its structural position.
Rows shorter than the table leave remaining cells empty.
A header defines the column structure.
A buffered headerless table can learn additional columns
before the first placement.

Use at most 32 layout columns.
Tail handling must not index beyond the layout array.
Delimiter recognition uses dash runs
with optional edge colons for alignment.

| Form | Alignment |
| --- | --- |
| `---` | Default |
| `:---` | Left |
| `---:` | Right |
| `:---:` | Center |

The delimiter contributes no data row.
A headerless table has no synthetic visible heading.

## Retention

Count retained syntax bytes separately
from allocations and presentation metadata.
A transferred line remains charged once.
Removing a confirmed structural prefix
releases exactly its former charge.
A terminating NUL for internal convenience
is outside the retained syntax length.

The full table ceiling is 65536 retained bytes.
The completed row threshold is 1024 rows.
Whichever threshold forces a decision first
starts row output using completed data.

If the current line would exceed the available budget,
first release completed rows when possible.
Keep the unfinished line intact.
It belongs to the same table after the transition.
A single row or undecided prefix that cannot fit
reports a parse error.
Do not create a second header at the threshold.

### Full layout

A complete table can use every retained row
to choose natural widths and splitting costs.
A new row can change any column.
A terminating nonrow, EOF or retention threshold
resolves the buffered layout.
Use the geometry at that point.

### Row layout

A header and delimiter establish column meanings.
The first body row contributes the first data widths.
Emit the opening structure, header and first row
when that first data row is complete.

For headerless input the first two compatible data rows
establish both recognition and layout.
Deliver them as soon as the second row is complete.

Each subsequent complete row is due at its newline.
An unterminated last row is due at EOF.
A following body row cannot delay a complete row.
The bottom border waits for table termination.

A row contains several terminal groups.
One row decision does not imply a single sink callback.
Every externally visible group has its own trace event.
Cell measurements and internal rendering have none.

## Measuring columns

A cell has independent byte and display dimensions.
Display width excludes SGR and OSC8 framing.
The text of a link label participates in layout.
An invisible target does not.
A visible fallback destination can occupy columns.

Track natural width, minimum width
and preferred width for each column.
A nonbreaking group can impose a minimum.
A wide glyph needs its display width.
The border style contributes independent overhead.

Choose widths after reserving left and right margins,
container padding, quote markers and borders.
Keep quote markers and omit optional list padding
when it would leave no column for content.
Each row and border uses the current geometry.
A wider resize can restore the original padding.
A narrow terminal may require a compact border.
When minimum widths still cannot fit,
preserve content and make progress through the row.

### Split costs

A reachable candidate width cannot exceed
the available table columns.
Bound width-indexed storage by that reach.
A very long cell word can exceed it by orders of magnitude.

Accumulate counts at reachable widths.
Summarize longer words with counts and excess lengths.
A decrement in width increases each excess by one.
For squared excess the increment is twice the old excess
plus one for each affected word.
Include the penalty for new splits when crossing a length.

Do arithmetic in the cost type before multiplication.
Keep tie breaking deterministic.
A full-width fit should avoid split work.
Do not allocate a histogram indexed by input byte length.

### Cell wrapping

Represent visible pieces with their styles.
A wrapped line borrows pieces from the retained cell.
Its lifetime ends before the cell is released.
Track width alongside each line.

Gather a separator run and its following word
as two ranges of the original pieces.
Place the word once the next separator or end is known.
Use the same placement rule at the end of the cell.
Drop the separating gap when moving to a fresh line.
Keep significant leading content.
An oversized word can split into several lines.
Advance by complete display units.

A cell's vertical height is its number of lines.
The row height is the greatest cell height.
Fill shorter cells with aligned empty content.
A blank cell has a valid one-line representation.
Allocation failure before that line is created
must leave a destructible empty cell.

### Styles and links

Measure the same visible content that will be emitted.
Retain a style transition when it occurs inside a word.
Close terminal links at structural boundaries.
Restore the applicable style when continuing a cell.
A row border cannot inherit a link.

HTML uses structural table tags.
It does not need ANSI column padding.
Cell Markdown still follows the same recognition rules.
An HTML link keeps its target and label identity.
HTML row output uses the same readiness thresholds.

## After a row

Release its temporary cell presentation.
In row mode release completed source data.
Keep only the fixed table metrics,
the active container and an unfinished following row.
A resize can refit the next row from the retained metrics.
It cannot alter an earlier emitted border.

At termination clear table ownership,
column counts, row layout and pending prefix state.
Resume the enclosing list or quote correctly.
Process the first nonrow in original order.
No table-local style survives into following prose.

## Limits of the table exception

Only a possible row can wait for row syntax.
The filter stops claiming an ordinary line
as soon as the candidate is disproved.
An unpiped body line may need its complete text
to distinguish a row from the first line of prose.
That uncertainty is bounded by the row limit.

A diagram inside literal code bypasses this exception.
A heading after a table has its own word decisions.
A list following the table can immediately emit its marker.
Full buffering cannot spread to the enclosing container.
