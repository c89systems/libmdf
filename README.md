# libmdf

C89/POSIX Markdown rendering for ANSI terminals and HTML, with the
`cmdf` command and Lua 5.5 bindings. It supports headings, emphasis,
links, lists, quotes, code, tables, and chart fences.

Each ANSI output decision triggers one synchronous sink write at the
earliest input boundary that determines the bytes and their placement.
[Feed Markdown](docs/streaming.md) one token at a time, including across
word and UTF-8 boundaries.

## Use cmdf

Download an SDK, CLI or Lua package from
[GitHub Releases](https://github.com/c89systems/libmdf/releases), or build
and install the static Linux CLI from a checkout.

```sh
make build
make install
```

```sh
cmdf document.md
cmdf --html document.md -o document.html
cmdf --deck slides.md -o slides.html
cmdf -p notes.txt
```

The pager renders `.md` as Markdown, word-wraps literal `.txt` within the
configured margins, and hard-wraps other files at the terminal edge.

See [installation and linking](docs/installation.md) for supported targets,
install paths and SDK integration. Run `cmdf --help` for flags and see the
[cmdf guide](docs/cli.md) for output and pager behavior.

## Embed in C

The following example materializes a short result. See
[streaming](docs/streaming.md) for incremental input and callback output.

```c
#include <libmdf.h>
#include <stdio.h>

int main(void)
{
    mdf *renderer;
    char *out;

    if (mdf_create(MDF_FORMAT_ANSI, NULL, &renderer) != MDF_OK)
        return 1;
    if (renderer->render_cstr(renderer, "# hello\n\nworld\n", &out) != MDF_OK) {
        renderer->destroy(renderer);
        return 1;
    }
    fputs(out, stdout);
    renderer->string_free(renderer, out);
    renderer->destroy(renderer);
    return 0;
}
```

## Use Lua

Install the libmdf Lua 5.5 package against the matching C SDK.

```lua
local mdf = require("libmdf")
io.write(mdf.render("# hello\n\nworld\n", { ansi_mode = "off" }))
```

## Guides

| Guide | Contents |
| --- | --- |
| [Installation](docs/installation.md) | Packages, CMake, pkg-config and install paths |
| [cmdf](docs/cli.md) | Output selection, traces, OSC8 and pager controls |
| [C API](docs/c-api.md) | Ownership, literal text and themes |
| [Lua](docs/lua.md) | Callbacks, handles and incremental documents |
| [Streaming](docs/streaming.md) | Decision boundaries, retention, layout and links |
| [HTML](docs/html.md) | Documents, slide decks, fonts and branding |
| [Charts](docs/charts.md) | Chart fences, CSV data and layout |
| [Development](docs/development.md) | Builds, verification, goldens and benchmarks |

## License

libmdf, cmdf and the Lua bindings use the [MIT license](LICENSE).
JetBrains Mono uses the SIL Open Font License. SDK and CLI archives
include its `OFL.txt` attribution.
