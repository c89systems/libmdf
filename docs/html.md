# HTML output

`cmdf --html INPUT.md -o OUTPUT.html` writes a standalone document.
`cmdf` also infers HTML from a `.html` or `.htm` output name and prints a
warning. C uses `MDF_FORMAT_HTML` and Lua uses `{ format = "html" }`.

Set the title with `--title`, `mdf_set_html_title` or the Lua handle's
`set_html_title` before rendering. Source rendering looks for an initial ATX
heading before the first paragraph and uses `mdf` if no title is found.
Incremental HTML requires an explicit title before the first feed.
`--html-content-width` sets the content width in `ch` units. `cmdf -w`
supplies that width when the HTML option is absent.

The renderer escapes text and attributes. Active links permit relative URLs
and the `http`, `https` and `mailto` schemes. Ordinary links open in the
current browsing context. Deck links use a new tab with opener protection.

## Fonts and asset files

HTML and decks embed variable JetBrains Mono WOFF2 faces by default.
`--html-disable-embedded-font` references the matching upstream files.
`--html-font-uri` sets an external base URI. `--html-font-regular-uri`
and `--html-font-italic-uri` override individual references. A URI
selects external output and preserves its query and fragment suffix.

```sh
cmdf --html --html-dump-font report.md -o report.html
```

`--html-dump-font` writes `JetBrainsMono-Regular.woff2` and
`JetBrainsMono-Italic.woff2` beside the HTML output or in the current
directory when writing to stdout. A local base URI, including `file://`,
also determines the dump directory unless you set dump paths. A relative
base URI is resolved against the HTML output directory when `--output`
is set. Remote font bases require local dump destinations.

`--html-dump-font-path` sets a directory.
`--html-dump-font-regular-path` and `--html-dump-font-italic-path` set
individual destinations. These paths resolve against the invocation
directory and leave explicit font URIs intact. Without URIs, `cmdf`
writes relative HTML references. A dump path enables dumping in `cmdf`.
C and Lua require the corresponding dump option explicitly.

`--html-dump-font-force` enables dumping and replaces existing files.
Existing files are otherwise preserved. Force mode refuses symlinks
and special files. `cmdf` protects input, output and stdout from dump
destination aliases.

C exposes these controls in `mdf_options`. Supply custom embedded faces
in `html_font` or get the built-in descriptor with
`mdf_html_jetbrains_mono_font`. See [Lua options](lua.md#options-and-helpers).

## C89 Systems branding

`--c89` applies the [C89 Systems Lights Out](https://c89.systems/lights-out/)
design to HTML documents. This includes branded navigation, a background mark,
a footer, and the `one-dark` theme when no theme is selected. Use
`mdf_options.html_c89` in C or `{ format = "html", c89 = true }` in Lua.

Font dumping also writes `c89-mark.svg` and `c89-systems.svg` beside the
regular face. SVGs inherit its URI base and dump behavior. Without
dumping, default external assets use the C89 Systems URLs for SVGs.
CSS and navigation stay inline. Call
`mdf_html_c89_resolve_dump_paths` or `mdf.html_c89_dump_paths` to resolve
enabled SVG dump destinations before writing.

## Slide decks

```sh
cmdf --deck --transition cross --slide-numbers presentation.md -o slides.html
```

A block-level thematic break such as `---` separates slides. Break-like
lines in fences, charts and continuing lists or quotes stay inside their
blocks. Leading front matter can select `theme: nord` when no explicit
theme is set.

```markdown
# Presentation title

An introduction.

---

# Results

The next slide starts here.
```

| Option | Behavior |
| --- | --- |
| `--transition` or `-x` | `fade` through black (default), `cross` or `hard` |
| `--slide-numbers` | Number slides after the first |
| `--deck-center-front-text` | Center-align first-slide paragraphs |

`--deck` takes precedence over `--html` and the output extension. Decks
accept HTML font, title, theme and content width options. Branding
requires ordinary HTML.

Create decks with `MDF_FORMAT_HTML_DECK` in C or `{ format = "deck" }` in
Lua. Set `deck_transition`, `slide_numbers` and `deck_center_front_text`
in the renderer options. The source API reads lines and buffers each
slide's HTML for heading placement. Use `render` or `render_cstr` in C,
or `render_stream` or `render` in Lua. Decks reject manual tokens and
incremental input.

Open the HTML file in a browser. The first slide centers its content
block. Later slides place a leading heading above the body. The browser
fits body text to the viewport and provides scrolling for dense slides.

| Keys | Action |
| --- | --- |
| Right, Down, Space, Page Down, `j` | Next slide |
| Left, Up, Page Up, `k` | Previous slide |
| Home, `g` | First slide |
| End, `G` | Last slide |
| `o` | Previous deck position |
| `f` | Toggle fullscreen |

Touch swipes navigate slides. The URL hash keeps the slide position.
Reduced-motion preferences disable animations, and keyboard focus follows
the visible slide.
