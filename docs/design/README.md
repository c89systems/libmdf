# Renderer design

libmdf takes arbitrarily fragmented Markdown
and delivers irrevocable output to a synchronous sink.
The primary use case is a program displaying tokens
while the producer is still generating a document.

## Reading order

1. [Sessions and writes](sessions.md)
   defines the lifetime of a decision.
2. [Source structure](blocks.md)
   selects the owner of the next byte.
3. [Tables](tables.md)
   defines when a row becomes independent.
4. [Inline decisions](inline.md)
   resolves syntax and identifies visible words.
5. [Column layout](layout.md)
   turns those words into positioned output.
6. [Backend boundaries](backends.md)
   describes terminal, HTML and pager behavior.
7. [Conformance](conformance.md)
   specifies observable checks.

See also the [public streaming contract](../streaming.md)
and [C API](../c-api.md).

## Smallest useful decision

An emission becomes due as soon as the renderer knows
the next output group, its placement and its bytes.
Ask whether changing the unseen suffix could change
any of those three properties under the current options.
If the answer is no, deliver the group now.

A consumer does not have to request a flush.
A producer does not have to supply another token.
A short read is an arbitrary cut in the input.
Function return is an arbitrary cut in the output.

Consider a plain paragraph at ample width.

| Input so far | Newly settled output | Reason for any delay |
| --- | --- | --- |
| `H` | none | A longer word can wrap |
| `Hello` | none | The word can grow |
| `Hello ` | `Hello` | The separator can become a newline |
| `Hello w` | none | The second word can grow |
| `Hello world ` | space, then `world` | The second separator can wrap |
| EOF | newline | No more words |

The separator and word are distinct writes.
Their decisions can share the same source byte.
A callback can observe one before the other.
An error on the second leaves the first committed.

For a long paragraph this pattern repeats
without waiting for a full stop.
For a list the marker has its own decision.
Resolving the marker does not require the entire item.
A nested span does not delay an earlier, complete word.
A closing emphasis run may still require a right neighbor.

### What changes the question

The terminal width affects placement.
Current line occupancy affects placement.
An open hyperlink affects framing.
A pending escape can change visible bytes.
A matched code run changes the meaning of its contents.
A structural prefix changes the available columns.
A later table row can affect full-table widths.

The producer's buffer size affects none of these.
The requested transport flush affects none of these.
Availability of a free allocation affects none of these.
A memory limit can restrict what survives a decision.
It cannot turn a partial word into a complete one.

## Ownership

One owner answers each question.
Information travels forward through the following boundaries.

| Question | Authority | Result |
| --- | --- | --- |
| Can input enter this session? | Public receiver | Active call and sink |
| Is the byte terminal control input? | Input filter | Markdown bytes |
| Is the initial metadata decided? | Document probe | Accepted metadata or ordinary source |
| Does this line belong to a table? | Table filter | Row or source span |
| What kind of block starts here? | Block parser | Structural token |
| What did the marker mean? | Inline parser | Text or style transition |
| What text survives the cap? | Word store | Retained prefix |
| What fits? | Layout | Output groups |
| Which bytes reached the consumer? | Sink | Successful writes |
| How can a view be revisited? | Pager | Source position |

The implementation can call the next owner directly.
These boundaries require no intermediate token queue,
whole-document syntax tree or background worker.
A local text slice can refer to input for the current call.
Any bytes needed after return require explicit retention.

### Single authority for a pending decision

A pending placement has one pre-decision cursor.
It can describe a code span or a visible destination.
The type determines how to recompute the placement.
Both use the same cursor snapshot.
The snapshot contains no durable output handle.
A consumed decision relinquishes its snapshot.

A block has source indentation and rendered indentation.
The list entry supplies both values.
Tables, fences and indented code share the mapping.
A child cannot derive source indentation
by counting emitted whitespace.

An inline delimiter has a left context.
The context describes input even after clipping.
Visible width describes only retained output.
A byte lost to truncation cannot grant a new budget
or disappear from the syntax decision.

### Commit rules

1. Decide the group locally.
2. Check capacity for that group.
3. Prepare the bytes without calling a public observer.
4. Invoke the sink exactly once.
5. Report a successful write exactly once to the trace.
6. Continue only on success.

A speculative layout cannot call the user's sink.
A completed write cannot move to another row.
An error cannot cause a retry of the same bytes.
A reset can close terminal state.
It cannot undo visible content.

### Bounded work

A producer can stop after any byte.
The renderer keeps just the evidence
required by decisions that have yet to settle.

| Evidence | End of useful lifetime |
| --- | --- |
| UTF-8 prefix | Completion or invalid sequence |
| Possible task marker | Recognition or first incompatible byte |
| Word payload | Word decision |
| Delimiter context | Right neighbor or structural boundary |
| Code placement | Following attachment or boundary |
| Table candidate | Disproof or row recognition |
| Row metrics | End of table |
| HTML line segments | Output of that line |
| Pager window | Eviction or reflow |

Stored capacity may survive for reuse.
Retained content cannot participate in another decision
once its lifetime ends.
Keep high-water capacity separate from logical length.

### Scope of the promises

The incremental ANSI path is the latency reference.
It supports both escape-free and styled terminals.
HTML document generation has its own framing.
Automatic HTML titles require source read-ahead.
An incremental HTML document supplies its title up front.
A deck assembles a slide at a time.
An explicit string-returning convenience method
materializes its result.
A seekable pager may revisit its source.
None of those consumers alters ANSI feed deadlines.

## Compatibility

Keep public receiver layout and callback signatures stable.
Keep allocator pairing and borrowed lifetimes stable.
Keep error status values and terminal cleanup behavior.
Keep the documented language subset.
Ambiguous bare addresses have local rules.
A whole paragraph is never required to revise them.

The normative evidence includes exact write groupings,
exact release bytes and complete rendered goldens.
A visually identical screen can conceal extra writes,
late writes or callbacks occurring during a setter.
Each property needs its own observation.
