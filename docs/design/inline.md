# Inline decisions

## Separate lexical and retained text

The inline parser answers what a character means.
The word store answers how much payload survives.
The layout engine answers where the surviving text goes.

A single word can contain a plain prefix,
a styled segment and a plain suffix.
A style boundary can release a segment
without ending the word's storage charge.
An emitted link can leave the word store empty
while the enclosing style still has preceding content.

Maintain three independent facts.

| Fact | Example |
| --- | --- |
| Lexical predecessor | Discarded `a` before an underscore |
| Retained predecessor | Last printable character under a byte cap |
| Committed predecessor | Final character known to have reached output |

Use the lexical fact for flanking.
Use the retained fact for display measurement.
Use the committed fact for placement after emission.
An empty payload cannot stand for all three.

## Byte dispatch

An input byte may settle an older decision
and then start a new one.
Finish the older decision first.
Submit the byte to the remaining applicable rules once.
A byte consumed as syntax does not also become text.

For example, the character after a closing run
can be a link opener.
The run must finish before the opener is dispatched.
A pending link destination cannot pass that character
and later absorb unrelated punctuation.

### Order of responsibility

1. Complete an outstanding UTF-8 classification.
2. Resolve a pending escape or an active literal construct.
3. Settle older delimiter and punctuation decisions.
4. Settle preceding attachment and style transitions.
5. Recognize a new construct when the context permits it.
6. Deliver ordinary visible text to the active word.

The context determines which steps are eligible.
A backtick inside inline code participates in its closing run.
A backtick in an ordinary emphasis span can open code.
A backtick inside a literal token is data.

## Unicode context

A lead byte alone cannot establish flanking.
Keep at most three incomplete bytes of a valid code point.
On completion classify the full scalar.
The class decision precedes emission of dependent markers.
A malformed prefix must still advance input.

Use the same classification for single-byte
and fragmented lookahead.
Include punctuation and symbols in delimiter decisions.
Keep opening punctuation distinct where it allows nesting.
Distinguish whitespace from other nonletters.

| Right neighbor | Relevant property |
| --- | --- |
| Space | Can separate words |
| U+00A0 | Flanking space within one layout word |
| Right double quotation mark | Closing punctuation |
| Left double quotation mark | Possible start of quoted content |
| Euro sign | Symbol |
| Emoji | Symbol with its own display width |
| Backtick | ASCII punctuation and possible code opener |
| Letter | Possible span content |

Whitespace for lexical purposes can terminate a bare address.
Layout can still join the surrounding text.
A nonbreaking separator resets address-local marker evidence.
It does not reset a shared word charge.

## Punctuation

A punctuation mark can terminate a segment
without an intervening ASCII space.
A following mark can extend the punctuation run.
A following closing quote can remain attached.
Identify the visible neighbor before deciding.

An escape may supply that visible neighbor.
A supported entity may supply it too.
Preserve the difference between escaped punctuation
and syntax capable of starting another decision.

A period before a capital belongs to the word.
A colon in a recognized scheme may introduce slashes.
A colon followed by ordinary text follows punctuation rules.
An incompatible byte ends the short scheme decision.
Do not start a search for a future path separator.

### Crossing input boundaries

`TEXT` followed by `TEXT` preserves lookahead.
`TEXT` followed by admissible literal text
resolves against the first literal character.
A transport flush supplies no neighbor.
An explicit break or EOF can close a pending run.

A punctuation mark in discarded text
can still start a new retention budget at a real boundary.
A quote following discarded punctuation
cannot grant a fresh budget merely because it was fragmented.

## Word storage

The default in-memory prefix is 4096 bytes.
A caller can configure up to 65536 bytes.
A zero configuration selects the default.
Set the limit only while word storage is idle.
A retained length of zero does not establish idleness.

When spooling is enabled, crossing the memory limit
can move the unresolved word to a temporary file.
The retained word ceiling is 1048576 bytes.
When spooling is disabled, the memory limit is the ceiling.
Drop excess payload until the word resolves.
Continue syntax classification throughout.

### Combined budget

Count bytes retained for visible content.
Include any already released part of the same word.
Deduct that charge before retaining the next segment.
A discarded emphasis delimiter costs no payload bytes.
A marker recovered as literal text does.

For an eight-byte limit,
a visible three-byte prefix leaves five bytes.
Rendering a style transition does not restore three bytes.
A confirmed next word gets its own eight bytes.
A rejected link candidate is still part of the old word
where no true boundary intervened.

Track complete UTF-8 characters at a truncation point.
A complete character that cannot fit is discarded.
Its continuation cannot appear in the next segment.
Do not fill the resulting hole with later characters
from the same clipped suffix.

### Storage views

A view can select part of a word
or join a plain and emphasized piece.
A read can stop at a cache boundary.
Consume its returned length and continue as necessary.
A positive remaining length requires forward progress
or an explicit error.

Compute cache-relative offsets before pointer addition.
A file offset can be much larger than the memory window.
Do not form a pointer outside the cached array.
Never retain a borrowed window through a replacing read.

