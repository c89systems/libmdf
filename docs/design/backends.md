# Backend boundaries

## Terminal output

The terminal backend owns the live line,
style framing and physical cursor.
It accepts structural events and visible inline content.
It returns synchronous status to the parser.

A terminal decision can contain control sequences.
A caller can request escape-free output.
Filtering source control input is separate
from disabling generated style sequences.

Resolve automatic OSC8 support from the environment
and destination policy without probing the terminal.
An explicit choice takes precedence over detection.
Tests of terminal interaction use an isolated PTY.

### Emission tracing

Record a trace only after the external write succeeds.
The event reports the same bytes and length.
Trace a visible separator like any other group.
A private cell renderer has no external trace.
An HTML bridge consumes terminal events internally.
Internal style interpretation cannot create extra
public terminal trace events.

## HTML

Source HTML can select an automatic title.
The head is due before body content.
Title selection can therefore read source ahead
and supply that source again to the body parser.
This operation is intentional.
It does not replay a delivered body.

Incremental HTML requires an explicit title.
Write the document shell according to the HTML lifecycle.
Escape text, attributes and CSS in their own contexts.
A fragment omits the surrounding document shell.

### Bridge

The HTML backend uses terminal presentation information
to identify styles, destinations and line roles.
Keep bridge settings local to the conversion.
Restore the outer renderer's options on exit,
including failure paths.

A terminal control sequence may span bridge writes.
Carry the decoder state through those writes.
An SGR sequence changes the current style.
An OSC8 opening establishes a link identity.
Its closing clears the active link.
The framing bytes never become visible label text.

Use the same control decoder for table cells
and ordinary document content.
Let the consumer select where plain bytes are sent.
A failed target allocation must propagate failure.
Discard a partial control sequence on document reset.

### Line structure

Some lines can stream directly as ordinary text.
Some need prefix classification before markup is known.
Keep a possible structural prefix separate
from following linked or styled content.

A flattened line is useful for measuring a prefix.
Segment identity remains authoritative for output.
A linked greater-than sign is label text.
A literal hash in a code block is code.
A quoted heading needs a heading token.

A structural line has two ranges.

1. Prefix with its own structural appearance.
2. Body with its original inline segments.

End the prefix before linked content.
Open a heading span around the heading body.
Emit the contained link and styles from its segments.
Close the heading before closing line wrappers.
EOF suppresses only the final newline.

### Link identity

Assign a new identity for each opened link.
Two adjacent links can have equal targets.
They retain separate activation and focus behavior.
A style change within a label keeps its link open.
Only the inner styled span changes.
Close the anchor when the link identity ends.

A heading label with plain, bold and plain portions
has a single accessible name.
A quoted variant uses the same rule.
The quote prefix remains outside the anchor.

### Fonts and assets

An explicit source URI controls the corresponding face.
Embedded data and offset readers have borrowed lifetimes.
Base64 encoding carries at most a partial input group
between bounded source reads.
A reader failure is an output failure.

Regular and italic local assets must be distinct.
Validate aliases before writing.
Never truncate an aliased source or another asset.
Transient path buffers use the backing allocator.
Keep only the resolved configuration for rendering.

### Decks

A deck is a synchronous source feature.
The slide renderer consumes one source line at a time.
The active parser supplies list, quote, table and fence ownership
before the next line can separate slides.
A slide separator inside code is literal.
Keep the rendered HTML of the current slide for layout.
A slide heading can include nested spans and anchors.

Find the matching closing span of the outer heading
while accounting for nested style spans.
Move the complete heading into the slide header.
Keep its link and surrounding text together.
The slide body starts after the outer span.
Keep cover and slide numbering decisions separate.

## Pager

A pager has a different lifetime from a renderer.
It displays a bounded window of a revisitable document.
Navigation can revisit existing display rows.
Reflow creates a new presentation from caller-owned source.

### Input policy

| Mode | Default layout |
| --- | --- |
| Markdown | Renderer handles syntax and margins |
| Text | Literal, word wrap with margins |
| Raw | Literal, physical edge splitting |
| Auto | Select by filename |

Auto recognizes Markdown for `.md` and text for `.txt`.
Other names select raw.
The wrapping override affects literal modes only.
Markdown always uses its renderer's layout.

Literal mode shows control characters safely.
A tab advances to the next eight-column stop.
Its spaces remain searchable when the next word moves to a new row.
A carriage return may be part of CRLF.
Retain it until the next character or EOF.
A standalone return displays as `^M`.

A pending literal word can cross a source read.
Its source position survives until placement.
A display unit wider than the remaining content area
can require less left padding than requested.
Keep physical rows consistent with viewport accounting.

### Cache and navigation

The seekable API requires a stable source.
The minimum cache is 65536 bytes.
Retain display rows and their source positions.
Index metadata has a separate bound.
The compatibility forward-only source adapter
materializes at most one MiB of input.

A cached page turn must not restart source rendering.
Forward navigation can continue the live parser.
Reverse navigation can use a retained window
or revisit an evicted source range.
A large table can produce many rows
from a single source decision.
Keep the requested range through that transition.

Evict text, row metadata and tab positions together.
A tail jump discarding the window also discards its index.
No offset in a new window can refer to an evicted tab.

### Search and resize

Search operates on visible text.
Control framing and soft wraps do not create matches.
Case folding can produce several characters per scalar.
Associate results with their original visible positions.

Capture the selected match and viewport separately.
Repeated text requires a source-relative identity.
A tab can change its displayed length after reflow.
Use a stable non-tab byte in a match where possible.
Account for pending word and standalone return state
before settling a literal anchor.

On resize, rerender into a fresh window.
Continue until the target is actually observable.
An arbitrary transport chunk cannot prove absence.
Restore the selected occurrence when it still exists.
A viewport move alone cannot change the selection.

### Terminal ownership

Save terminal state before entering interactive mode.
Restore it on normal exit, cancellation and failure.
Only the interactive session owns screen updates.
A caller's ordinary Markdown sink is never rewound.
Cancellation checks bound prolonged navigation work.

## C, Lua and command line

The C API is the authority for render decisions.
Lua wrappers preserve callback order and failures.
A Lua string can contain NUL.
Pass its explicit byte length through the binding.
An incremental handle respects the same flush and EOF rules.

The CLI adapts file descriptors to source and sink callbacks.
A simulated chunk size changes the transport only.
Explicit margins reach the same geometry calculation.
Terminal selection and formatting are distinct options.
A trace file describes public deliveries.

No binding may queue a paragraph before invoking a sink.
A helper returning a complete result owns that materialization.
Streaming callers must be able to consume each decision
without waiting for a full result object.
