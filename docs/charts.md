# Chart fences

A chart fence uses a `mdf-*chart` info string, optional comma-separated
options and comma-separated `label,value` rows. A header is optional.
The renderer plots rows with a nonempty label and a finite, nonnegative
value. Percentages use the sum of the values.

````markdown
```mdf-bar-chart,sort=desc,colored-bars=on
Stage,Count
Build,40
Test,25
Ship,10
```
````

| Fence | Layout |
| --- | --- |
| `mdf-bar-chart` or `mdf-horizontal-bar-chart` | One row per value, with label, bar and optional percentage |
| `mdf-vertical-bar-chart` | Bars on a shared axis, with compact ticks for dense labels |
| `mdf-tile-chart` | One 100% stacked bar, a percentage row and a raw-value legend |

| Option | Behavior |
| --- | --- |
| `sort` or `sort=desc` | Sort descending |
| `sort=asc` | Sort ascending |
| `colored-bars=off` | Use one theme accent instead of cycling accents |
| `disable-percentage` | Hide percentages on horizontal bars |

`ascending` and `descending` are aliases for `asc` and `desc`.
`sort=off` or `sort=none` keeps input order.
`colored-bars` and `disable-percentage` accept boolean forms
`on`/`off`, `yes`/`no` and `true`/`false`. Underscore spellings and
`disable-percent` also work. Tile charts retain their percentage rows.

Charts use the active theme in styled ANSI and HTML. Escape-free
terminal output keeps Unicode shapes and values. ANSI charts use the
available width after margins. HTML centers the chart within
`html_content_width_ch`, set by `--html-content-width` or `-w` in `cmdf`.
See [streaming retention limits](streaming.md#retention-limits).