Width and prefix scans must work across window boundaries.
A slash pair crossing a window is still a slash pair.
A split code point needs at most four bytes to inspect.
A hard-wrapped suffix inherits the original classification.
It cannot become an unrelated new address.

### Word completion

On a complete boundary, release the retained prefix.
If all bytes were discarded, still advance syntax state.
Clear charge only when that layout word ends.
Close a word file after consumption or failure.
An empty subsequent word cannot inherit the file cursor.

## Emphasis

A span owns a marker, a run length,
a style and the commitment of its content.
Support up to three active layers.
Opening a deeper layer preserves its parent.
Closing a deeper layer restores its parent.
A terminal style reset cannot erase lexical ancestry.

A marker run can have one of several roles.

| Role | Disposition |
| --- | --- |
| Open | Enter a new layer |
| Close | Restore the parent |
| Partial close | Keep the remaining enclosing style |
| Adjacent transition | Close and open in order |
| Literal | Preserve its visible bytes |
| Undecided | Await a bounded neighbor |

Opening and closing decisions consider both sides.
A run between spaces can denote an operator.
A run after punctuation can introduce nested content.
A run before punctuation can close a span.
An underscore inside an identifier stays literal.

### Representative inputs

| Source | Visible text |
| --- | --- |
| `*2 * 3 = 6* rest` | 2 * 3 = 6 rest |
| `__snake_case__` | snake_case |
| `*one***two**` | onetwo |
| `*first one***two**` | first onetwo |
| `**Use _** here` | Use _ here |
| `*a **b _c_ d** e* f` | a b c d e f |
| `**Cost:**€10.00` | Cost:€10.00 |
| `***Press *“yes”* to continue***` | Press “yes” to continue |

The visible string alone does not establish correctness.
For adjacent spans, text after the last closer
must use the enclosing or default style.
For nested spans, closing a child restores its parent.
The following word must not acquire a leaked style.

### Streamed content

The first word may depend on an attached prefix.
Later words can have different layout constraints.
Use the same delimiter classification for both.
A word ending in a space can be released immediately
even when the span has no known closer yet.

After a complete link or code item,
record the lexical presence of that item.
A marker can follow the item directly.
An empty word store cannot turn it into a first marker.
Record nested commitment before entering another layer.

### Recovery

A rejected empty opener can still become literal.
Keep it in source order before the rejecting byte.
A parent closer can reject an empty inner opener.
The parent closer must still participate in its own run.

An unmatched marker can be restored only
while its content remains wholly undecided.
After a word or code item has reached the sink,
the opening position is irrevocable.
Do not move a recovered marker to a later word.
A block boundary ends outstanding style contexts.

## Inline code

An opening backtick run selects the closing length.
Keep literal content until a matching close or recovery.
A possible closing run can cross source fragments.
Do not interpret embedded links or emphasis.
Keep code-local whitespace according to its rules.

A matching count remains provisional through the last tick.
The next non-tick or EOF proves the length of the run.
A longer or shorter run belongs to the literal payload.
The byte that confirms closure also decides punctuation attachment.
Place the code at the current geometry at that boundary.
Process any unconsumed neighbor in its enclosing context.
An enclosing emphasis resumes after the code.

## Links

The label and destination form one syntax decision.
An escaped closing bracket cannot end a label.
Balanced destination parentheses affect the close.
A malformed candidate returns to literal handling.
No unrelated later word can precede its recovered bytes.

In ANSI the combined retained label and destination
are limited to 1048576 bytes.
The same syntax limit applies independently to inline code.
Report overflow as a parse error.
A word storage cap does not replace this limit.

### Visible label

Interpret supported label styles while measuring and emitting.
Use the same span traversal for both.
The visible first word excludes syntax delimiters.
A leading plain parenthesis has its own style.
A split word preserves every applicable style change.
A target never inherits label formatting bytes.

With OSC8 enabled the target is terminal metadata.
The visible label can wrap.
With OSC8 disabled the destination is visible.
A following closing parenthesis is separate source input.
Only attach one after it actually arrives.

### Explicit addresses

An angle autolink is a confirmed construct.
Its scheme can differ from the bare prefix set.
Use the confirmed classification during layout.
A displayed short label preserves complete characters.
The target can keep the full address.

### Bare addresses

Recognize only a contiguous supported prefix.
Fold ASCII case for the prefix comparison.
At most eight bytes are needed.

| Form | Prefix length |
| --- | --- |
| `http://` | 7 |
| `https://` | 8 |
| `ftp://` | 6 |
| `git://` | 6 |
| `//` | 2 |
| `www.` | 4 |

An isolated dot or slash does not start speculation.
A later slash cannot retroactively classify ordinary text.
A recognized address can contain literal wildcard characters.
Do not parse arbitrary embedded styling in a bare address.
A surrounding emphasis span can close at its boundary.

Permit a matching closing run and a trailing mark
while checking for the end of the address.
Resolve the bounded candidate in source order.
Ambiguous overlapping styles have no global recovery.
Never read later words to improve address recognition.

A lexical scheme can be recognized in discarded text.
That fact controls bracket parsing in an IPv6 host.
Only retained evidence can enable terminal autowrap.
This prevents a discarded address from changing
the wrapping of an earlier retained prefix.
