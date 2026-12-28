# Sessions and writes

## Renderer lifetime

A renderer instance owns configuration,
reusable allocation capacity and a current document.
A receiver binding borrows a sink.
The caller owns callback userdata.

Resolve output policy at construction.
The policy selects terminal styles and OSC8 use
independently of the configured geometry.
The destination descriptor can inform automatic selection.
Rendering itself uses the sink callbacks.

Preserve method order in the public receiver.
Keep the reserved entries unused.
Place implementation changes in private storage.
Instance state cannot live in a mutable global variable.

### Document interfaces

| Interface | Producer | Finalization |
| --- | --- | --- |
| Source | Read callback | Zero-byte successful read |
| Incremental | Nonempty feeds | Finish document |
| Manual | Structural and inline tokens | Finish |
| Literal | Literal text in an admissible context | Same as manual |
| String result | Borrowed string | End of supplied string |

A source callback can return fewer bytes than requested.
Keep reading until EOF or error.
A read failure cannot confirm pending syntax.
Do not emit an EOF interpretation on that failure.

A source render owns its active call until return.
It uses the same block decisions as incremental input.
The source adapter is responsible for read granularity.
Read-ahead for automatic HTML titles belongs there.

### Incremental transitions

An idle renderer accepts a feed without a begin call.
The first accepted feed establishes document state.
An idle transport flush does not start a document.
A finalization can end an empty document.

| State | Operation | Effect |
| --- | --- | --- |
| Ready | Feed | Enter active parsing |
| Active | Feed | Advance input |
| Active | Flush | Preserve every pending decision |
| Active | Finish document | Settle EOF once |
| Finished | Feed | Reject |
| Finished | Flush | Reject |
| Finished | Finish document | Reject |
| Finished | Begin document | Clear document history |
| Failed | Further document output | Reject |
| Failed | Reset | Discard failed document |

A caller may explicitly abandon a document by reset.
Do not silently begin another after success or failure.
A new document cannot inherit pending punctuation,
an incomplete code point, style debt or a charged word.

### Manual input

The token kind selects the parser entry point.
Validate payload and length before use.
A text token ending midword preserves the word.
Adjacent text tokens supply consecutive input.
A literal token skips Markdown recognition.
It still participates in layout.

A literal write requires compatible inline state.
Reject an unresolved construct that cannot accept it.
Resolve pending punctuation in order when allowed.
Preserve the distinction between an empty literal
and an explicit line break.

Manual EOF runs the ordinary inline closing logic.
Only the source of structural events is different.
Pending text cannot depend on a synthetic final token
that only the source parser would produce.

### Sink selection

Receiver operations borrow the installed binding.
An explicit-sink call borrows its argument for that call.
The active sink takes precedence during a callback.
Restore the previous call state on every exit.

Replacing a receiver binding ends use of the old one.
Close enabled terminal state on that sink first.
The replacement still takes effect if cleanup fails.
An identical binding leaves pending decisions intact.

Reset closes live output framing when required.
Escape-free output needs no terminal cleanup.
Drop unresolved input without interpreting it as EOF.
Destroy releases all owned capacities.

### Callback safety

A callback observes a synchronous call chain.
Its bytes are borrowed through return.
The caller may copy them for downstream use.
The renderer does not own a downstream queue.

Allow geometry changes from a source callback.
The callback can run between two parser advances.
Reject geometry mutation from a sink or trace.
Reject reset or rebinding inside active calls.
Reject reentrant production on the same renderer.

An output allocation must remain valid while observed.
The trace receives the exact successful write slice.
An observer cannot request a partial acknowledgement.
There is no asynchronous completion protocol.

## Group assembly

Use a single capacity calculation for replacement
and extension of the emission buffer.
Replacement starts with zero bytes of useful data.
Extension preserves the existing prefix.
Both operations apply the same maximum.

For an append of length `n` with `used` bytes in use,
first check that `used` is within the allowed maximum.
Then compare `n` with the remaining capacity.
Do this before adding lengths.
The growth policy can reserve spare capacity
within the configured ceiling.

A physically larger supplied buffer does not increase
the caller's configured maximum.
A fixed supplied buffer cannot silently grow.
A growable owned buffer uses the configured allocator.
Copy only bytes that must survive a move.
The application retains ownership of external memory.

### Internal versus external writes

An internal writer can receive one or more layout groups
for a single unresolved placement.
The groups are candidates for the external sink.
They have no trace events until delivery.

For example, code can move with trailing punctuation.
The decision contains the placement and code bytes.
It ends at the attaching punctuation
or the first character ruling out attachment.
No later word belongs in that decision.

A complete group reaches the public sink whole.
Control sequences attached to a word remain in its group
where specified by the terminal protocol.
Structural writes and separators can be separate.
A row decision consists of several such groups.

### Failure order

| Failure | Visible writes | Trace |
| --- | --- | --- |
| Insufficient capacity | Earlier groups only | Earlier groups only |
| Sink rejects a group | Successful prefix | Successful prefix |
| Trace reports failure | Includes accepted group | Attempted once |
| Later input error | Successful prefix | Successful prefix |

The sink must accept a complete group or fail.
A callback that wrote a partial group before failing
has violated the callback contract.
The renderer cannot infer an accepted prefix.
It never retries a failed callback.

Do not synthesize a reset or extra newline
as compensation for an unsuccessful delivery.
Caller-directed reset is a separate operation.

## Geometry

Use three quantities.

- Physical width is the terminal width.
- The right edge is physical width less right margin.
- Fresh content width is right edge less left margin.

Validate the complete change atomically.
ANSI needs at least three content columns.
A width-only change retains both margins.
An unchanged value preserves pending groups exactly.

### Snapshot

A pending placement can alter provisional line state.
Preserve the following together before layout.

| State | Why it is needed |
| --- | --- |
| Current column | Remaining width |
| Active left margin | Existing line origin |
| Suppressed left margin | Avoid insertion midline |
| Soft wrap and line spacing | Structural separation |
| Last visible character | Attachment context |
| Pending separator | Space versus newline |
| Open quote text | Style restoration |
| OSC8 active and pending reopen | Link framing |
| Outer parenthesis | Attachment to following punctuation |
| Heading style | Resume after inline reset |
| Pending reset | Close previous style |
| Active inline style | Reconstruct the run |

The snapshot describes the cursor before the first
uncommitted group in the placement.
Already delivered prefixes belong to the snapshot.
A provisional prefix can be recomputed.
A delivered prefix cannot.

Store the state once per active placement.
Retain input specific to its kind separately.
Use the same field list to save and restore
fallback destinations and autolinks.
Inline code uses the live cursor when its delimiter resolves.

### Geometry change with a pending placement

1. Read the committed column from the snapshot.
2. Compute the requested geometry.
3. Preserve a committed margin on a nonempty line.
4. Restore the pre-placement cursor.
5. Apply the new geometry.
6. Recalculate only the unresolved placement.
7. Leave all output behind the ordinary decision boundary.

This path cannot call a sink or trace.
If a separator has reached the sink,
it remains even when the new layout needs a newline.
The next fresh line uses the new left margin.

A failed reflow preserves the configured old geometry.
The active document is failed.
The caller owns any source needed to start again.
A successful setter updates future documents too.

### Other pending input

An ordinary word needs no prepared placement.
The eventual word decision reads the latest geometry.
A pending delimiter is a lexical decision.
Geometry cannot decide whether it closes a span.
An unfinished fence line uses its actual occupied columns.
A full table reads geometry when layout becomes due.
A row table reads geometry for future rows and borders.

## Memory ownership

| Resource | Owner | Release event |
| --- | --- | --- |
| Options copied by value | Instance | Destruction |
| Owned title | Instance | Replacement or destruction |
| Bound sink | Application | After unbinding |
| Input fragment | Producer | After return |
| Retained incomplete syntax | Parser | Decision or discard |
| Word file | Word store | Clear or failure |
| Placement input | Layout | Delivery or discard |
| Reusable output buffer | Renderer or caller | Destruction or caller release |
| Callback slice | Renderer | End of callback |
| Returned complete string | Caller | Matching release function |

Allocation hooks must be paired.
A custom allocator may omit reallocation.
A copy-and-free fallback must know the old allocation size.
Failure leaves the old allocation valid until cleanup.

Pool limits constrain reusable free storage.
Live objects and parser capacities are separate.
Transient setup scratch must not pin large reusable blocks
through unrelated long-lived small allocations.

### Reset order

First end active output framing where allowed.
Release parser-owned tables, probes and fence scratch.
Release word files and logical charges.
Discard unresolved placements and callback references.
Clear per-document lexical and cursor history.
Keep options, configured limits and reusable buffers.
Initialize backend state for the next document.

A pending UTF-8 lead byte belongs to the old document.
A saved nested delimiter belongs to the old document.
A pending link destination belongs to the old document.
No active length may outlive its owner.

## Error classification

Invalid API use reports an argument or state error.
Allocation and emission capacity failures report memory errors.
A bounded syntax decision exceeding its limit reports a parse error.
Word clipping follows its separate successful-prefix policy.
Source, sink and word-file failures report I/O errors.
Use the public status at the API boundary.
Keep context in the error message for the caller.

Preserve the first causal failure through cleanup.
A cleanup operation cannot convert failure into success.
In particular, a failed word-file read
cannot masquerade as an empty word at EOF.
