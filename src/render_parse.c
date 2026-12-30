#include "render_internal.h"

#include <limits.h>
#include <stdint.h>

#define MDF_TABLE_CELL_RENDER_WIDTH 1000000000

/* Keep source tab stops across containers. A tab immediately after
 * '>' contributes one separator column and up to three spaces to
 * the inner prefix. Further indentation uses local tab stops. */
typedef struct prefix_cursor {
    unsigned char column;
    unsigned char extra;
} prefix_cursor;

static void advance_prefix(prefix_cursor *cursor, char ch)
{
    cursor->extra = ch == '\t' ? 3 - cursor->column : 0;
    if (ch != '\r') cursor->column = (cursor->column + 1 + cursor->extra) % 4;
}

enum list_prefix_kind { LIST_PREFIX_NONE, LIST_PREFIX_ITEM, LIST_PREFIX_TASK_BODY };
#define LIST_PREFIX_PADDING_LIMIT 4u

struct parse_state {
    prefix_cursor cursor;
    char prefix[256];
    size_t prefix_len;
    size_t fence_close_ticks;
    size_t fence_tail_len;
    size_t fence_tail_records;
    char fence_tail_byte;
    int fence_info_overflow;
    int fence_close_padding;
    int fence_quotes;
    int fence_quote_space;
    int decided;
    int mode;
    int heading_level;
    size_t thematic_count;
    enum list_prefix_kind list_prefix;
    int list_item_start_pending;
    int pending_soft_space;
    int hard_break;
    size_t trailing_spaces;
    char immediate_spaces[64];
    size_t immediate_spaces_len;
    char list_marker[MDF_LIST_MARKER_CAPACITY];
    size_t list_marker_len;
    int quote_depth;
    int pending_quote_depth;
    unsigned char quote_padding_pending;
    size_t quote_parent; /* innermost list enclosing a quote on this line */
};

typedef struct frontmatter_filter {
    int passthrough;
    char *probe;
    size_t len;
    size_t cap;
    mdf_allocator *allocator;
} frontmatter_filter;

static mdf_status feed_parse_bytes(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, const char *buf, size_t n);
static mdf_status flush_pending_list_item_end(mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink);
static mdf_status flush_pending_list_blank_breaks(mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink);
static mdf_status flush_pending_quote_blank(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, int keep_quote);

static mdf_list_level *current_list(mdf_parser_impl *impl)
{
    return &impl->list_stack[impl->list_stack_len];
}

/* List levels belong to the quote in which they opened, even when
 * a table or code block has already emitted that quote's last line. */
static void trim_quote_lists(mdf_parser_impl *impl, int depth)
{
    while (current_list(impl)->quote_depth > depth) impl->list_stack_len--;
}

/* Look up the container without consuming it. A quote, fence or table
 * prefix may still turn out to be ordinary text in the current item. */
static mdf_list_level *list_container(mdf_parser_impl *impl, int depth, size_t indent)
{
    mdf_list_level *list;

    list = current_list(impl);
    while (list->quote_depth > depth || (list->quote_depth == depth && list->content > indent))
        list--;
    return list->quote_depth == depth ? list : impl->list_stack;
}

/* A new block ends lists inside its quote, but a quote that is
 * itself list content still needs the containing item's indent. */
static mdf_status end_block_lists(mdf_parser_impl *impl, const parse_state *ps, mdf_renderer *renderer, mdf_sink *sink)
{
    impl->list_stack_len = ps->quote_parent;
    return flush_pending_list_item_end(impl, renderer, sink);
}

static void close_fence_tail(mdf_parser_impl *impl)
{
    if (impl->fence_tail != NULL) {
        fclose(impl->fence_tail);
        impl->fence_tail = NULL;
    }
}

static void parse_reset_line(parse_state *ps, mdf_parser_impl *impl)
{
    int pending_soft_space;

    impl->prev_hard_break = ps->hard_break;
    close_fence_tail(impl);
    pending_soft_space = ps->pending_soft_space;
    memset(ps, 0, sizeof(*ps));
    ps->pending_soft_space = pending_soft_space;
}

static int ascii_lower_char(int c)
{
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int ascii_token_equal(const char *s, size_t len, const char *want)
{
    size_t i;

    for (i = 0; i < len && want[i] != '\0'; i++) {
        if (ascii_lower_char((unsigned char)s[i]) != want[i]) {
            return 0;
        }
    }
    return i == len && want[i] == '\0';
}

static int chart_option_key_equal(const char *src, size_t len, const char *want)
{
    size_t i;

    for (i = 0; i < len && want[i] != '\0'; i++) {
        int c;

        c = ascii_lower_char((unsigned char)src[i]);
        if (c == '_') {
            c = '-';
        }
        if (c != want[i]) {
            return 0;
        }
    }
    return i == len && want[i] == '\0';
}

static void chart_trim_span(const char *src, size_t len, size_t *start, size_t *end)
{
    size_t a;
    size_t b;

    a = 0;
    while (a < len && (src[a] == ' ' || src[a] == '\t')) {
        a++;
    }
    b = len;
    while (b > a && (src[b - 1] == ' ' || src[b - 1] == '\t')) {
        b--;
    }
    *start = a;
    *end = b;
}

static int chart_parse_bool_option(const char *src, size_t len, int *out)
{
    if (ascii_token_equal(src, len, "on") ||
        ascii_token_equal(src, len, "yes") ||
        ascii_token_equal(src, len, "true") ||
        ascii_token_equal(src, len, "1")) {
        *out = 1;
        return 1;
    }
    if (ascii_token_equal(src, len, "off") ||
        ascii_token_equal(src, len, "no") ||
        ascii_token_equal(src, len, "false") ||
        ascii_token_equal(src, len, "0")) {
        *out = 0;
        return 1;
    }
    return 0;
}

static int chart_parse_option(const char *src, size_t len, int *flags)
{
    size_t eq;
    size_t key_start;
    size_t key_end;
    size_t val_start;
    size_t val_end;
    int enabled;

    chart_trim_span(src, len, &key_start, &key_end);
    if (key_start == key_end) {
        return 1;
    }
    src += key_start;
    len = key_end - key_start;
    eq = 0;
    while (eq < len && src[eq] != '=') {
        eq++;
    }
    if (eq == len) {
        if (chart_option_key_equal(src, len, "sort")) {
            *flags &= ~MDF_CHART_FLAG_SORT_ASC;
            *flags |= MDF_CHART_FLAG_SORT_DESC;
            return 1;
        }
        if (chart_option_key_equal(src, len, "colored-bars") ||
            chart_option_key_equal(src, len, "color-bars")) {
            *flags &= ~MDF_CHART_FLAG_MONO_BARS;
            return 1;
        }
        if (chart_option_key_equal(src, len, "disable-percentage") ||
            chart_option_key_equal(src, len, "disable-percent")) {
            *flags |= MDF_CHART_FLAG_DISABLE_PERCENTAGE;
            return 1;
        }
        return 0;
    }
    chart_trim_span(src, eq, &key_start, &key_end);
    chart_trim_span(src + eq + 1, len - eq - 1, &val_start, &val_end);
    if (chart_option_key_equal(src + key_start, key_end - key_start, "sort")) {
        const char *value;
        size_t value_len;

        value = src + eq + 1 + val_start;
        value_len = val_end - val_start;
        *flags &= ~(MDF_CHART_FLAG_SORT_ASC | MDF_CHART_FLAG_SORT_DESC);
        if (ascii_token_equal(value, value_len, "desc") ||
            ascii_token_equal(value, value_len, "descending")) {
            *flags |= MDF_CHART_FLAG_SORT_DESC;
            return 1;
        }
        if (ascii_token_equal(value, value_len, "asc") ||
            ascii_token_equal(value, value_len, "ascending")) {
            *flags |= MDF_CHART_FLAG_SORT_ASC;
            return 1;
        }
        if (ascii_token_equal(value, value_len, "off") ||
            ascii_token_equal(value, value_len, "none")) {
            return 1;
        }
        return 0;
    }
    if (chart_option_key_equal(src + key_start, key_end - key_start, "colored-bars") ||
        chart_option_key_equal(src + key_start, key_end - key_start, "color-bars")) {
        if (!chart_parse_bool_option(src + eq + 1 + val_start, val_end - val_start, &enabled)) {
            return 0;
        }
        if (enabled) {
            *flags &= ~MDF_CHART_FLAG_MONO_BARS;
        } else {
            *flags |= MDF_CHART_FLAG_MONO_BARS;
        }
        return 1;
    }
    if (chart_option_key_equal(src + key_start, key_end - key_start, "disable-percentage") ||
        chart_option_key_equal(src + key_start, key_end - key_start, "disable-percent")) {
        if (!chart_parse_bool_option(src + eq + 1 + val_start, val_end - val_start, &enabled)) {
            return 0;
        }
        if (enabled) {
            *flags |= MDF_CHART_FLAG_DISABLE_PERCENTAGE;
        } else {
            *flags &= ~MDF_CHART_FLAG_DISABLE_PERCENTAGE;
        }
        return 1;
    }
    return 0;
}

static int chart_info_kind(const char *src, size_t len)
{
    size_t start;
    size_t end;
    size_t token_start;
    size_t token_end;
    size_t i;
    int kind;
    int flags;

    chart_trim_span(src, len, &start, &end);
    src += start;
    len = end - start;
    token_end = 0;
    while (token_end < len && src[token_end] != ',') {
        token_end++;
    }
    chart_trim_span(src, token_end, &token_start, &end);
    kind = 0;
    flags = 0;
    if (ascii_token_equal(src + token_start, end - token_start, "mdf-bar-chart") ||
        ascii_token_equal(src + token_start, end - token_start, "mdf-horizontal-bar-chart")) {
        kind = MDF_CHART_KIND_HORIZONTAL_BAR;
    } else if (ascii_token_equal(src + token_start, end - token_start, "mdf-vertical-bar-chart")) {
        kind = MDF_CHART_KIND_VERTICAL_BAR;
    } else if (ascii_token_equal(src + token_start, end - token_start, "mdf-tile-chart")) {
        kind = MDF_CHART_KIND_TILE;
    }
    if (kind == 0) {
        return 0;
    }
    i = token_end;
    while (i < len) {
        size_t next;

        if (src[i] == ',') {
            i++;
        }
        next = i;
        while (next < len && src[next] != ',') {
            next++;
        }
        if (!chart_parse_option(src + i, next - i, &flags)) {
            return 0;
        }
        i = next;
    }
    return kind | flags;
}

/* An opening line and a chart body never coexist. Release a long
 * opening line as soon as its last possible interpretation settles. */
static void release_fence_buffer(mdf_parser_impl *impl)
{
    mdf_free_mem(&impl->allocator, impl->fence_buf, impl->fence_cap);
    impl->fence_buf = NULL;
    impl->fence_len = impl->fence_cap = 0;
}

static int fm_append(frontmatter_filter *fm, const char *src, size_t len)
{
    char *next;
    size_t cap;

    if (fm->len + len < fm->len) {
        return -1;
    }
    if (fm->len + len > fm->cap) {
        cap = fm->cap == 0 ? 4096 : fm->cap;
        while (cap < fm->len + len) {
            cap *= 2;
        }
        next = (char *)mdf_realloc_mem(fm->allocator, fm->probe, fm->cap, cap);
        if (next == NULL) {
            return -1;
        }
        fm->probe = next;
        fm->cap = cap;
    }
    memcpy(fm->probe + fm->len, src, len);
    fm->len += len;
    return 0;
}

static int frontmatter_opening_prefix_possible(const char *src, size_t len)
{
    size_t i;
    size_t j;
    char ch;

    if (len == 0) {
        return 1;
    }
    if (len < 3 &&
        (unsigned char)src[0] == 0xef &&
        (len == 1 || (unsigned char)src[1] == 0xbb)) {
        return 1;
    }
    i = 0;
    if (len >= 3 &&
        (unsigned char)src[0] == 0xef &&
        (unsigned char)src[1] == 0xbb &&
        (unsigned char)src[2] == 0xbf) {
        i = 3;
    }
    while (i < len && (src[i] == ' ' || src[i] == '\t')) {
        i++;
    }
    if (i == len) {
        return 1;
    }
    ch = src[i];
    if (ch != '-' && ch != '+' && ch != ';') {
        return 0;
    }
    j = i;
    while (j < len && src[j] == ch) {
        j++;
    }
    if (j - i > 3) {
        return 0;
    }
    if (j - i < 3 && j < len) {
        return 0;
    }
    if (j - i < 3) {
        return 1;
    }
    while (j < len) {
        if (src[j] == ' ' || src[j] == '\t' || src[j] == '\r') {
            j++;
            continue;
        }
        if (src[j] == '\n') {
            return 1;
        }
        return 0;
    }
    return 1;
}

#define TABLE_MAX_COLUMNS 32u
#define TABLE_MAX_RETAINED_ROWS 1024u

typedef struct table_row {
    char *data;
    size_t len;
} table_row;

typedef struct table_prefix {
    size_t start;
    size_t block_start;
    size_t columns;
    prefix_cursor cursor;
    size_t level;
    size_t indent;
    int depth;
    size_t cell_start;
} table_prefix;

typedef struct table_filter {
    mdf_allocator *allocator;
    int state;
    int line_start;
    char *line;
    size_t line_len;
    size_t line_cap;
    char *header;
    size_t header_len;
    size_t header_cap;
    table_row *rows;
    size_t rows_len;
    size_t rows_cap;
    int align[TABLE_MAX_COLUMNS];
    size_t cols;
    int truncated_columns;
    size_t indent_prefix;
    size_t list_depth;
    size_t quote_content_indent;
    int quote_prefix;
    table_prefix prefix;
    size_t header_start;
    int has_header;
    int row_streaming;
    size_t row_widths[TABLE_MAX_COLUMNS];
    /* Row-only column metrics: natural, preferred, then glyph minima. */
    size_t *row_natural_widths;
    size_t row_natural_widths_cap;
    int row_available_width;
    size_t retained_bytes;
    int retention_limit_exceeded;
} table_filter;

static void table_filter_init(table_filter *tf, mdf_allocator *allocator)
{
    memset(tf, 0, sizeof(*tf));
    tf->allocator = allocator;
    tf->line_start = 1;
}

static void table_filter_clear_rows(table_filter *tf)
{
    size_t i;

    for (i = 0; i < tf->rows_len; i++) {
        tf->retained_bytes -= tf->rows[i].len;
        mdf_free_mem(tf->allocator, tf->rows[i].data, tf->rows[i].len + 1);
    }
    tf->rows_len = 0;
}

static void table_filter_clear_header(table_filter *tf)
{
    mdf_free_mem(tf->allocator, tf->header, tf->header_cap);
    tf->retained_bytes -= tf->header_len;
    tf->header = NULL;
    tf->header_len = 0;
    tf->header_cap = 0;
}

static void table_filter_destroy(table_filter *tf)
{
    table_filter_clear_rows(tf);
    mdf_free_mem(tf->allocator, tf->line, tf->line_cap);
    table_filter_clear_header(tf);
    mdf_free_mem(tf->allocator, tf->rows, tf->rows_cap * sizeof(tf->rows[0]));
    mdf_free_mem(tf->allocator, tf->row_natural_widths,
                 3 * tf->row_natural_widths_cap * sizeof(tf->row_natural_widths[0]));
    memset(tf, 0, sizeof(*tf));
}

static int parser_buf_append(mdf_allocator *allocator, char **buf, size_t *len, size_t *cap, const char *src, size_t n)
{
    char *next;
    size_t new_cap;
    size_t need;

    if (n > ((size_t)-1) - *len - 1) {
        return -1;
    }
    need = *len + n + 1;
    if (need > *cap) {
        new_cap = *cap == 0 ? 128 : *cap;
        while (new_cap < need) {
            new_cap *= 2;
        }
        next = (char *)mdf_realloc_mem(allocator, *buf, *cap, new_cap);
        if (next == NULL) {
            return -1;
        }
        *buf = next;
        *cap = new_cap;
    }
    memcpy(*buf + *len, src, n);
    *len += n;
    (*buf)[*len] = '\0';
    return 0;
}

static int fence_append(mdf_parser_impl *impl, const char *src, size_t len)
{
    if (impl->in_chart_block && impl->incremental_limits &&
        len > MDF_MAX_RETAINED_CONSTRUCT_BYTES - impl->fence_len) {
        impl->retention_limit_exceeded = 1;
        return -1;
    }
    return parser_buf_append(&impl->allocator, &impl->fence_buf, &impl->fence_len, &impl->fence_cap, src, len);
}

static int table_filter_append_line(table_filter *tf, const char *src, size_t n)
{
    if (n > MDF_MAX_RETAINED_CONSTRUCT_BYTES - tf->retained_bytes) {
        tf->retention_limit_exceeded = 1;
        return -1;
    }
    if (parser_buf_append(tf->allocator, &tf->line, &tf->line_len, &tf->line_cap, src, n) != 0) {
        return -1;
    }
    tf->retained_bytes += n;
    return 0;
}

static void table_filter_reset_line(table_filter *tf)
{
    tf->retained_bytes -= tf->line_len;
    tf->line_len = 0;
}

/* Every source byte was charged on input. Transfer that charge to
 * the completed row, releasing only stripped quote/indent bytes. */
static int table_filter_add_row(table_filter *tf, const char *src, size_t n, size_t *source_len)
{
    table_row *row;

    if (tf->rows_len == tf->rows_cap) {
        size_t cap;
        table_row *rows;

        cap = tf->rows_cap ? tf->rows_cap * 2 : 8;
        rows = (table_row *)mdf_realloc_mem(tf->allocator, tf->rows, tf->rows_cap * sizeof(*rows), cap * sizeof(*rows));
        if (!rows) return -1;
        tf->rows = rows;
        tf->rows_cap = cap;
    }
    row = &tf->rows[tf->rows_len];
    if (src == tf->header && n + 1 == tf->header_cap) {
        row->data = tf->header;
        tf->header = NULL;
    } else {
        row->data = (char *)mdf_alloc(tf->allocator, n + 1);
        if (!row->data) return -1;
        memcpy(row->data, src, n);
        row->data[n] = '\0';
    }
    row->len = n;
    tf->rows_len++;
    tf->retained_bytes -= *source_len - n;
    *source_len = 0;
    return 0;
}

static size_t table_trim_left(const char *s, size_t start, size_t end)
{
    while (start < end && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r')) {
        start++;
    }
    return start;
}

static size_t table_trim_right(const char *s, size_t start, size_t end)
{
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r')) {
        end--;
    }
    return end;
}

static int table_row_bounds(const char *line, size_t len, size_t *start, size_t *end)
{
    size_t s;
    size_t e;
    size_t i;

    s = table_trim_left(line, 0, len);
    e = table_trim_right(line, s, len);
    if (s >= e) {
        return 0;
    }
    if (line[s] == '|') {
        s++;
    } else if (s >= 4) {
        return 0;
    }
    if (e > s && line[e - 1] == '|') {
        e--;
    }
    for (i = s; i < e; i++) {
        if (line[i] == '|') {
            *start = s;
            *end = e;
            return 1;
        }
    }
    if (line[table_trim_left(line, 0, len)] == '|' || (e > s && line[e - 1] == '|')) {
        *start = s;
        *end = e;
        return e > s;
    }
    return 0;
}

static int table_is_ascii_letter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int table_is_ascii_digit(char c)
{
    return c >= '0' && c <= '9';
}

static int table_is_ascii_whitespace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static size_t table_count_backtick_run(const char *s, size_t len)
{
    size_t count;

    count = 0;
    while (count < len && s[count] == '`') {
        count++;
    }
    return count;
}

static int table_has_closing_backtick_run(const char *s, size_t len, size_t ticks)
{
    size_t i;
    size_t run;

    i = 0;
    while (i < len) {
        if (s[i] != '`') {
            i++;
            continue;
        }
        run = table_count_backtick_run(s + i, len - i);
        if (run == ticks) {
            return 1;
        }
        i += run;
    }
    return 0;
}

static int table_has_closing_bracket(const char *s, size_t len)
{
    int depth;
    int escaped;
    size_t i;

    depth = 1;
    escaped = 0;
    for (i = 0; i < len; i++) {
        if (escaped) {
            escaped = 0;
            continue;
        }
        if (s[i] == '\\') {
            escaped = 1;
            continue;
        }
        if (s[i] == '[') {
            depth++;
        } else if (s[i] == ']') {
            depth--;
            if (depth == 0) {
                return 1;
            }
        }
    }
    return 0;
}

static int table_has_closing_link_destination(const char *s, size_t len)
{
    int depth;
    int escaped;
    char quote;
    size_t i;

    depth = 1;
    escaped = 0;
    quote = '\0';
    for (i = 0; i < len; i++) {
        if (escaped) {
            escaped = 0;
            continue;
        }
        if (s[i] == '\\') {
            escaped = 1;
            continue;
        }
        if (quote != '\0') {
            if (s[i] == quote) {
                quote = '\0';
            }
            continue;
        }
        if (s[i] == '"' || s[i] == '\'') {
            quote = s[i];
            continue;
        }
        if (s[i] == '(') {
            depth++;
        } else if (s[i] == ')') {
            depth--;
            if (depth == 0) {
                return 1;
            }
        }
    }
    return 0;
}

static int table_angle_span_end(const char *s, size_t len)
{
    size_t i;
    char quote;

    if (len < 3 || s[0] != '<') {
        return -1;
    }
    quote = '\0';
    for (i = 1; i < len; i++) {
        if (quote != '\0') {
            if (s[i] == quote) {
                quote = '\0';
            }
            continue;
        }
        if (s[i] == '"' || s[i] == '\'') {
            quote = s[i];
            continue;
        }
        if (s[i] == '>') {
            return (int)i;
        }
    }
    return -1;
}

static int table_is_autolink_angle_body(const char *body, size_t len)
{
    size_t i;
    size_t at;
    size_t colon;

    if (len == 0) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        if (table_is_ascii_whitespace(body[i])) {
            return 0;
        }
    }
    at = len;
    for (i = 0; i < len; i++) {
        if (body[i] == '@') {
            at = i;
            break;
        }
    }
    if (at > 0 && at < len - 1) {
        for (i = 0; i < len; i++) {
            if (body[i] == '<' || body[i] == '>') {
                return 0;
            }
        }
        return 1;
    }
    colon = len;
    for (i = 0; i < len; i++) {
        if (body[i] == ':') {
            colon = i;
            break;
        }
    }
    if (colon == 0 || colon >= len) {
        return 0;
    }
    for (i = 0; i < colon; i++) {
        if (i == 0) {
            if (!table_is_ascii_letter(body[i])) {
                return 0;
            }
        } else if (!table_is_ascii_letter(body[i]) &&
                   !table_is_ascii_digit(body[i]) &&
                   body[i] != '+' && body[i] != '.' && body[i] != '-') {
            return 0;
        }
    }
    for (i = colon + 1; i < len; i++) {
        if (body[i] == '<' || body[i] == '>') {
            return 0;
        }
    }
    return 1;
}

static int table_is_html_tag_angle_body(const char *body, size_t len)
{
    size_t i;
    char quote;

    if (len == 0) {
        return 0;
    }
    if (len >= 3 && memcmp(body, "!--", 3) == 0) {
        for (i = 3; i + 1 < len; i++) {
            if (body[i] == '-' && body[i + 1] == '-') {
                return 1;
            }
        }
        return 0;
    }
    if (body[0] == '/') {
        body++;
        len--;
    }
    if (len == 0 || !table_is_ascii_letter(body[0])) {
        return 0;
    }
    i = 1;
    while (i < len && (table_is_ascii_letter(body[i]) || table_is_ascii_digit(body[i]) || body[i] == '-')) {
        i++;
    }
    if (i == len) {
        return 1;
    }
    if (body[i] != '/' && !table_is_ascii_whitespace(body[i])) {
        return 0;
    }
    quote = '\0';
    for (; i < len; i++) {
        if (quote != '\0') {
            if (body[i] == quote) {
                quote = '\0';
            }
            continue;
        }
        if (body[i] == '"' || body[i] == '\'') {
            quote = body[i];
        }
    }
    return quote == '\0';
}

static int table_protected_angle_mode(const char *s, size_t len)
{
    size_t end;

    if (len < 3 || s[0] != '<') {
        return 0;
    }
    end = 1;
    while (end < len && s[end] != '>') {
        end++;
    }
    if (end >= len) {
        return 0;
    }
    if (table_is_autolink_angle_body(s + 1, end - 1)) {
        return 1;
    }
    if (table_is_html_tag_angle_body(s + 1, end - 1)) {
        return 2;
    }
    return 0;
}

static size_t table_next_pipe(const char *line, size_t start, size_t end)
{
    size_t i;
    size_t ticks;
    int escape;
    int bracket_depth;
    int paren_depth;
    int angle_mode;
    int after_bracket;
    char angle_quote;

    escape = 0;
    bracket_depth = 0;
    paren_depth = 0;
    angle_mode = 0;
    after_bracket = 0;
    angle_quote = '\0';
    i = start;
    while (i < end) {
        if (escape) {
            escape = 0;
            i++;
            continue;
        }
        if (angle_mode == 1) {
            if (line[i] == '>') {
                angle_mode = 0;
            }
            i++;
            continue;
        }
        if (angle_mode == 2) {
            if (angle_quote != '\0') {
                if (line[i] == angle_quote) {
                    angle_quote = '\0';
                }
                i++;
                continue;
            }
            if (line[i] == '"' || line[i] == '\'') {
                angle_quote = line[i];
                i++;
                continue;
            }
            if (line[i] == '>') {
                angle_mode = 0;
            }
            i++;
            continue;
        }
        if (line[i] == '\\') {
            escape = 1;
            i++;
            continue;
        }
        if (line[i] == '`') {
            ticks = table_count_backtick_run(line + i, end - i);
            if (!table_has_closing_backtick_run(line + i + ticks, end - i - ticks, ticks)) {
                i += ticks;
                after_bracket = 0;
                continue;
            }
            i += ticks;
            while (i < end) {
                if (line[i] == '`') {
                    size_t close_ticks;

                    close_ticks = table_count_backtick_run(line + i, end - i);
                    if (close_ticks == ticks) {
                        i += close_ticks;
                        break;
                    }
                    i += close_ticks;
                    continue;
                }
                i++;
            }
            after_bracket = 0;
            continue;
        }
        if (line[i] == '[') {
            if (!table_has_closing_bracket(line + i + 1, end - i - 1)) {
                i++;
                continue;
            }
            bracket_depth++;
            i++;
            continue;
        }
        if (line[i] == ']') {
            if (bracket_depth > 0) {
                bracket_depth--;
                after_bracket = bracket_depth == 0;
            }
            i++;
            continue;
        }
        if (after_bracket) {
            after_bracket = 0;
            if (line[i] == '(' && table_has_closing_link_destination(line + i + 1, end - i - 1)) {
                paren_depth = 1;
                i++;
                continue;
            }
        }
        if (line[i] == '(' && bracket_depth == 0) {
            paren_depth++;
            i++;
            continue;
        }
        if (line[i] == ')' && paren_depth > 0) {
            paren_depth--;
            i++;
            continue;
        }
        if (line[i] == '<') {
            int angle_end;

            angle_end = table_angle_span_end(line + i, end - i);
            if (angle_end > 0) {
                angle_mode = table_protected_angle_mode(line + i, (size_t)angle_end + 1);
            } else {
                angle_mode = 0;
            }
            if (angle_mode != 0) {
                i++;
                after_bracket = 0;
                continue;
            }
        }
        if (line[i] == '|' && bracket_depth == 0 && paren_depth == 0) {
            return i;
        }
        after_bracket = 0;
        i++;
    }
    return end;
}

static size_t table_count_cells(const char *line, size_t len)
{
    size_t start;
    size_t end;
    size_t i;
    size_t count;

    if (!table_row_bounds(line, len, &start, &end)) {
        return 0;
    }
    count = 1;
    i = start;
    while (i < end) {
        i = table_next_pipe(line, i, end);
        if (i < end) {
            count++;
            i++;
        }
    }
    return count;
}

static void table_cell_bounds_clamped(const char *line, size_t len, size_t cell, int clamp_tail, size_t *out_start, size_t *out_end)
{
    size_t start;
    size_t end;
    size_t i;
    size_t c;
    size_t seg_start;

    *out_start = 0;
    *out_end = 0;
    if (!table_row_bounds(line, len, &start, &end)) {
        return;
    }
    c = 0;
    seg_start = start;
    i = start;
    while (i <= end) {
        size_t sep;

        sep = i < end ? table_next_pipe(line, i, end) : end;
        if (sep > end) {
            sep = end;
        }
        if (c == cell) {
            if (clamp_tail) {
                sep = end;
            }
            *out_start = table_trim_left(line, seg_start, sep);
            *out_end = table_trim_right(line, *out_start, sep);
            return;
        }
        if (sep == end) {
            return;
        }
        c++;
        seg_start = sep + 1;
        i = sep + 1;
    }
}

static void table_cell_bounds(const char *line, size_t len, size_t cell, size_t *out_start, size_t *out_end)
{
    table_cell_bounds_clamped(line, len, cell, 0, out_start, out_end);
}

static int table_parse_delimiter(table_filter *tf, const char *line, size_t len, size_t cols)
{
    size_t i;
    size_t parse_cols;
    size_t s;
    size_t e;
    int left;
    int right;

    parse_cols = cols > TABLE_MAX_COLUMNS ? TABLE_MAX_COLUMNS : cols;
    for (i = 0; i < parse_cols; i++) {
        table_cell_bounds(line, len, i, &s, &e);
        if (s >= e) {
            return 0;
        }
        left = line[s] == ':';
        right = e > s && line[e - 1] == ':';
        if (left) {
            s++;
        }
        if (right) {
            e--;
        }
        if (s >= e) {
            return 0;
        }
        while (s < e) {
            if (line[s] != '-') {
                return 0;
            }
            s++;
        }
        tf->align[i] = left && right ? 2 : right ? 1 : 0;
    }
    tf->cols = parse_cols;
    tf->truncated_columns = cols > TABLE_MAX_COLUMNS;
    return 1;
}

static size_t table_wire_overhead(size_t cols, mdf_table_wire_mode wire)
{
    if (cols == 0) {
        return 0;
    }
    if (wire == MDF_TABLE_WIRE_SPACE) {
        return (cols - 1) * 2;
    }
    return 3 * cols + 1;
}

static size_t table_total_width(const size_t *widths, size_t cols, mdf_table_wire_mode wire)
{
    size_t i;
    size_t total;

    total = table_wire_overhead(cols, wire);
    for (i = 0; i < cols; i++) {
        total += widths[i];
    }
    return total;
}

static void table_fit_widths(size_t *widths, const size_t *mins, size_t cols, int max_width, mdf_table_wire_mode wire)
{
    size_t i;
    size_t widest;
    size_t widest_width;

    if (max_width <= 0) {
        return;
    }
    while (table_total_width(widths, cols, wire) > (size_t)max_width) {
        widest = cols;
        widest_width = 0;
        for (i = 0; i < cols; i++) {
            if (widths[i] > mins[i] && widths[i] > widest_width) {
                widest = i;
                widest_width = widths[i];
            }
        }
        if (widest == cols) {
            break;
        }
        widths[widest]--;
    }
}

typedef struct table_mem_sink {
    mdf_allocator *allocator;
    int oom;
    char *buf;
    size_t len;
    size_t cap;
} table_mem_sink;

typedef struct table_text_piece {
    const char *text;
    size_t len;
    char *style;
    size_t style_len;
    size_t width;
    int space;
    int wrapped_split;
    int wrapped_word;
} table_text_piece;

typedef struct table_text_line {
    table_text_piece *pieces;
    size_t piece_count;
    size_t piece_cap;
    size_t width;
} table_text_line;

typedef struct table_rendered_cell {
    char *buf;
    size_t len;
    size_t cap;
    table_text_piece *pieces;
    size_t piece_count;
    size_t piece_cap;
    table_text_line *lines;
    size_t line_count;
    size_t line_cap;
} table_rendered_cell;

static int table_ansi_seq_is_reset(const char *s, size_t len);

static char *table_strdup_span(mdf_allocator *allocator, const char *src, size_t len)
{
    char *out;

    out = (char *)mdf_alloc(allocator, len + 1);
    if (out == NULL) {
        return NULL;
    }
    if (len > 0) {
        memcpy(out, src, len);
    }
    out[len] = '\0';
    return out;
}

static int table_piece_append(mdf_allocator *allocator, table_text_piece **pieces, size_t *len, size_t *cap, const table_text_piece *piece)
{
    table_text_piece *next;
    size_t new_cap;

    if (*len == *cap) {
        new_cap = *cap == 0 ? 8 : *cap * 2;
        next = (table_text_piece *)mdf_realloc_mem(allocator, *pieces, *cap * sizeof((*pieces)[0]), new_cap * sizeof((*pieces)[0]));
        if (next == NULL) {
            return -1;
        }
        *pieces = next;
        *cap = new_cap;
    }
    (*pieces)[*len] = *piece;
    (*len)++;
    return 0;
}

static int table_line_append_piece(mdf_allocator *allocator, table_text_line *line, const table_text_piece *piece)
{
    if (table_piece_append(allocator, &line->pieces, &line->piece_count, &line->piece_cap, piece) != 0) {
        return -1;
    }
    line->width += piece->width;
    return 0;
}

static int table_cell_append_line(mdf_allocator *allocator, table_rendered_cell *cell, table_text_line *line)
{
    table_text_line *next;
    size_t new_cap;

    if (cell->line_count == cell->line_cap) {
        new_cap = cell->line_cap == 0 ? 4 : cell->line_cap * 2;
        next = (table_text_line *)mdf_realloc_mem(allocator, cell->lines, cell->line_cap * sizeof(cell->lines[0]), new_cap * sizeof(cell->lines[0]));
        if (next == NULL) {
            return -1;
        }
        cell->lines = next;
        cell->line_cap = new_cap;
    }
    cell->lines[cell->line_count] = *line;
    cell->line_count++;
    line->pieces = NULL;
    line->piece_count = 0;
    line->piece_cap = 0;
    line->width = 0;
    return 0;
}

static void table_text_line_destroy(mdf_allocator *allocator, table_text_line *line)
{
    mdf_free_mem(allocator, line->pieces, line->piece_cap * sizeof(line->pieces[0]));
    memset(line, 0, sizeof(*line));
}

static int table_is_space_codepoint(unsigned long cp)
{
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' || cp == '\v';
}

static int table_mem_write(void *userdata, const char *src, size_t len)
{
    table_mem_sink *m;
    char *next;
    size_t cap;

    m = (table_mem_sink *)userdata;
    if (len == 0) {
        return 0;
    }
    if (m->len + len + 1 < m->len) {
        m->oom = 1;
        return -1;
    }
    if (m->len + len + 1 > m->cap) {
        cap = m->cap == 0 ? 128 : m->cap;
        while (cap < m->len + len + 1) {
            cap *= 2;
        }
        next = (char *)mdf_realloc_mem(m->allocator, m->buf, m->cap, cap);
        if (next == NULL) {
            m->oom = 1;
            return -1;
        }
        m->buf = next;
        m->cap = cap;
    }
    memcpy(m->buf + m->len, src, len);
    m->len += len;
    m->buf[m->len] = '\0';
    return 0;
}

static void table_mem_sink_init(table_mem_sink *mem, mdf_allocator *allocator)
{
    mem->allocator = allocator;
    mem->buf = NULL;
    mem->len = 0;
    mem->oom = 0;
    mem->cap = 0;
}

static void table_mem_sink_release(table_mem_sink *mem)
{
    mdf_free_mem(mem->allocator, mem->buf, mem->cap);
    mem->buf = NULL;
    mem->len = 0;
    mem->oom = 0;
    mem->cap = 0;
}

static int table_nbsp_entity_len(const char *s, size_t len)
{
    if (len >= 6 && memcmp(s, "&nbsp;", 6) == 0) {
        return 6;
    }
    if (len >= 6 && memcmp(s, "&#160;", 6) == 0) {
        return 6;
    }
    if (len >= 6 &&
        s[0] == '&' && s[1] == '#' && s[2] == 'x' &&
        (s[3] == 'a' || s[3] == 'A') &&
        s[4] == '0' && s[5] == ';') {
        return 6;
    }
    return 0;
}

static int table_copy_cell_markdown(mdf_allocator *allocator, const char *src, size_t len, char **out, size_t *out_len)
{
    char *buf;
    size_t cap;
    size_t dst_len;
    size_t i;
    size_t code_ticks;
    size_t ticks;
    int escaped;
    int ent_len;
    const char nbsp[] = "\302\240";

    buf = NULL;
    cap = 0;
    dst_len = 0;
    code_ticks = 0;
    escaped = 0;
    for (i = 0; i < len; ) {
        if (src[i] == '`' && !escaped) {
            ticks = table_count_backtick_run(src + i, len - i);
            if (code_ticks == ticks) {
                code_ticks = 0;
            } else if (code_ticks == 0 &&
                       table_has_closing_backtick_run(src + i + ticks, len - i - ticks, ticks)) {
                code_ticks = ticks;
            }
            if (parser_buf_append(allocator, &buf, &dst_len, &cap, src + i, ticks) != 0) {
                mdf_free_mem(allocator, buf, cap);
                return -1;
            }
            i += ticks;
            continue;
        }
        /* A table pipe escape applies inside code too. Other code
         * backslashes remain literal; ordinary text is unescaped by the
         * inline renderer, so consuming its escape here would do it twice. */
        if (code_ticks > 0 && src[i] == '\\' && i + 1 < len && src[i + 1] == '|') {
            i++;
        }
        if (code_ticks == 0) {
            escaped = !escaped && src[i] == '\\';
        }
        ent_len = table_nbsp_entity_len(src + i, len - i);
        if (ent_len > 0) {
            if (parser_buf_append(allocator, &buf, &dst_len, &cap, nbsp, 2) != 0) {
                mdf_free_mem(allocator, buf, cap);
                return -1;
            }
            i += (size_t)ent_len;
            continue;
        }
        if (parser_buf_append(allocator, &buf, &dst_len, &cap, src + i, 1) != 0) {
            mdf_free_mem(allocator, buf, cap);
            return -1;
        }
        i++;
    }
    if (buf == NULL) {
        buf = (char *)mdf_alloc(allocator, 1);
        if (buf == NULL) {
            return -1;
        }
        buf[0] = '\0';
        cap = 1;
    }
    *out = buf;
    *out_len = dst_len;
    return 0;
}

/* Only the table splitter knows whether a literal <x|y> straddles
 * a separator. An incomplete angle at the end of a cell is ordinary
 * text unless the adjacent cell contains the matching name and '>'. */
static int table_split_angle(const char *src, size_t len, size_t remaining)
{
    size_t i;

    if (len < 2 || remaining <= len + 2 || src[len] != '|') return 0;
    i = len;
    while (i && (table_is_ascii_letter(src[i - 1]) || table_is_ascii_digit(src[i - 1]))) i--;
    if (!i || i == len || src[i - 1] != '<' || !table_is_ascii_letter(src[i]) ||
        (i > 1 && !table_is_ascii_whitespace(src[i - 2]))) return 0;
    i = len + 1;
    while (i < remaining && (table_is_ascii_letter(src[i]) || table_is_ascii_digit(src[i]))) i++;
    return i > len + 1 && i < remaining && src[i] == '>';
}

static int table_render_cell_markdown_to_ansi(mdf_impl *impl,
                                              const char *src,
                                              size_t len,
                                              size_t remaining,
                                              int osc8,
                                              table_mem_sink *mem)
{
    mdf_options opts;
    mdf_renderer *tmp;
    mdf_sink sink;
    mdf_token tok;
    mdf_status st;
    char *cell_src;
    size_t cell_src_len;

    opts = impl->opts;
    /* A table cell's ANSI helper does not render the HTML page shell. */
    opts.html_c89 = 0;
    if (impl->format != MDF_FORMAT_ANSI) opts.ansi_mode = MDF_ANSI_ON;
    opts.width = MDF_TABLE_CELL_RENDER_WIDTH;
    opts.margin_left = 0;
    opts.margin_right = 0;
    opts.osc8 = osc8;
    memset(&opts.emission_buffer, 0, sizeof(opts.emission_buffer));
    opts.write_trace.userdata = NULL;
    opts.write_trace.emit = NULL;
    tmp = NULL;
    cell_src = NULL;
    cell_src_len = 0;
    table_mem_sink_init(mem, &impl->allocator);
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &tmp);
    if (st != MDF_OK || tmp == NULL) {
        return -1;
    }
    if (tmp->set_word_buffer(tmp, impl->word_memory_limit, impl->disable_word_spooling) != MDF_OK) {
        tmp->destroy(tmp);
        return -1;
    }
    ((mdf_impl *)tmp->impl)->table_cell_mode = 1;
    if (table_copy_cell_markdown(&impl->allocator, src, len, &cell_src, &cell_src_len) != 0) {
        tmp->destroy(tmp);
        return -1;
    }
    sink.userdata = mem;
    sink.write = table_mem_write;
    memset(&tok, 0, sizeof(tok));
    tok.type = MDF_TOKEN_TEXT;
    tok.text = cell_src;
    tok.len = cell_src_len;
    st = tmp->set_sink(tmp, &sink);
    if (st == MDF_OK) {
        st = tmp->write_token(tmp, &tok);
    }
    if (st == MDF_OK && ((mdf_impl *)tmp->impl)->inline_mode == ANSI_AUTOLINK &&
        !((mdf_impl *)tmp->impl)->link_in_emphasis && table_split_angle(src, len, remaining)) {
        tok.text = ">";
        tok.len = 1;
        st = tmp->write_token(tmp, &tok);
    }
    if (st == MDF_OK) {
        st = tmp->finish(tmp);
    }
    if (st == MDF_ERROR_IO && !mem->oom) {
        impl->word_error = MDF_ERROR_IO;
        strncpy(impl->error, tmp->error(tmp), sizeof(impl->error) - 1);
        impl->error[sizeof(impl->error) - 1] = '\0';
    }
    tmp->destroy(tmp);
    mdf_free_mem(&impl->allocator, cell_src, cell_src_len + 1);
    if (st != MDF_OK) {
        table_mem_sink_release(mem);
        return -1;
    }
    while (mem->len > 0 && mem->buf[mem->len - 1] == '\n') {
        mem->len--;
        mem->buf[mem->len] = '\0';
    }
    return 0;
}

static int table_add_piece(mdf_allocator *allocator, table_rendered_cell *cell, const char *text,
                           size_t len, size_t width, int space, const char *style, size_t style_len)
{
    table_text_piece piece;

    memset(&piece, 0, sizeof(piece));
    piece.text = text;
    piece.len = len;
    piece.width = width;
    piece.space = space;
    piece.style_len = style_len;
    piece.style = table_strdup_span(allocator, style, style_len);
    if (!piece.style) return -1;
    if (table_piece_append(allocator, &cell->pieces, &cell->piece_count, &cell->piece_cap, &piece) != 0) {
        mdf_free_mem(allocator, piece.style, style_len + 1);
        return -1;
    }
    return 0;
}

static int table_parse_text_pieces(mdf_allocator *allocator, table_rendered_cell *cell, const char *src, size_t len, const char *style, size_t style_len)
{
    size_t i;
    size_t part_start;
    size_t part_width;
    int in_space;

    if (len == 0) {
        return 0;
    }
    i = 0;
    part_start = 0;
    part_width = 0;
    in_space = -1;
    while (i < len) {
        size_t adv;
        unsigned long cp;
        int space;

        if ((unsigned char)src[i] == 0x1b) {
            if (i + 1 < len && src[i + 1] == '[') {
                i += 2;
                while (i < len && (src[i] < '@' || src[i] > '~')) {
                    i++;
                }
                if (i < len) {
                    i++;
                }
                continue;
            }
            if (i + 1 < len && src[i + 1] == ']') {
                i += 2;
                while (i < len) {
                    if (src[i] == '\a') {
                        i++;
                        break;
                    }
                    if ((unsigned char)src[i] == 0x1b && i + 1 < len && src[i + 1] == '\\') {
                        i += 2;
                        break;
                    }
                    i++;
                }
                continue;
            }
        }
        adv = utf8_decode_codepoint(src + i, len - i, &cp);
        if (adv == 0) {
            break;
        }
        space = table_is_space_codepoint(cp) && cp != 0x00a0;
        if (in_space < 0) {
            in_space = space;
            part_start = i;
            part_width = 0;
        } else if (space != in_space) {
            if (table_add_piece(allocator, cell, src + part_start, i - part_start,
                                part_width, in_space, style, style_len) != 0) return -1;
            in_space = space;
            part_start = i;
            part_width = 0;
        }
        part_width += utf8_display_width(cp);
        i += adv;
    }
    if (i == part_start) return 0;
    return table_add_piece(allocator, cell, src + part_start, i - part_start,
                           part_width, in_space > 0, style, style_len);
}

static size_t table_osc_seq_len(const char *s, size_t len)
{
    size_t i;

    if (len < 2 || (unsigned char)s[0] != 0x1b || s[1] != ']') {
        return 0;
    }
    i = 2;
    while (i < len) {
        if (s[i] == '\a') {
            return i + 1;
        }
        if ((unsigned char)s[i] == 0x1b && i + 1 < len && s[i + 1] == '\\') {
            return i + 2;
        }
        i++;
    }
    return 0;
}

static int table_osc_seq_is_close(const char *s, size_t len)
{
    return len >= 7 &&
           (unsigned char)s[0] == 0x1b &&
           s[1] == ']' &&
           s[2] == '8' &&
           s[3] == ';' &&
           s[4] == ';' &&
           ((s[5] == '\a' && len == 6) ||
            ((unsigned char)s[5] == 0x1b && s[6] == '\\'));
}

static int table_parse_styled_cell(mdf_allocator *allocator, table_rendered_cell *cell)
{
    char *style;
    size_t style_len;
    size_t style_cap;
    size_t i;
    size_t text_start;

    style = NULL;
    style_len = 0;
    style_cap = 0;
    i = 0;
    text_start = 0;
    while (i < cell->len) {
        if ((unsigned char)cell->buf[i] == 0x1b && i + 1 < cell->len && cell->buf[i + 1] == '[') {
            size_t seq_end;
            size_t seq_len;

            if (i > text_start) {
                if (table_parse_text_pieces(allocator, cell, cell->buf + text_start, i - text_start, style != NULL ? style : "", style_len) != 0) {
                    mdf_free_mem(allocator, style, style_cap);
                    return -1;
                }
            }
            seq_end = i + 2;
            while (seq_end < cell->len && (cell->buf[seq_end] < '@' || cell->buf[seq_end] > '~')) {
                seq_end++;
            }
            if (seq_end >= cell->len) {
                break;
            }
            seq_len = seq_end - i + 1;
            if (table_ansi_seq_is_reset(cell->buf + i, seq_len)) {
                style_len = 0;
                if (style != NULL) {
                    style[0] = '\0';
                }
            } else if (parser_buf_append(allocator, &style, &style_len, &style_cap, cell->buf + i, seq_len) != 0) {
                mdf_free_mem(allocator, style, style_cap);
                return -1;
            }
            i = seq_end + 1;
            text_start = i;
            continue;
        }
        if ((unsigned char)cell->buf[i] == 0x1b && i + 1 < cell->len && cell->buf[i + 1] == ']') {
            size_t seq_len;

            seq_len = table_osc_seq_len(cell->buf + i, cell->len - i);
            if (seq_len == 0) {
                break;
            }
            if (table_osc_seq_is_close(cell->buf + i, seq_len)) {
                if (i > text_start) {
                    if (table_parse_text_pieces(allocator,
                                                cell,
                                                cell->buf + text_start,
                                                i - text_start,
                                                style != NULL ? style : "",
                                                style_len) != 0) {
                        mdf_free_mem(allocator, style, style_cap);
                        return -1;
                    }
                }
            } else {
                if (i > text_start) {
                    if (table_parse_text_pieces(allocator, cell, cell->buf + text_start, i - text_start, style != NULL ? style : "", style_len) != 0) {
                        mdf_free_mem(allocator, style, style_cap);
                        return -1;
                    }
                }
                if (parser_buf_append(allocator, &style, &style_len, &style_cap, cell->buf + i, seq_len) != 0) {
                    mdf_free_mem(allocator, style, style_cap);
                    return -1;
                }
            }
            i += seq_len;
            text_start = i;
            continue;
        }
        i++;
    }
    if (i > text_start) {
        if (table_parse_text_pieces(allocator, cell, cell->buf + text_start, i - text_start, style != NULL ? style : "", style_len) != 0) {
            mdf_free_mem(allocator, style, style_cap);
            return -1;
        }
    }
    mdf_free_mem(allocator, style, style_cap);
    return 0;
}

static int table_wrap_piece_word(mdf_allocator *allocator, table_rendered_cell *cell,
                                 table_text_line *current, table_text_piece *pieces, size_t piece_count, size_t width)
{
    size_t i;

    for (i = 0; i < piece_count; i++) {
        size_t off;
        size_t run_start;
        size_t run_width;
        table_text_piece *piece;

        piece = &pieces[i];
        off = 0;
        run_start = 0;
        run_width = 0;
        while (off < piece->len) {
            size_t adv;
            unsigned long cp;
            size_t w;

            adv = utf8_decode_codepoint(piece->text + off, piece->len - off, &cp);
            if (adv == 0) {
                break;
            }
            w = utf8_display_width(cp);
            if (width > 0 &&
                current->width + run_width + w > width &&
                (current->width > 0 || run_width > 0)) {
                table_text_piece chunk;

                if (off > run_start) {
                    chunk = *piece;
                    chunk.text = piece->text + run_start;
                    chunk.len = off - run_start;
                    chunk.width = run_width;
                    chunk.wrapped_split = chunk.len != piece->len;
                    chunk.wrapped_word = 1;
                    if (table_line_append_piece(allocator, current, &chunk) != 0) {
                        return -1;
                    }
                }
                if (table_cell_append_line(allocator, cell, current) != 0) {
                    return -1;
                }
                run_start = off;
                run_width = 0;
            }
            run_width += w;
            off += adv;
        }
        if (off > run_start) {
            table_text_piece chunk;

            chunk = *piece;
            chunk.text = piece->text + run_start;
            chunk.len = off - run_start;
            chunk.width = run_width;
            chunk.wrapped_split = chunk.len != piece->len;
            chunk.wrapped_word = 1;
            if (table_line_append_piece(allocator, current, &chunk) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

/* Borrow both runs directly from the cell. The final word takes the
 * same path as every earlier word, including its style transitions. */
static int table_wrap_styled_cell(mdf_allocator *allocator, table_rendered_cell *cell, size_t width)
{
    table_text_line current;
    table_text_piece *pieces;
    size_t i;
    size_t gap;
    size_t word;
    size_t gap_width;
    size_t word_width;

    memset(&current, 0, sizeof(current));
    pieces = cell->pieces;
    i = 0;
    while (i < cell->piece_count) {
        gap = i;
        gap_width = 0;
        while (i < cell->piece_count && pieces[i].space) gap_width += pieces[i++].width;
        if (i == cell->piece_count) break;
        word = i;
        word_width = 0;
        while (i < cell->piece_count && !pieces[i].space) word_width += pieces[i++].width;
        if (width && current.width && current.width + gap_width + word_width > width) {
            if (table_cell_append_line(allocator, cell, &current) != 0) goto fail;
        }
        if (current.width || !gap) {
            for (; gap < word; gap++) {
                if (table_line_append_piece(allocator, &current, pieces + gap) != 0) goto fail;
            }
        }
        if (width && word_width > width) {
            if (current.width && table_cell_append_line(allocator, cell, &current) != 0) goto fail;
            if (table_wrap_piece_word(allocator, cell, &current, pieces + word, i - word, width) != 0) goto fail;
        } else {
            for (; word < i; word++) {
                if (table_line_append_piece(allocator, &current, pieces + word) != 0) goto fail;
            }
        }
    }
    if ((current.piece_count || !cell->line_count) &&
        table_cell_append_line(allocator, cell, &current) != 0) goto fail;
    return 0;
fail:
    table_text_line_destroy(allocator, &current);
    return -1;
}

static void table_rendered_cell_destroy(mdf_allocator *allocator, table_rendered_cell *cell)
{
    size_t i;

    mdf_free_mem(allocator, cell->buf, cell->cap);
    for (i = 0; i < cell->piece_count; i++) {
        mdf_free_mem(allocator, cell->pieces[i].style, cell->pieces[i].style_len + 1);
    }
    mdf_free_mem(allocator, cell->pieces, cell->piece_cap * sizeof(cell->pieces[0]));
    for (i = 0; i < cell->line_count; i++) {
        mdf_free_mem(allocator, cell->lines[i].pieces, cell->lines[i].piece_cap * sizeof(cell->lines[i].pieces[0]));
    }
    mdf_free_mem(allocator, cell->lines, cell->line_cap * sizeof(cell->lines[0]));
    memset(cell, 0, sizeof(*cell));
}

static int table_ansi_seq_is_reset(const char *s, size_t len)
{
    return len == 4 && s[0] == '\033' && s[1] == '[' && s[2] == '0' && s[3] == 'm';
}

static int table_normalize_ansi_lines(mdf_allocator *allocator, char **buf, size_t *len, size_t *cap)
{
    char *out;
    size_t out_len;
    size_t out_cap;
    char *active;
    size_t active_len;
    size_t active_cap;
    size_t i;

    out = NULL;
    out_len = 0;
    out_cap = 0;
    active = NULL;
    active_len = 0;
    active_cap = 0;
    i = 0;
    while (i < *len) {
        if ((unsigned char)(*buf)[i] == 0x1b && i + 1 < *len && (*buf)[i + 1] == '[') {
            size_t seq_end;
            size_t seq_len;

            seq_end = i + 2;
            while (seq_end < *len && ((*buf)[seq_end] < '@' || (*buf)[seq_end] > '~')) {
                seq_end++;
            }
            if (seq_end >= *len) {
                break;
            }
            seq_len = seq_end - i + 1;
            if (parser_buf_append(allocator, &out, &out_len, &out_cap, *buf + i, seq_len) != 0) {
                goto nomem;
            }
            if ((*buf)[seq_end] == 'm') {
                if (table_ansi_seq_is_reset(*buf + i, seq_len)) {
                    active_len = 0;
                    if (active != NULL) {
                        active[0] = '\0';
                    }
                } else if (parser_buf_append(allocator, &active, &active_len, &active_cap, *buf + i, seq_len) != 0) {
                    goto nomem;
                }
            }
            i = seq_end + 1;
            continue;
        }
        if ((*buf)[i] == '\n') {
            if (active_len > 0 && parser_buf_append(allocator, &out, &out_len, &out_cap, "\033[0m", 4) != 0) {
                goto nomem;
            }
            if (parser_buf_append(allocator, &out, &out_len, &out_cap, *buf + i, 1) != 0) {
                goto nomem;
            }
            if (active_len > 0 && parser_buf_append(allocator, &out, &out_len, &out_cap, active, active_len) != 0) {
                goto nomem;
            }
            i++;
            continue;
        }
        if (parser_buf_append(allocator, &out, &out_len, &out_cap, *buf + i, 1) != 0) {
            goto nomem;
        }
        i++;
    }
    if (out == NULL) {
        out = (char *)mdf_alloc(allocator, 1);
        if (out == NULL) {
            goto nomem;
        }
        out[0] = '\0';
        out_len = 0;
        out_cap = 1;
    }
    mdf_free_mem(allocator, *buf, *cap);
    *cap = out_cap;
    *buf = out;
    *len = out_len;
    mdf_free_mem(allocator, active, active_cap);
    return 0;

nomem:
    mdf_free_mem(allocator, out, out_cap);
    mdf_free_mem(allocator, active, active_cap);
    return -1;
}

typedef struct table_word_histogram {
    uint64_t *counts;
    size_t limit;
    uint64_t cost;
    uint64_t active;
    uint64_t overflow;
} table_word_histogram;

static void table_count_word(table_word_histogram *histogram, size_t width)
{
    uint64_t excess;

    if (histogram == NULL || width == 0) return;
    if (width <= histogram->limit) {
        histogram->counts[width]++;
        return;
    }
    excess = width - histogram->limit;
    histogram->cost += 1000 + excess * excess;
    histogram->active++;
    histogram->overflow += excess;
}

/* Styles can divide a word, but only a separator ends it. The same
 * pieces determine the width allocation and the subsequent line cuts. */
static size_t table_measure_word_widths(const table_rendered_cell *cell, table_word_histogram *histogram)
{
    size_t i;
    size_t word;
    size_t widest;

    widest = 1;
    i = 0;
    while (i < cell->piece_count) {
        while (i < cell->piece_count && cell->pieces[i].space) i++;
        word = 0;
        while (i < cell->piece_count && !cell->pieces[i].space) word += cell->pieces[i++].width;
        table_count_word(histogram, word);
        if (word > widest) widest = word;
    }
    return widest;
}

static int table_piece_contains_nbsp(const table_text_piece *piece)
{
    size_t i;

    for (i = 0; i + 1 < piece->len; i++) {
        if ((unsigned char)piece->text[i] == 0xc2 &&
            (unsigned char)piece->text[i + 1] == 0xa0) {
            return 1;
        }
    }
    return 0;
}

static size_t table_piece_max_rune_width(const table_text_piece *piece)
{
    size_t off;
    size_t max_width;

    off = 0;
    max_width = 0;
    while (off < piece->len) {
        size_t adv;
        unsigned long cp;
        size_t w;

        adv = utf8_decode_codepoint(piece->text + off, piece->len - off, &cp);
        if (adv == 0) {
            break;
        }
        w = utf8_display_width(cp);
        if (w > max_width) {
            max_width = w;
        }
        off += adv;
    }
    return max_width;
}

static size_t table_rendered_cell_break_min_width(const table_rendered_cell *cell)
{
    size_t i;
    size_t width;
    size_t word_width;
    size_t word_rune_width;
    int word_has_nbsp;

    width = 0;
    word_width = 0;
    word_rune_width = 0;
    word_has_nbsp = 0;
    for (i = 0; i < cell->piece_count; i++) {
        const table_text_piece *piece;
        size_t piece_rune_width;

        piece = &cell->pieces[i];
        if (piece->space) {
            if (word_has_nbsp && word_width > width) {
                width = word_width;
            }
            if (word_rune_width > width) {
                width = word_rune_width;
            }
            word_width = 0;
            word_rune_width = 0;
            word_has_nbsp = 0;
            continue;
        }
        word_width += piece->width;
        if (table_piece_contains_nbsp(piece)) {
            word_has_nbsp = 1;
        }
        piece_rune_width = table_piece_max_rune_width(piece);
        if (piece_rune_width > word_rune_width) {
            word_rune_width = piece_rune_width;
        }
    }
    if (word_has_nbsp && word_width > width) {
        width = word_width;
    }
    if (word_rune_width > width) {
        width = word_rune_width;
    }
    return width;
}

static int table_render_cell_ansi(mdf_renderer *renderer, const char *line, size_t len, size_t cell, size_t width, int clamp_tail, table_rendered_cell *out)
{
    mdf_impl *impl;
    table_mem_sink mem;
    size_t s;
    size_t e;

    impl = (mdf_impl *)renderer->impl;
    memset(out, 0, sizeof(*out));
    table_cell_bounds_clamped(line, len, cell, clamp_tail, &s, &e);
    if (e > s) {
        if (table_render_cell_markdown_to_ansi(impl, line + s, e - s, len - s, impl->opts.osc8, &mem) != 0)
            return -1;
        if (mem.len && memchr(mem.buf, '\n', mem.len) &&
            table_normalize_ansi_lines(&impl->allocator, &mem.buf, &mem.len, &mem.cap) != 0) {
            table_mem_sink_release(&mem);
            return -1;
        }
        out->buf = mem.buf;
        out->len = mem.len;
        out->cap = mem.cap;
        if (table_parse_styled_cell(&impl->allocator, out) != 0) goto fail;
    }
    if (table_wrap_styled_cell(&impl->allocator, out, width) != 0) goto fail;
    return 0;
fail:
    table_rendered_cell_destroy(&impl->allocator, out);
    return -1;
}

static void table_html_apply_quote_text(mdf_impl *impl, html_state *state)
{
    html_state quote;
    size_t i;

    if (impl->opts.boring) {
        if (impl->theme != NULL && strcmp(impl->theme->name, "default") == 0) {
            return;
        }
        html_state_reset(&quote);
        quote.fg = 0;
    } else {
        html_parse_style_prefix(&quote, mdf_theme_quote_text(impl));
    }
    for (i = 0; i < state->segment_count; i++) {
        html_segment *seg;

        seg = &state->segments[i];
        if (seg->fg == -1 &&
            !seg->bold &&
            !seg->italic &&
            !seg->underline &&
            seg->link_len == 0) {
            seg->fg = quote.fg;
            seg->bold = quote.bold;
            seg->italic = quote.italic;
            seg->underline = quote.underline;
        }
    }
}

static int table_render_cell_html(mdf_renderer *renderer, const char *line, size_t len, size_t cell, int header, int clamp_tail, int quote_prefix, mdf_sink *sink)
{
    mdf_impl *impl;
    table_mem_sink mem;
    size_t s;
    size_t e;
    html_state state;
    int save_boring;

    table_cell_bounds_clamped(line, len, cell, clamp_tail, &s, &e);
    if (e <= s) {
        if ((s != 0 || e != 0) && mdf_write_all(sink, "", 0) != 0) {
            return -1;
        }
        return 0;
    }
    impl = (mdf_impl *)renderer->impl;
    save_boring = impl->opts.boring;
    impl->opts.boring = 0;
    if (table_render_cell_markdown_to_ansi(impl, line + s, e - s, len - s, 1, &mem) != 0) {
        impl->opts.boring = save_boring;
        return -1;
    }
    impl->opts.boring = save_boring;
    html_state_reset(&state);
    if (html_parse_ansi_inline(impl, &state, mem.buf, mem.len) != 0) {
        html_state_release(impl, &state);
        table_mem_sink_release(&mem);
        return -1;
    }
    if (!header && quote_prefix) {
        table_html_apply_quote_text(impl, &state);
    }
    if (html_emit_inline_state(impl, &state, sink, header) != 0) {
        html_state_release(impl, &state);
        table_mem_sink_release(&mem);
        return -1;
    }
    html_state_release(impl, &state);
    table_mem_sink_release(&mem);
    return 0;
}

static int table_render_cell_metrics(mdf_renderer *renderer, const char *line, size_t len, size_t cell, size_t *natural, size_t *preferred_min, size_t *break_min)
{
    mdf_impl *impl;
    table_rendered_cell rendered;
    size_t i;
    size_t max_width;
    size_t max_word;
    size_t min_break;

    impl = (mdf_impl *)renderer->impl;
    if (table_render_cell_ansi(renderer, line, len, cell, 0, 0, &rendered) != 0) {
        return -1;
    }
    max_width = 1;
    for (i = 0; i < rendered.line_count; i++) {
        if (rendered.lines[i].width > max_width) {
            max_width = rendered.lines[i].width;
        }
    }
    max_word = table_measure_word_widths(&rendered, NULL);
    min_break = table_rendered_cell_break_min_width(&rendered);
    table_rendered_cell_destroy(&impl->allocator, &rendered);
    *natural = max_width;
    *preferred_min = max_word > 0 ? max_word : 1;
    *break_min = min_break > 0 ? min_break : 1;
    return 0;
}

static int table_count_cell_words(mdf_renderer *renderer, const char *line, size_t len, size_t cell,
                                  table_word_histogram *histogram)
{
    table_rendered_cell rendered;

    if (table_render_cell_ansi(renderer, line, len, cell, 0, 0, &rendered) != 0) {
        return -1;
    }
    table_measure_word_widths(&rendered, histogram);
    table_rendered_cell_destroy(&((mdf_impl *)renderer->impl)->allocator, &rendered);
    return 0;
}

static int table_column_split_costs(table_filter *tf, mdf_renderer *renderer,
                                    size_t col, uint64_t *costs, size_t limit)
{
    table_word_histogram histogram;
    size_t i;

    /* Wider words already overflow at the widest reachable candidate. */
    memset(&histogram, 0, sizeof(histogram));
    histogram.counts = costs;
    histogram.limit = limit;
    if (tf->has_header &&
        table_count_cell_words(renderer, tf->header, tf->header_len, col, &histogram) != 0) {
        return -1;
    }
    for (i = 0; i < tf->rows_len; i++) {
        if (table_count_cell_words(renderer, tf->rows[i].data, tf->rows[i].len, col, &histogram) != 0) {
            return -1;
        }
    }
    for (i = limit; i > 0; i--) {
        uint64_t entering;

        entering = costs[i];
        costs[i] = histogram.cost;
        histogram.active += entering;
        /* Narrowing by one increases each overflow square by 2x + 1 and
         * incurs the fixed split penalty only for newly overflowing words. */
        histogram.cost += 2 * histogram.overflow + histogram.active + 1000 * entering;
        histogram.overflow += histogram.active;
    }
    return 0;
}

static int table_allocate_constrained_widths(table_filter *tf, mdf_renderer *renderer,
                                             size_t *widths, const size_t *natural,
                                             const size_t *preferred_mins, const size_t *break_mins,
                                             int max_width)
{
    mdf_impl *impl;
    uint64_t *costs[TABLE_MAX_COLUMNS];
    size_t limits[TABLE_MAX_COLUMNS];
    size_t cols;
    size_t i;
    size_t budget;
    size_t total;
    size_t remaining;
    size_t idx;
    uint64_t best_reduction;
    uint64_t best_current_cost;
    size_t best_target;
    int result;

    impl = (mdf_impl *)renderer->impl;
    cols = tf->cols;
    if (max_width <= 0 || cols == 0) {
        return 0;
    }
    for (i = 0; i < cols; i++) {
        widths[i] = break_mins[i] > 1 ? break_mins[i] : 1;
    }
    budget = table_wire_overhead(cols, impl->opts.table_wire_mode);
    budget = (size_t)max_width > budget ? (size_t)max_width - budget : 0;
    total = 0;
    for (i = 0; i < cols; i++) {
        total += widths[i];
    }
    if (budget <= total) {
        return 0;
    }
    memset(costs, 0, sizeof(costs));
    remaining = budget - total;
    result = -1;
    for (i = 0; i < cols; i++) {
        size_t bytes;

        if (widths[i] >= preferred_mins[i]) continue;
        limits[i] = widths[i] + remaining;
        if (limits[i] > preferred_mins[i]) limits[i] = preferred_mins[i];
        if (limits[i] >= SIZE_MAX / sizeof(costs[i][0])) goto done;
        bytes = (limits[i] + 1) * sizeof(costs[i][0]);
        costs[i] = (uint64_t *)mdf_alloc(&impl->allocator, bytes);
        if (costs[i] == NULL) goto done;
        memset(costs[i], 0, bytes);
        if (table_column_split_costs(tf, renderer, i, costs[i], limits[i]) != 0) goto done;
    }
    while (remaining > 0) {
        idx = cols;
        best_reduction = 0;
        best_current_cost = 0;
        for (i = 0; i < cols; i++) {
            uint64_t current_cost;
            uint64_t reduction;

            if (widths[i] >= natural[i] || widths[i] >= preferred_mins[i]) {
                continue;
            }
            current_cost = costs[i][widths[i]];
            reduction = current_cost - costs[i][widths[i] + 1];
            if (reduction > 0 &&
                (idx == cols || reduction > best_reduction ||
                 (reduction == best_reduction && current_cost > best_current_cost))) {
                idx = i;
                best_reduction = reduction;
                best_current_cost = current_cost;
            }
        }
        if (idx == cols) {
            best_target = 0;
            for (i = 0; i < cols; i++) {
                if (widths[i] < natural[i] && natural[i] > best_target) {
                    idx = i;
                    best_target = natural[i];
                }
            }
        }
        if (idx == cols) {
            break;
        }
        widths[idx]++;
        remaining--;
    }
    result = 0;
done:
    for (i = 0; i < cols; i++) {
        if (costs[i] != NULL) {
            mdf_free_mem(&impl->allocator, costs[i], (limits[i] + 1) * sizeof(costs[i][0]));
        }
    }
    return result;
}

static int table_write_repeat(mdf_impl *impl, mdf_sink *sink, const char *s, size_t n)
{
    char buf[256];
    size_t slen;

    slen = strlen(s);
    if (slen == 0 || n == 0) {
        return 0;
    }
    while (n > 0) {
        size_t count;
        size_t i;
        size_t off;

        count = sizeof(buf) / slen;
        if (count > n) {
            count = n;
        }
        off = 0;
        for (i = 0; i < count; i++) {
            memcpy(buf + off, s, slen);
            off += slen;
        }
        if (mdf_emit_all(impl, sink, buf, off) != 0) {
            return -1;
        }
        n -= count;
    }
    return 0;
}

static int table_write_runes(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len)
{
    size_t i;

    i = 0;
    while (i < len) {
        size_t adv;
        unsigned long cp;

        adv = utf8_decode_codepoint(src + i, len - i, &cp);
        if (adv == 0) {
            adv = 1;
        }
        if (mdf_emit_all(impl, sink, src + i, adv) != 0) {
            return -1;
        }
        i += adv;
    }
    return 0;
}

typedef struct table_wire_chars {
    const char *top_left;
    const char *top_mid;
    const char *top_right;
    const char *mid_left;
    const char *mid_mid;
    const char *mid_right;
    const char *bottom_left;
    const char *bottom_mid;
    const char *bottom_right;
    const char *horizontal;
    const char *vertical;
} table_wire_chars;

static table_wire_chars table_wire_chars_for(mdf_table_wire_mode wire)
{
    table_wire_chars chars;

    if (wire == MDF_TABLE_WIRE_ASCII) {
        chars.top_left = "+";
        chars.top_mid = "+";
        chars.top_right = "+";
        chars.mid_left = "+";
        chars.mid_mid = "+";
        chars.mid_right = "+";
        chars.bottom_left = "+";
        chars.bottom_mid = "+";
        chars.bottom_right = "+";
        chars.horizontal = "-";
        chars.vertical = "|";
        return chars;
    }
    chars.top_left = "\342\224\214";
    chars.top_mid = "\342\224\254";
    chars.top_right = "\342\224\220";
    chars.mid_left = "\342\224\234";
    chars.mid_mid = "\342\224\274";
    chars.mid_right = "\342\224\244";
    chars.bottom_left = "\342\224\224";
    chars.bottom_mid = "\342\224\264";
    chars.bottom_right = "\342\224\230";
    chars.horizontal = "\342\224\200";
    chars.vertical = "\342\224\202";
    return chars;
}

typedef struct table_line_layout {
    size_t before_quotes;
    size_t after_quotes;
    int available;
} table_line_layout;

/* Keep the header's list ownership across resizes. Measure and print
 * the same optional padding, reserving a column after the markers. */
static table_line_layout table_plan_line(const mdf_impl *impl, const table_filter *tf)
{
    table_line_layout line;
    int room;

    line.before_quotes = tf->indent_prefix;
    line.after_quotes = tf->quote_content_indent;
    line.available = impl->opts.width;
    if (line.available <= 0) return line;
    room = line.available - impl->opts.margin_left - 2 * tf->quote_prefix - mdf_quote_gap_columns(impl);
    if (room < 1) room = 1;
    if (line.before_quotes >= (size_t)room) line.before_quotes = 0;
    room -= (int)line.before_quotes;
    if (line.after_quotes >= (size_t)room) line.after_quotes = 0;
    line.available = room - (int)line.after_quotes;
    return line;
}

static int table_render_prefix(mdf_impl *impl, mdf_sink *sink, const table_filter *tf)
{
    table_line_layout line;
    int depth;

    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (!tf->indent_prefix && !tf->quote_prefix) return 0;
    line = table_plan_line(impl, tf);
    if (table_write_repeat(impl, sink, " ", line.before_quotes) != 0) return -1;
    for (depth = 0; depth < tf->quote_prefix; depth++) {
        if (table_write_repeat(impl, sink, " ", mdf_quote_gap(impl, depth)) != 0) return -1;
        if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, mdf_theme_quote(impl)) != 0) return -1;
        if (mdf_emit_cstr(impl, sink, ">") != 0) return -1;
        if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
    }
    return table_write_repeat(impl, sink, " ", line.after_quotes);
}

static int table_render_border(mdf_impl *impl, mdf_sink *sink, const table_filter *tf, int kind)
{
    size_t i;
    const char *left;
    const char *mid;
    const char *right;
    const char *horizontal;
    char *buf;
    size_t len;
    size_t cap;
    table_wire_chars chars;

    if (impl->opts.table_wire_mode == MDF_TABLE_WIRE_SPACE) {
        return 0;
    }
    chars = table_wire_chars_for(impl->opts.table_wire_mode);
    left = kind == 0 ? chars.top_left : kind == 1 ? chars.mid_left : chars.bottom_left;
    mid = kind == 0 ? chars.top_mid : kind == 1 ? chars.mid_mid : chars.bottom_mid;
    right = kind == 0 ? chars.top_right : kind == 1 ? chars.mid_right : chars.bottom_right;
    horizontal = chars.horizontal;
    if (table_render_prefix(impl, sink, tf) != 0) return -1;
    if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, mdf_theme_table_wire(impl)) != 0) return -1;
    buf = NULL;
    len = 0;
    cap = 0;
    if (parser_buf_append(&impl->allocator, &buf, &len, &cap, left, strlen(left)) != 0) {
        mdf_free_mem(&impl->allocator, buf, cap);
        return -1;
    }
    for (i = 0; i < tf->cols; i++) {
        size_t j;
        const char *edge;

        edge = i + 1 == tf->cols ? right : mid;
        for (j = 0; j < tf->row_widths[i] + 2; j++) {
            if (parser_buf_append(&impl->allocator, &buf, &len, &cap, horizontal, strlen(horizontal)) != 0) {
                mdf_free_mem(&impl->allocator, buf, cap);
                return -1;
            }
        }
        if (parser_buf_append(&impl->allocator, &buf, &len, &cap, edge, strlen(edge)) != 0) {
            mdf_free_mem(&impl->allocator, buf, cap);
            return -1;
        }
    }
    if (mdf_emit_all(impl, sink, buf, len) != 0) {
        mdf_free_mem(&impl->allocator, buf, cap);
        return -1;
    }
    mdf_free_mem(&impl->allocator, buf, cap);
    if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
    if (mdf_emit_cstr(impl, sink, "\n") != 0) return -1;
    ansi_reset_line_output_state(impl);
    return 0;
}

static int table_style_switch(mdf_impl *impl, mdf_sink *sink, const char **current_style, size_t *current_len, const char *style, size_t style_len)
{
    const char *logical_style;
    size_t logical_style_len;
    size_t osc_prefix_len;
    size_t current_osc_len;

    if (*current_len == style_len &&
        ((*current_len == 0) || memcmp(*current_style, style, style_len) == 0)) {
        return 0;
    }
    logical_style = style;
    logical_style_len = style_len;
    if (!MDF_ANSI_STYLED(impl)) {
        style = "";
        style_len = 0;
        logical_style = "";
        logical_style_len = 0;
    }
    osc_prefix_len = table_osc_seq_len(style, style_len);
    current_osc_len = *current_len > 0 ? table_osc_seq_len(*current_style, *current_len) : 0;
    if (current_osc_len > 0) {
        if (mdf_emit_cstr(impl, sink, "\033]8;;\033\\") != 0) {
            return -1;
        }
    }
    if (*current_len > 0 && mdf_emit_cstr(impl, sink, "\033[0m") != 0) {
        return -1;
    }
    if (osc_prefix_len > 0) {
        if (mdf_emit_all(impl, sink, style, osc_prefix_len) != 0) {
            return -1;
        }
        style += osc_prefix_len;
        style_len -= osc_prefix_len;
    }
    if (style_len > 0 && mdf_emit_all(impl, sink, style, style_len) != 0) {
        return -1;
    }
    *current_style = logical_style;
    *current_len = logical_style_len;
    return 0;
}

static int table_piece_is_gray(const table_text_piece *piece)
{
    return piece != NULL &&
           piece->style_len == 5 &&
           memcmp(piece->style, "\033[90m", 5) == 0;
}

static int table_piece_is_code(const table_text_piece *piece)
{
    return piece != NULL &&
           piece->style_len == 5 &&
           memcmp(piece->style, "\033[35m", 5) == 0;
}

static int table_piece_uses_grouped_text_writes(const table_text_piece *piece)
{
    if (piece == NULL || piece->wrapped_split) {
        return 0;
    }
    if (table_piece_is_code(piece)) {
        return 1;
    }
    return table_piece_is_gray(piece) && !piece->wrapped_word;
}

static int table_piece_is_bracket_body(const table_text_line *line, size_t idx)
{
    const table_text_piece *piece;
    const table_text_piece *prev;
    const table_text_piece *next;

    if (line == NULL || idx >= line->piece_count || idx == 0 || idx + 1 >= line->piece_count) {
        return 0;
    }
    piece = &line->pieces[idx];
    prev = &line->pieces[idx - 1];
    next = &line->pieces[idx + 1];
    if (piece->space || piece->wrapped_split || piece->style_len != 0) {
        return 0;
    }
    if (prev->len != 1 || next->len != 1) {
        return 0;
    }
    return prev->text[0] == '[' && next->text[0] == ']';
}

static int table_piece_is_bracket_literal(const table_text_piece *piece)
{
    if (piece == NULL || piece->space || piece->wrapped_split || piece->style_len != 0 || piece->len < 3) {
        return 0;
    }
    return piece->text[0] == '[' && piece->text[piece->len - 1] == ']';
}

static int table_piece_has_style(const table_text_piece *piece, const char *style)
{
    size_t style_len;

    if (piece == NULL || style == NULL) {
        return 0;
    }
    style_len = strlen(style);
    return piece->style_len == style_len &&
           style_len > 0 &&
           memcmp(piece->style, style, style_len) == 0;
}

static int table_piece_is_link_fallback_delim(mdf_impl *impl, const table_rendered_cell *cell, size_t line_idx, size_t piece_idx)
{
    const table_text_line *line;
    const table_text_piece *piece;
    const char *url_style;
    size_t i;

    if (cell == NULL || line_idx >= cell->line_count) {
        return 0;
    }
    line = &cell->lines[line_idx];
    if (piece_idx >= line->piece_count) {
        return 0;
    }
    piece = &line->pieces[piece_idx];
    if (piece->space) {
        int prev_styled;

        prev_styled = 0;
        i = piece_idx;
        while (i > 0) {
            i--;
            if (line->pieces[i].space) {
                continue;
            }
            prev_styled = line->pieces[i].style_len > 0;
            break;
        }
        for (i = piece_idx + 1; i < line->piece_count; i++) {
            if (line->pieces[i].space) {
                continue;
            }
            if (prev_styled &&
                line->pieces[i].style_len == 0 &&
                line->pieces[i].len == 1 &&
                line->pieces[i].text[0] == '(') {
                return 1;
            }
            return table_piece_is_link_fallback_delim(impl, cell, line_idx, i);
        }
        return 0;
    }
    if (piece->space || piece->style_len != 0 || piece->len != 1 ||
        (piece->text[0] != '(' && piece->text[0] != ')')) {
        return 0;
    }
    url_style = mdf_theme_link_url(impl);
    if (piece->text[0] == '(') {
        for (i = piece_idx + 1; i < line->piece_count; i++) {
            if (line->pieces[i].space) {
                continue;
            }
            return table_piece_has_style(&line->pieces[i], url_style);
        }
        for (i = line_idx + 1; i < cell->line_count; i++) {
            size_t j;

            for (j = 0; j < cell->lines[i].piece_count; j++) {
                if (cell->lines[i].pieces[j].space) {
                    continue;
                }
                return table_piece_has_style(&cell->lines[i].pieces[j], url_style);
            }
        }
    } else {
        i = piece_idx;
        while (i > 0) {
            i--;
            if (line->pieces[i].space) {
                continue;
            }
            return table_piece_has_style(&line->pieces[i], url_style);
        }
        i = line_idx;
        while (i > 0) {
            size_t j;

            i--;
            j = cell->lines[i].piece_count;
            while (j > 0) {
                j--;
                if (cell->lines[i].pieces[j].space) {
                    continue;
                }
                return table_piece_has_style(&cell->lines[i].pieces[j], url_style);
            }
        }
    }
    return 0;
}

static int table_render_row_line(mdf_impl *impl, mdf_sink *sink, const table_filter *tf,
                                 table_rendered_cell *cells, int header, size_t line_idx)
{
    size_t i;
    size_t w;
    size_t pad;
    size_t left;
    size_t right;
    const char *current_style;
    size_t current_len;
    const char *wire_style;
    const char *header_style;
    const char *quote_text_style;
    size_t wire_style_len;
    size_t header_style_len;
    size_t quote_text_style_len;
    table_wire_chars chars;
    int space_wire;
    char combo_styles[2][128];
    int combo_style_idx;

    if (table_render_prefix(impl, sink, tf) != 0) return -1;
    wire_style = mdf_theme_table_wire(impl);
    header_style = mdf_theme_table_header(impl);
    quote_text_style = (MDF_ANSI_STYLED(impl) && tf->quote_prefix) ? mdf_theme_quote_text(impl) : "";
    wire_style_len = strlen(wire_style);
    header_style_len = strlen(header_style);
    quote_text_style_len = strlen(quote_text_style);
    chars = table_wire_chars_for(impl->opts.table_wire_mode);
    space_wire = impl->opts.table_wire_mode == MDF_TABLE_WIRE_SPACE;
    current_style = NULL;
    current_len = 0;
    combo_style_idx = 0;
    for (i = 0; i < tf->cols; i++) {
        table_text_line *line;
        size_t j;

        line = NULL;
        w = 0;
        if (line_idx < cells[i].line_count) {
            line = &cells[i].lines[line_idx];
            w = cells[i].lines[line_idx].width;
        }
        pad = tf->row_widths[i] > w ? tf->row_widths[i] - w : 0;
        left = 0;
        right = pad;
        if (tf->align[i] == 1) {
            left = pad;
            right = 0;
        } else if (tf->align[i] == 2) {
            left = pad / 2;
            right = pad - left;
        }
        if (space_wire) {
            if (i > 0) {
                if (table_style_switch(impl, sink, &current_style, &current_len, wire_style, wire_style_len) != 0) return -1;
                if (mdf_emit_cstr(impl, sink, "  ") != 0) return -1;
            }
        } else {
            if (table_style_switch(impl, sink, &current_style, &current_len, wire_style, wire_style_len) != 0) return -1;
            if (i == 0) {
                if (mdf_emit_cstr(impl, sink, chars.vertical) != 0) return -1;
                if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
            } else {
                if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
                if (mdf_emit_cstr(impl, sink, chars.vertical) != 0) return -1;
                if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
            }
        }
        if (header) {
            if (table_style_switch(impl, sink, &current_style, &current_len, header_style, header_style_len) != 0) return -1;
        } else if (!(line != NULL && left == 0 && line->piece_count > 0 &&
                     (table_piece_is_gray(&line->pieces[0]) ||
                      table_osc_seq_len(line->pieces[0].style, line->pieces[0].style_len) > 0))) {
            if (table_style_switch(impl, sink, &current_style, &current_len, "", 0) != 0) return -1;
        }
        if (table_write_repeat(impl, sink, " ", left) != 0) return -1;
        if (line != NULL) {
            for (j = 0; j < line->piece_count; j++) {
                const char *style;
                size_t style_len;

                style = line->pieces[j].style;
                style_len = line->pieces[j].style_len;
                if (!header && quote_text_style_len > 0 &&
                    table_piece_is_link_fallback_delim(impl, &cells[i], line_idx, j)) {
                    style = "";
                    style_len = 0;
                } else if (header && style_len > 0) {
                    if (header_style_len + style_len >= sizeof(combo_styles[0])) {
                        return -1;
                    }
                    combo_style_idx = 1 - combo_style_idx;
                    memcpy(combo_styles[combo_style_idx], header_style, header_style_len);
                    memcpy(combo_styles[combo_style_idx] + header_style_len, style, style_len);
                    style = combo_styles[combo_style_idx];
                    style_len += header_style_len;
                } else if (header && style_len == 0) {
                    style = header_style;
                    style_len = header_style_len;
                } else if (!header && style_len == 0 && quote_text_style_len > 0) {
                    style = quote_text_style;
                    style_len = quote_text_style_len;
                }
                if (table_style_switch(impl, sink, &current_style, &current_len, style, style_len) != 0) return -1;
                if (table_piece_uses_grouped_text_writes(&line->pieces[j]) ||
                    table_piece_is_bracket_body(line, j)) {
                    if (mdf_emit_all(impl, sink, line->pieces[j].text, line->pieces[j].len) != 0) return -1;
                } else if (table_piece_is_bracket_literal(&line->pieces[j])) {
                    if (mdf_emit_all(impl, sink, line->pieces[j].text, 1) != 0) return -1;
                    if (mdf_emit_all(impl, sink, line->pieces[j].text + 1, line->pieces[j].len - 2) != 0) return -1;
                    if (mdf_emit_all(impl, sink, line->pieces[j].text + line->pieces[j].len - 1, 1) != 0) return -1;
                } else {
                    if (table_write_runes(impl, sink, line->pieces[j].text, line->pieces[j].len) != 0) return -1;
                }
            }
        }
        if (right > 0) {
            if (header) {
                if (table_style_switch(impl, sink, &current_style, &current_len, header_style, header_style_len) != 0) return -1;
            } else {
                if (table_style_switch(impl, sink, &current_style, &current_len, "", 0) != 0) return -1;
            }
        }
        if (table_write_repeat(impl, sink, " ", right) != 0) return -1;
    }
    if (!space_wire) {
        if (table_style_switch(impl, sink, &current_style, &current_len, wire_style, wire_style_len) != 0) return -1;
        if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
        if (mdf_emit_cstr(impl, sink, chars.vertical) != 0) return -1;
    }
    if (current_len > 0 && MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
    if (mdf_emit_cstr(impl, sink, "\n") != 0) return -1;
    ansi_reset_line_output_state(impl);
    return 0;
}

static int table_render_row(mdf_renderer *renderer, mdf_sink *sink, const table_filter *tf,
                            const char *line, size_t len, int header, int clamp_tail)
{
    mdf_impl *impl;
    table_rendered_cell cells[TABLE_MAX_COLUMNS];
    size_t i;
    size_t height;

    impl = (mdf_impl *)renderer->impl;
    memset(cells, 0, sizeof(cells));

    height = 1;
    for (i = 0; i < tf->cols; i++) {
        if (table_render_cell_ansi(renderer, line, len, i, tf->row_widths[i], clamp_tail && i + 1 == tf->cols, &cells[i]) != 0) {
            size_t j;

            for (j = 0; j < i; j++) {
                table_rendered_cell_destroy(&impl->allocator, &cells[j]);
            }
            return -1;
        }
        if (cells[i].line_count > height) {
            height = cells[i].line_count;
        }
    }
    for (i = 0; i < height; i++) {
        if (table_render_row_line(impl, sink, tf, cells, header, i) != 0) {
            size_t j;

            for (j = 0; j < tf->cols; j++) {
                table_rendered_cell_destroy(&impl->allocator, &cells[j]);
            }
            return -1;
        }
    }
    for (i = 0; i < tf->cols; i++) {
        table_rendered_cell_destroy(&impl->allocator, &cells[i]);
    }
    return 0;
}

static mdf_status table_compute_ansi_widths(table_filter *tf, mdf_renderer *renderer, int streaming)
{
    mdf_impl *impl;
    size_t *widths;
    size_t natural[TABLE_MAX_COLUMNS];
    size_t preferred_mins[TABLE_MAX_COLUMNS];
    size_t break_mins[TABLE_MAX_COLUMNS];
    size_t i;
    size_t c;
    size_t w;
    int avail_width;

    impl = (mdf_impl *)renderer->impl;
    widths = tf->row_widths;
    memset(widths, 0, sizeof(tf->row_widths));
    memset(natural, 0, sizeof(natural));
    memset(preferred_mins, 0, sizeof(preferred_mins));
    memset(break_mins, 0, sizeof(break_mins));
    for (c = 0; c < tf->cols; c++) {
        size_t break_min;

        if (table_render_cell_metrics(renderer, tf->header, tf->header_len, c, &widths[c], &preferred_mins[c], &break_min) != 0) {
            return impl->word_error != MDF_OK ? impl->word_error : MDF_ERROR_NOMEM;
        }
        break_mins[c] = break_min;
        for (i = 0; i < tf->rows_len; i++) {
            size_t min_w;
            size_t row_break_min;

            if (table_render_cell_metrics(renderer, tf->rows[i].data, tf->rows[i].len, c, &w, &min_w, &row_break_min) != 0) {
                return impl->word_error != MDF_OK ? impl->word_error : MDF_ERROR_NOMEM;
            }
            if (w > widths[c]) {
                widths[c] = w;
            }
            if (min_w > preferred_mins[c]) {
                preferred_mins[c] = min_w;
            }
            if (row_break_min > break_mins[c]) {
                break_mins[c] = row_break_min;
            }
        }
        if (widths[c] == 0) {
            widths[c] = 1;
        }
        natural[c] = widths[c];
        if (preferred_mins[c] == 0) {
            preferred_mins[c] = 1;
        }
    }
    avail_width = table_plan_line(impl, tf).available;
    if (streaming) {
        size_t stride;

        stride = tf->row_natural_widths_cap;
        memcpy(tf->row_natural_widths, natural, tf->cols * sizeof(size_t));
        memcpy(tf->row_natural_widths + stride, preferred_mins, tf->cols * sizeof(size_t));
        memcpy(tf->row_natural_widths + 2 * stride, break_mins, tf->cols * sizeof(size_t));
        tf->row_available_width = avail_width;
    }
    table_fit_widths(widths, preferred_mins, tf->cols, avail_width, impl->opts.table_wire_mode);
    if (avail_width > 0 && table_total_width(widths, tf->cols, impl->opts.table_wire_mode) > (size_t)avail_width) {
        if (table_allocate_constrained_widths(tf, renderer, widths, natural, preferred_mins, break_mins, avail_width) != 0) {
            return impl->word_error != MDF_OK ? impl->word_error : MDF_ERROR_NOMEM;
        }
    }
    return MDF_OK;
}

static void table_finish_ansi_state(mdf_impl *impl)
{
    impl->quote_open = 0;
    impl->quote_wrap_active = ANSI_QUOTE_INACTIVE;
    impl->quote_prefix_indent = 0;
    ansi_reset_line_output_state(impl);
    mdf_word_clear(&impl->word);
    impl->pending_breaks = 1;
    impl->suppress_list_hardbreak_space = impl->ansi_quoted_list != 0;
}

static mdf_status table_render_ansi_row_open(table_filter *tf, mdf_renderer *renderer, mdf_sink *sink, int streaming)
{
    mdf_impl *impl;
    size_t *next_widths;
    size_t i;
    mdf_status st;

    impl = (mdf_impl *)renderer->impl;
    if (streaming && tf->row_natural_widths_cap < tf->cols) {
        next_widths = (size_t *)mdf_realloc_mem(tf->allocator, tf->row_natural_widths,
                                                3 * tf->row_natural_widths_cap * sizeof(tf->row_natural_widths[0]),
                                                3 * tf->cols * sizeof(tf->row_natural_widths[0]));
        if (next_widths == NULL) return MDF_ERROR_NOMEM;
        tf->row_natural_widths = next_widths;
        tf->row_natural_widths_cap = tf->cols;
    }
    st = table_compute_ansi_widths(tf, renderer, streaming);
    if (st != MDF_OK) return st;
    if (table_render_border(impl, sink, tf, 0) != 0) return MDF_ERROR_IO;
    if (tf->has_header) {
        if (table_render_row(renderer, sink, tf, tf->header, tf->header_len, 1, 0) != 0) return MDF_ERROR_IO;
        if (table_render_border(impl, sink, tf, 1) != 0) return MDF_ERROR_IO;
    }
    for (i = 0; i < tf->rows_len; i++) {
        if (table_render_row(renderer, sink, tf, tf->rows[i].data, tf->rows[i].len, 0, 0) != 0) return MDF_ERROR_IO;
    }
    table_filter_clear_rows(tf);
    table_filter_clear_header(tf);
    tf->row_streaming = 1;
    return MDF_OK;
}

static void table_reflow_ansi_row_geometry(table_filter *tf, mdf_renderer *renderer)
{
    mdf_impl *impl;
    int available_width;

    impl = (mdf_impl *)renderer->impl;
    available_width = table_plan_line(impl, tf).available;
    if (available_width == tf->row_available_width) {
        return;
    }
    memcpy(tf->row_widths, tf->row_natural_widths, tf->cols * sizeof(tf->row_widths[0]));
    /* Prefer whole words when they fit; discarded rows cannot be rescanned. */
    table_fit_widths(tf->row_widths,
                     tf->row_natural_widths + tf->row_natural_widths_cap,
                     tf->cols, available_width,
                     impl->opts.table_wire_mode);
    if (available_width > 0 &&
        table_total_width(tf->row_widths, tf->cols, impl->opts.table_wire_mode) >
            (size_t)available_width) {
        /* A tighter width requires splitting words, but never wide glyphs. */
        table_fit_widths(tf->row_widths,
                         tf->row_natural_widths + 2 * tf->row_natural_widths_cap,
                         tf->cols, available_width,
                         impl->opts.table_wire_mode);
    }
    tf->row_available_width = available_width;
}

static mdf_status table_render_ansi_row_continue(table_filter *tf, mdf_renderer *renderer, mdf_sink *sink, const char *row, size_t row_len)
{
    table_reflow_ansi_row_geometry(tf, renderer);
    if (table_render_row(renderer, sink, tf, row, row_len, 0, !tf->has_header && !tf->truncated_columns) != 0) {
        return MDF_ERROR_IO;
    }
    return MDF_OK;
}

static mdf_status table_render_ansi_row_finish(table_filter *tf, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_impl *impl;

    impl = (mdf_impl *)renderer->impl;
    if (tf->row_streaming) {
        table_reflow_ansi_row_geometry(tf, renderer);
    } else {
        mdf_status st;

        st = table_render_ansi_row_open(tf, renderer, sink, 0);
        if (st != MDF_OK) return st;
    }
    if (table_render_border(impl, sink, tf, 2) != 0) {
        return MDF_ERROR_IO;
    }
    table_finish_ansi_state(impl);
    return MDF_OK;
}

static int table_render_html_spaces(table_filter *tf, mdf_impl *impl, mdf_sink *sink, size_t count)
{
    html_buf_sink buf;
    mdf_sink buf_sink;
    size_t i;

    if (count == 0) {
        return 0;
    }
    memset(&buf, 0, sizeof(buf));
    buf.allocator = tf->allocator;
    buf_sink.userdata = &buf;
    buf_sink.write = html_buf_sink_write;
    if (mdf_write_cstr(&buf_sink, impl->opts.boring ? "<span style=\"color:rgb(0,0,0);\">" : "<span style=\"color:rgb(220,220,220);\">") != 0) {
        mdf_free_mem(tf->allocator, buf.buf, buf.cap);
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (mdf_write_cstr(&buf_sink, " ") != 0) {
            mdf_free_mem(tf->allocator, buf.buf, buf.cap);
            return -1;
        }
    }
    if (mdf_write_cstr(&buf_sink, "</span>") != 0 ||
        mdf_write_all(sink, buf.buf, buf.len) != 0) {
        mdf_free_mem(tf->allocator, buf.buf, buf.cap);
        return -1;
    }
    mdf_free_mem(tf->allocator, buf.buf, buf.cap);
    return 0;
}

static int table_render_html_prefix(table_filter *tf, mdf_impl *impl, mdf_sink *sink)
{
    int depth;

    if (tf->indent_prefix && table_render_html_spaces(tf, impl, sink, tf->indent_prefix) != 0) return -1;
    for (depth = 0; depth < tf->quote_prefix; depth++) {
        if (table_render_html_spaces(tf, impl, sink, mdf_quote_gap(impl, depth)) != 0) return -1;
        if (impl->opts.boring) {
            if (mdf_write_cstr(sink, "<span style=\"color:rgb(0,0,0);\">&gt;</span>") != 0) return -1;
            if (mdf_write_cstr(sink, "<span style=\"color:rgb(0,0,0);\"> </span>") != 0) return -1;
        } else {
            char rgb_buf[32];
            const char *quote_rgb;

            quote_rgb = html_theme_quote_rgb(impl, rgb_buf, sizeof(rgb_buf));
            if (mdf_write_cstr(sink, "<span style=\"color:rgb(") != 0 ||
                mdf_write_cstr(sink, quote_rgb) != 0 ||
                mdf_write_cstr(sink, ");\">&gt;</span>") != 0) return -1;
            if (mdf_write_cstr(sink, "<span style=\"color:rgb(220,220,220);\"> </span>") != 0) return -1;
        }
    }
    if (tf->quote_content_indent && table_render_html_spaces(tf, impl, sink, tf->quote_content_indent) != 0) return -1;
    if (mdf_write_cstr(sink, "</span>") != 0) return -1;
    return 0;
}

static const char *table_html_align_style(int align)
{
    if (align == 1) {
        return "text-align:right;";
    }
    if (align == 2) {
        return "text-align:center;";
    }
    return "text-align:left;";
}

static int table_html_write_grouped(mdf_allocator *allocator, mdf_sink *sink, const char *a, const char *b, const char *c, const char *d, const char *e)
{
    html_buf_sink buf;
    mdf_sink buf_sink;

    memset(&buf, 0, sizeof(buf));
    buf.allocator = allocator;
    buf_sink.userdata = &buf;
    buf_sink.write = html_buf_sink_write;
    if ((a != NULL && mdf_write_cstr(&buf_sink, a) != 0) ||
        (b != NULL && mdf_write_cstr(&buf_sink, b) != 0) ||
        (c != NULL && mdf_write_cstr(&buf_sink, c) != 0) ||
        (d != NULL && mdf_write_cstr(&buf_sink, d) != 0) ||
        (e != NULL && mdf_write_cstr(&buf_sink, e) != 0) ||
        mdf_write_all(sink, buf.buf, buf.len) != 0) {
        mdf_free_mem(allocator, buf.buf, buf.cap);
        return -1;
    }
    mdf_free_mem(allocator, buf.buf, buf.cap);
    return 0;
}

static int table_render_html_row(table_filter *tf, mdf_renderer *renderer, mdf_sink *sink, const char *line, size_t len, int header)
{
    mdf_impl *impl;
    size_t i;
    const char *tag;

    impl = (mdf_impl *)renderer->impl;
    tag = header ? "th" : "td";
    if (mdf_write_cstr(sink, "<tr>") != 0) return -1;
    for (i = 0; i < tf->cols; i++) {
        if (table_html_write_grouped(&impl->allocator,
                                     sink,
                                     "<",
                                     tag,
                                     " style=\"",
                                     table_html_align_style(tf->align[i]),
                                     "\">") != 0) return -1;
        if (table_render_cell_html(renderer,
                                   line,
                                   len,
                                   i,
                                   header,
                                   !tf->has_header &&
                                   !tf->truncated_columns &&
                                   (tf->row_streaming || impl->opts.table_buffer_mode == MDF_TABLE_BUFFER_ROW) &&
                                   i + 1 == tf->cols,
                                   tf->quote_prefix,
                                   sink) != 0) return -1;
        if (table_html_write_grouped(&impl->allocator, sink, "</", tag, ">", NULL, NULL) != 0) return -1;
    }
    if (mdf_write_cstr(sink, "</tr>") != 0) return -1;
    return 0;
}

static mdf_status table_finish_text(mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_impl *impl;
    html_bridge_sink bridge;
    mdf_sink bridge_sink;
    int save_width;
    int save_osc8;
    int save_boring;
    int failed;

    impl = (mdf_impl *)renderer->impl;
    if (impl->format == MDF_FORMAT_ANSI) {
        if (ansi_flush_pending_breaks(impl, sink) != 0 || ansi_flush_pending_space(impl, sink) != 0)
            return MDF_ERROR_IO;
        return MDF_OK;
    }
    if (html_start(renderer, sink) != 0) {
        return MDF_ERROR_IO;
    }
    bridge.renderer = renderer;
    bridge.sink = sink;
    bridge.boring = impl->opts.boring;
    bridge_sink.userdata = &bridge;
    bridge_sink.write = html_bridge_write;
    save_width = impl->opts.width;
    save_osc8 = impl->opts.osc8;
    save_boring = impl->opts.boring;
    impl->opts.width = 0;
    impl->opts.osc8 = 1;
    impl->opts.boring = 0;
    failed = ansi_flush_pending_breaks(impl, &bridge_sink);
    if (!failed && (impl->ansi_col > 0 || impl->ansi_pending_space || impl->word.len > 0))
        failed = ansi_write_newline(impl, &bridge_sink);
    impl->opts.width = save_width;
    impl->opts.osc8 = save_osc8;
    impl->opts.boring = save_boring;
    if (failed) return MDF_ERROR_IO;
    if (html_state_get(impl) == NULL) return MDF_ERROR_NOMEM;
    if (html_flush_pending_lines(renderer, sink, 0, '\0') != 0) {
        return MDF_ERROR_IO;
    }
    if (impl->html_footer_needs_newline) {
        if (mdf_write_cstr(sink, "\n") != 0) return MDF_ERROR_IO;
        impl->html_footer_needs_newline = 0;
    }
    return MDF_OK;
}

static mdf_status table_render_html_row_open(table_filter *tf, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_impl *impl;
    size_t i;

    impl = (mdf_impl *)renderer->impl;
    if (tf->quote_prefix || tf->indent_prefix > 0) {
        if (table_html_write_grouped(&impl->allocator,
                                     sink,
                                     "<div class=\"mdf-table-block\">",
                                     "<span class=\"mdf-prefix\">",
                                     NULL,
                                     NULL,
                                     NULL) != 0) return MDF_ERROR_IO;
        if (table_render_html_prefix(tf, impl, sink) != 0) return MDF_ERROR_IO;
    }
    if (impl->opts.table_wire_mode == MDF_TABLE_WIRE_SPACE) {
        if (table_html_write_grouped(&impl->allocator,
                                     sink,
                                     "<table class=\"mdf-table ",
                                     "mdf-table-space\">",
                                     NULL,
                                     NULL,
                                     NULL) != 0) return MDF_ERROR_IO;
    } else {
        if (table_html_write_grouped(&impl->allocator,
                                     sink,
                                     "<table class=\"mdf-table ",
                                     "mdf-table-bordered\">",
                                     NULL,
                                     NULL,
                                     NULL) != 0) return MDF_ERROR_IO;
    }
    if (tf->has_header) {
        if (mdf_write_cstr(sink, "<thead>") != 0) return MDF_ERROR_IO;
        if (table_render_html_row(tf, renderer, sink, tf->header, tf->header_len, 1) != 0) return MDF_ERROR_IO;
        if (mdf_write_cstr(sink, "</thead>") != 0) return MDF_ERROR_IO;
    }
    if (mdf_write_cstr(sink, "<tbody>") != 0) return MDF_ERROR_IO;
    for (i = 0; i < tf->rows_len; i++) {
        if (table_render_html_row(tf, renderer, sink, tf->rows[i].data, tf->rows[i].len, 0) != 0) return MDF_ERROR_IO;
    }
    table_filter_clear_rows(tf);
    table_filter_clear_header(tf);
    tf->row_streaming = 1;
    return MDF_OK;
}

static mdf_status table_render_html_row_finish(table_filter *tf, mdf_renderer *renderer, mdf_sink *sink, int followed_by_content)
{
    mdf_impl *impl;

    impl = (mdf_impl *)renderer->impl;
    if (mdf_write_cstr(sink, "</tbody>") != 0) return MDF_ERROR_IO;
    if (tf->quote_prefix || tf->indent_prefix > 0) {
        if (mdf_write_cstr(sink, "</table>\n") != 0) return MDF_ERROR_IO;
        if (mdf_write_cstr(sink, "</div>") != 0) return MDF_ERROR_IO;
        if (!followed_by_content && mdf_write_cstr(sink, "\n") != 0) return MDF_ERROR_IO;
    } else {
        if (mdf_write_cstr(sink, "</table>\n") != 0) return MDF_ERROR_IO;
        impl->html_footer_needs_newline = followed_by_content ? 0 : 1;
    }
    impl->quote_open = 0;
    impl->quote_wrap_active = ANSI_QUOTE_INACTIVE;
    impl->quote_prefix_indent = 0;
    ansi_reset_line_output_state(impl);
    mdf_word_clear(&impl->word);
    impl->pending_breaks = 0;
    return MDF_OK;
}

static mdf_status table_filter_replay_line(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, const char *line, size_t len, int newline)
{
    mdf_status st;
    char nl;

    if (len > 0) {
        st = feed_parse_bytes(ps, impl, renderer, sink, line, len);
        if (st != MDF_OK) return st;
    }
    if (newline) {
        nl = '\n';
        st = feed_parse_bytes(ps, impl, renderer, sink, &nl, 1);
        if (st != MDF_OK) return st;
    }
    return MDF_OK;
}

/* An inner block keeps the owning item's numbering and hanging indent
 * together. Ending the item here would also reset the next paragraph. */
static void enter_list_block(mdf_parser_impl *impl, mdf_renderer *renderer, const mdf_list_level *list)
{
    if (mdf_renderer_is_builtin(renderer)) {
        mdf_impl *render;

        render = (mdf_impl *)renderer->impl;
        render->in_paragraph = 0;
        /* A blank quote line closes the item before its block resumes.
         * Count that separator just like a blank inside an open list. */
        if (impl->list_boundary == LIST_CLOSED && list->quote_depth && impl->prev_quote_depth == list->quote_depth)
            render->list_blank_covered = 1;
        render->list_item_open = 1;
        render->ansi_wrap_indent = list->padding;
        render->wrap_list_depth = list->quote_depth;
    }
    impl->list_stack_len = (size_t)(list - impl->list_stack);
    if (impl->list_boundary != LIST_HARD_BREAK) impl->list_boundary = LIST_BLOCK_BREAK;
}

static mdf_status finish_block_paragraph(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    if (!ps->pending_soft_space && !impl->prev_quote_line_text) return MDF_OK;
    impl->prev_quote_line_text = 0;
    ps->pending_soft_space = 0;
    return render_emit(renderer, sink, MDF_TOKEN_PARAGRAPH_END, NULL, 0, 0);
}

/* Reserve each marker, its separator and a content column before
 * spending any width on an optional list indent. */
static size_t fitting_padding(mdf_renderer *renderer, int depth, size_t indent)
{
    mdf_impl *render;

    if (!indent || !mdf_renderer_is_builtin(renderer)) return indent;
    render = (mdf_impl *)renderer->impl;
    if (render->format == MDF_FORMAT_ANSI && render->opts.width > 0 &&
        (size_t)depth * 2 + indent + render->opts.margin_left >= (size_t)render->opts.width)
        return 0;
    return indent;
}

/* Only the innermost list at each depth contributes a hanging indent.
 * Both the opening line and repeated code prefixes use that same stack. */
static size_t set_quote_gaps(mdf_parser_impl *impl, mdf_renderer *renderer, int depth)
{
    size_t i;
    size_t total;
    mdf_impl *render;

    render = mdf_renderer_is_builtin(renderer) ? (mdf_impl *)renderer->impl : NULL;
    if (render) render->quote_gaps = 0;
    total = 0;
    for (i = 1; i <= impl->list_stack_len; i++) {
        const mdf_list_level *level;

        level = &impl->list_stack[i];
        if (level->quote_depth >= depth) break;
        if (level->quote_depth && (i == impl->list_stack_len || level->quote_depth != level[1].quote_depth)) {
            if (render) {
                render->quote_gap_depth[render->quote_gaps] = level->quote_depth;
                render->quote_gap_width[render->quote_gaps++] = level->padding;
            }
            total += level->padding;
        }
    }
    if (!render) return total;
    render->quote_gap_cols = (int)total;
    render->quote_gap_min_width = total ? 2 * depth + (int)total + list_container(impl, 0, SIZE_MAX)->padding + 1 : 0;
    return mdf_quote_gap_columns(render);
}

/* The second matching row confirms a block, independently of when
 * table layout will be ready. End the text once, retaining its owner. */
static mdf_status table_filter_begin(table_filter *tf, parse_state *ps, mdf_parser_impl *impl,
                                     mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_status st;
    int blank;

    blank = impl->list_boundary == LIST_BLANK_PENDING;
    st = flush_pending_list_item_end(impl, renderer, sink);
    if (st != MDF_OK) return st;
    if (blank) {
        st = render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0);
        if (st != MDF_OK) return st;
    }
    if (impl->pending_quote_blank_depth > 0) {
        st = flush_pending_quote_blank(ps, impl, renderer, sink, tf->quote_prefix);
        if (st != MDF_OK) return st;
    }
    st = finish_block_paragraph(ps, impl, renderer, sink);
    if (st != MDF_OK) return st;
    /* A confirmed table ends any lazy paragraph continuation, even
     * when its own header has no quote markers. */
    impl->prev_quote_depth = 0;
    if (tf->list_depth) enter_list_block(impl, renderer, impl->list_stack + tf->list_depth);
    else impl->list_stack_len = ps->quote_parent;
    st = table_finish_text(renderer, sink);
    if (st == MDF_OK) set_quote_gaps(impl, renderer, tf->quote_prefix);
    return st;
}

static mdf_status table_filter_start_rows(table_filter *tf, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_impl *impl;

    impl = (mdf_impl *)renderer->impl;
    if (impl->format == MDF_FORMAT_ANSI) {
        return table_render_ansi_row_open(tf, renderer, sink, 1);
    }
    return table_render_html_row_open(tf, renderer, sink);
}

static mdf_status table_filter_render(table_filter *tf, mdf_renderer *renderer, mdf_sink *sink, int followed_by_content)
{
    mdf_impl *impl;
    mdf_status st;

    impl = (mdf_impl *)renderer->impl;
    if (impl->format == MDF_FORMAT_ANSI) {
        st = table_render_ansi_row_finish(tf, renderer, sink);
        if (st == MDF_OK && followed_by_content) {
            impl->pending_breaks = 0;
        }
        return st;
    }
    if (impl->format == MDF_FORMAT_HTML) {
        if (!tf->row_streaming) {
            st = table_render_html_row_open(tf, renderer, sink);
            if (st != MDF_OK) return st;
        }
        return table_render_html_row_finish(tf, renderer, sink, followed_by_content);
    }
    return MDF_ERROR_PARSE;
}

static void table_filter_reset_candidate(table_filter *tf)
{
    table_filter_clear_header(tf);
    table_filter_clear_rows(tf);
    tf->cols = 0;
    tf->truncated_columns = 0;
    tf->indent_prefix = 0;
    tf->quote_content_indent = 0;
    tf->quote_prefix = 0;
    tf->has_header = 0;
    tf->row_streaming = 0;
    memset(tf->row_widths, 0, sizeof(tf->row_widths));
    tf->state = 0;
}

/* Use the same tab stops to recognize both delimiters and to strip
 * structural indentation. Return the number of source bytes consumed. */
static size_t mdf_indent_bytes(const char *s, size_t len, size_t limit, size_t *cols)
{
    size_t i;
    size_t width;

    width = 0;
    for (i = 0; i < len && width < limit; i++) {
        if (s[i] == ' ') width++;
        else if (s[i] == '\t') width += 4 - width % 4;
        else break;
    }
    if (cols) *cols = width;
    return i;
}

/* Opening and closing ticks allow at most three extra spaces.
 * A list continuation contributes its indent at just one quote depth. */
static int mdf_fence_indent_allowed(size_t spaces, size_t list_indent)
{
    return spaces < 4 || (spaces >= list_indent && spaces - list_indent < 4);
}

static int fence_content_start(mdf_parser_impl *impl, parse_state *ps, size_t *out_start)
{
    size_t i;
    size_t spaces;

    i = mdf_indent_bytes(ps->prefix, ps->prefix_len, SIZE_MAX, &spaces);
    if (spaces >= 4) {
        size_t indent;

        indent = list_container(impl, ps->fence_quotes, SIZE_MAX)->content;
        if (spaces < indent && i == ps->prefix_len) return 0;
        if (!mdf_fence_indent_allowed(spaces, indent)) return -1;
    }
    if (i == ps->prefix_len) return 0;
    /* Code and chart fences consume the same markers, one at a time.
     * Beyond the opening depth, a greater-than sign belongs to data. */
    if (ps->fence_quotes < impl->fence_quote_depth) return ps->prefix[i] == '>' ? 0 : -1;
    *out_start = i;
    return 1;
}

static mdf_status fence_tail_error(mdf_parser_impl *impl)
{
    close_fence_tail(impl);
    strcpy(impl->error, "unable to store or replay closing fence padding");
    return MDF_ERROR_IO;
}

static mdf_status retain_fence_byte(parse_state *ps, mdf_parser_impl *impl, char c)
{
    if (ps->prefix_len < sizeof(ps->prefix)) {
        ps->prefix[ps->prefix_len++] = c;
        return MDF_OK;
    }
    /* Only backticks, spaces and tabs reach this probe. Each stored byte
     * holds a two-bit symbol and a six-bit run length minus one. The final
     * run stays in the counter until a different byte requires replay. */
    if (ps->fence_tail_len > 0 && c != ps->fence_tail_byte) {
        int symbol;
        size_t count;

        symbol = ps->fence_tail_byte == ' ' ? 0 : ps->fence_tail_byte == '\t' ? 1 : 2;
        if (impl->fence_tail == NULL) impl->fence_tail = tmpfile();
        if (impl->fence_tail == NULL) return fence_tail_error(impl);
        while (ps->fence_tail_len > 0) {
            if (ps->fence_tail_records >= MDF_MAX_RETAINED_CONSTRUCT_BYTES) {
                close_fence_tail(impl);
                strcpy(impl->error, "closing fence padding exceeds the 65536-byte retention limit");
                return MDF_ERROR_PARSE;
            }
            count = ps->fence_tail_len > 64 ? 64 : ps->fence_tail_len;
            if (fputc((symbol << 6) | (int)(count - 1), impl->fence_tail) == EOF) {
                return fence_tail_error(impl);
            }
            ps->fence_tail_records++;
            ps->fence_tail_len -= count;
        }
    }
    ps->fence_tail_byte = c;
    ps->fence_tail_len++;
    return MDF_OK;
}

static mdf_status emit_fence_text(mdf_parser_impl *impl, mdf_renderer *renderer,
                                  mdf_sink *sink, const char *text, size_t len)
{
    if (impl->in_chart_block) {
        return fence_append(impl, text, len) == 0 ? MDF_OK : MDF_ERROR_NOMEM;
    }
    return render_emit(renderer, sink, MDF_TOKEN_CODE_TEXT, text, len, 0);
}

static mdf_status emit_fence_run(mdf_parser_impl *impl, mdf_renderer *renderer,
                                 mdf_sink *sink, int byte, size_t len)
{
    char chunk[256];
    size_t count;
    mdf_status st;

    memset(chunk, byte, sizeof(chunk));
    while (len > 0) {
        count = len < sizeof(chunk) ? len : sizeof(chunk);
        st = emit_fence_text(impl, renderer, sink, chunk, count);
        if (st != MDF_OK) return st;
        len -= count;
    }
    return MDF_OK;
}

static mdf_status replay_fence_tail(parse_state *ps, mdf_parser_impl *impl,
                                    mdf_renderer *renderer, mdf_sink *sink)
{
    static const char padding[] = " \t";
    int record;
    mdf_status st;

    if (impl->fence_tail != NULL) {
        if (fseek(impl->fence_tail, 0, SEEK_SET) != 0) return fence_tail_error(impl);
        while ((record = fgetc(impl->fence_tail)) != EOF) {
            if ((record >> 6) >= 3) return fence_tail_error(impl);
            st = emit_fence_run(impl, renderer, sink, (record >> 6) == 2 ? impl->fence_marker : padding[record >> 6],
                                (record & 63) + 1);
            if (st != MDF_OK) return st;
        }
        if (ferror(impl->fence_tail)) return fence_tail_error(impl);
    }
    return emit_fence_run(impl, renderer, sink, ps->fence_tail_byte, ps->fence_tail_len);
}

/* Inner code indentation competes with the entire quote prefix,
 * including padding contributed by lists outside this code block. */
static size_t code_list_padding(mdf_parser_impl *impl, mdf_renderer *renderer,
                                int depth, size_t indent)
{
    size_t outer;

    if (!depth || !indent || !mdf_renderer_is_builtin(renderer)) return fitting_padding(renderer, depth, indent);
    outer = list_container(impl, 0, SIZE_MAX)->padding + mdf_quote_gap_columns((mdf_impl *)renderer->impl);
    return fitting_padding(renderer, depth, outer + indent) ? indent : 0;
}

/* Strip source columns only after the owner is known. A tab crossing
 * that boundary leaves spaces. Tabs in the payload stay literal. */
static mdf_status emit_code_prefix(const parse_state *ps, mdf_parser_impl *impl,
                                   mdf_renderer *renderer, mdf_sink *sink, size_t indent)
{
    size_t start;
    size_t columns;
    mdf_status st;

    if (impl->in_chart_block) {
        start = table_trim_left(ps->prefix, 0, ps->prefix_len);
    } else {
        start = mdf_indent_bytes(ps->prefix, ps->prefix_len, indent, &columns);
        if (columns > indent) {
            st = emit_fence_run(impl, renderer, sink, ' ', columns - indent);
            if (st != MDF_OK) return st;
        }
    }
    return start < ps->prefix_len ? emit_fence_text(impl, renderer, sink, ps->prefix + start,
                                                   ps->prefix_len - start) : MDF_OK;
}

static mdf_status emit_fenced_line_prefix(parse_state *ps, mdf_parser_impl *impl,
                                        mdf_renderer *renderer, mdf_sink *sink)
{
    size_t padding;
    mdf_status st;
    const mdf_list_level *list;

    list = current_list(impl);
    ps->mode = impl->in_chart_block ? 8 : 3;
    /* The structural markers are counted separately from literal code.
     * Only a rejected closing fence needs them rendered. */
    if (impl->in_code_block && ps->fence_quotes) {
        mdf_impl *render;
        int marker;
        int n;

        padding = set_quote_gaps(impl, renderer, ps->fence_quotes);
        render = mdf_renderer_is_builtin(renderer) ? (mdf_impl *)renderer->impl : NULL;
        /* A fence on the marker line shares that marker's quote and
         * indentation. Later lines need their own structural prefix. */
        marker = render && (render->pending_list_marker || render->ansi_quoted_list == ANSI_QUOTED_MARKER);
        if (marker) render->pre_code_quote_emitted = 1;
        if (render && !render->pre_code_quote_emitted && render->in_pre)
            render->pre_code_quote_remaining = (size_t)ps->fence_quotes * 2 + padding;
        for (n = 0; n < ps->fence_quotes && !(render && render->pre_code_quote_emitted); n++) {
            if (padding && n) {
                st = emit_fence_run(impl, renderer, sink, ' ', list_container(impl, n, SIZE_MAX)->padding);
                if (st != MDF_OK) return st;
            }
            st = emit_fence_text(impl, renderer, sink, "> ", 2);
            if (st != MDF_OK) return st;
        }
        /* The opener owns the padding even on a line with no source indent. */
        if (!marker && list->quote_depth == ps->fence_quotes && ps->prefix_len && list->padding) {
            padding = code_list_padding(impl, renderer, ps->fence_quotes, list->padding);
            st = emit_fence_run(impl, renderer, sink, ' ', padding);
            if (st != MDF_OK) return st;
        }
    }
    st = emit_code_prefix(ps, impl, renderer, sink, ps->fence_quotes == list->quote_depth ? list->content : 0);
    if (st == MDF_OK && ps->fence_tail_len > 0) {
        st = replay_fence_tail(ps, impl, renderer, sink);
    }
    close_fence_tail(impl);
    if (st != MDF_OK) return st;
    ps->decided = 1;
    ps->prefix_len = 0;
    ps->fence_tail_len = 0;
    ps->fence_close_ticks = 0;
    return MDF_OK;
}

static int fence_prefix(const char *text, size_t len, int deck)
{
    const char *marker;

    if (!len) return 0;
    marker = deck && *text == '~' ? "~~~" : "```";
    if (memcmp(text, marker, len < 3 ? len : 3)) return 0;
    return len < 3 ? -1 : 1;
}

static int list_marker_prefix(const char *s, size_t len, size_t i);
static int list_task_prefix(const char *s, size_t len);

static size_t list_fence_body_start(const char *text, size_t len, size_t i)
{
    size_t padding;

    padding = 0;
    while (i < len && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r')) {
        /* At the padding limit the inline parser commits the prefix. */
        if (text[i++] != '\r' && ++padding == LIST_PREFIX_PADDING_LIMIT) return len;
    }
    return i;
}

static int table_line_opens_fence(const char *text, size_t len, int deck)
{
    size_t i;
    int marker;

    if (!len || *text == '|') return 0;
    marker = list_marker_prefix(text, len, 0);
    i = 0;
    if (marker > 0) {
        i = list_fence_body_start(text, len, (size_t)marker + 1);
        if (marker == 1 && len - i >= 4 && list_task_prefix(text + i, len - i))
            i = list_fence_body_start(text, len, i + 4);
    }
    if (fence_prefix(text + i, len - i, deck) != 1) return 0;
    if (text[i] == '~') return 1;
    /* A backtick after the opening run can make this an inline code cell. */
    i += 3;
    while (i < len && (text[i] == '`' || text[i] == '\r')) i++;
    return memchr(text + i, '`', len - i) == NULL;
}

static int table_prefix_is_indented(const table_prefix *prefix, const mdf_list_level *list)
{
    return prefix->columns >= 4u + (list->quote_depth == prefix->depth ? list->content : 0u);
}

/* Scan all quote depths with the same indentation rules. An extra
 * quote can also be the start of a first-cell operator (>> 2 | right).
 * Save the first extra marker so the row can include it as data. */
static int table_scan_prefix(table_filter *tf, mdf_parser_impl *impl, char ch)
{
    table_prefix *p;
    const mdf_list_level *lists;
    const mdf_list_level *list;

    p = &tf->prefix;
    if (!tf->line_len) memset(p, 0, sizeof(*p));
    advance_prefix(&p->cursor, ch);
    lists = impl->list_stack;
    while (p->level < impl->list_stack_len && lists[p->level + 1].quote_depth == p->depth &&
           p->columns >= lists[p->level + 1].content) p->level++;
    list = lists + p->level;
    if (!p->depth) p->indent = list->padding;
    if (tf->state && p->depth > tf->quote_prefix && ch != '>' && ch != ' ' && ch != '\t' && ch != '|') {
        /* The extra quote can still own a fenced block. Keep its content
         * offset while checking whether the full line is a table row. */
        if (!table_prefix_is_indented(p, list)) p->block_start = p->start;
        p->depth = tf->quote_prefix;
        p->start = p->cell_start;
        return 1;
    }
    if (table_prefix_is_indented(p, list)) {
        /* Past the table's quote prefix, a padded operator may precede
         * a separator. Record the pipe even after skipping the padding. */
        if (tf->state && p->depth > tf->quote_prefix) {
            if (ch != '|') return 0;
            if (tf->cols < 2) return -1;
            p->start = tf->line_len;
            return 1;
        }
        if (ch != ' ' && ch != '\t' && ch != '\r') return -1;
    }
    if (ch == '>' && p->start == tf->line_len) return 0;
    if (p->start < tf->line_len) {
        /* An existing owner accepts >cell as well as > cell. Only
         * additional markers compete with first-cell operators. */
        if (p->depth >= tf->quote_prefix && ch != '>' && ch != ' ' && ch != '\t' && ch != '|') return 1;
        if (p->depth == tf->quote_prefix) p->cell_start = p->start;
        p->depth++;
        p->start = tf->line_len;
        p->columns = p->cursor.extra;
        if (ch == '>') return 0;
    } else if (ch == ' ') p->columns++;
    else if (ch == '\t') p->columns += 4 - p->columns % 4;
    if (ch != ' ' && ch != '\t' && ch != '\r') return 1;
    p->start++;
    /* A comparison operand can follow arbitrary spacing. Check code
     * indentation only if the next byte actually selects a container. */
    if (tf->state && p->depth > tf->quote_prefix) return 0;
    return p->columns >= 4u + list_container(impl, p->depth, SIZE_MAX)->content ? -1 : 0;
}

static void table_header_prefix(table_filter *tf, const mdf_parser_impl *impl)
{
    const table_prefix *p;
    const mdf_list_level *list;

    p = &tf->prefix;
    list = impl->list_stack + p->level;
    tf->header_start = p->start;
    tf->list_depth = p->level;
    tf->indent_prefix = p->indent;
    tf->quote_prefix = p->depth;
    /* Source columns select the owner. Its rendered number may be wider. */
    tf->quote_content_indent = 0;
    if (p->depth) tf->quote_content_indent = list->quote_depth == p->depth ? list->padding : p->columns;
    tf->state = 1;
}

/* Only the completed candidate belongs to the old container. Leave
 * the current line available to the ordinary block prefix decision. */
static mdf_status table_filter_end(table_filter *tf, parse_state *ps, mdf_parser_impl *impl,
                                   mdf_renderer *renderer, mdf_sink *sink, int followed_by_content)
{
    mdf_status st;

    if (tf->state == 2)
        st = table_filter_replay_line(ps, impl, renderer, sink, tf->header, tf->header_len, 1);
    else
        st = table_filter_render(tf, renderer, sink, followed_by_content);
    table_filter_reset_candidate(tf);
    return st;
}

static mdf_status table_filter_complete_line(table_filter *tf, parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, int newline)
{
    mdf_status st;
    mdf_impl *render_impl;
    size_t cols;
    size_t start;
    size_t block_start;
    const char *content;
    size_t content_len;
    int deeper;
    int indented;

    render_impl = (mdf_impl *)renderer->impl;
    start = tf->line_len ? tf->prefix.start : 0;
    /* In a multi-column table, >| can separate an operator from its
     * definition or start a quoted table. Prefer the current owner
     * when the row, including the operator, matches its column count. */
    deeper = tf->prefix.depth > tf->quote_prefix && start < tf->line_len && tf->line[start] == '|';
    indented = deeper && table_prefix_is_indented(&tf->prefix, impl->list_stack + tf->prefix.level);
    content = start ? tf->line + start : tf->line;
    content_len = tf->line_len - start;
    block_start = tf->prefix.block_start ? tf->prefix.block_start : start;
    cols = tf->line_len > block_start &&
           table_line_opens_fence(tf->line + block_start, tf->line_len - block_start, impl->deck_slide) ? 0 :
           table_count_cells(content, content_len);
    if (deeper && cols && cols + 1 == tf->cols) {
        content = tf->line + tf->prefix.cell_start;
        content_len = tf->line_len - tf->prefix.cell_start;
        cols++;
        deeper = 0;
    }
    if (tf->state != 1 && (deeper || !cols || (tf->state == 2 && cols != tf->cols))) {
        int blank;

        blank = tf->state == 3 && !tf->line_len;
        st = table_filter_end(tf, ps, impl, renderer, sink, !blank);
        if (st != MDF_OK) return st;
        if (blank) {
            trim_quote_lists(impl, 0);
            return MDF_OK;
        }
        if (newline && cols && *content == '|' && !indented) table_header_prefix(tf, impl);
    }
    if (!cols || !tf->state) {
        st = table_filter_replay_line(ps, impl, renderer, sink, tf->line, tf->line_len, newline);
        table_filter_reset_line(tf);
        tf->state = 0;
        tf->line_start = 1;
        return st;
    }
    if (tf->state == 1) {
        tf->cols = cols;
        /* Move the already charged line intact. Until the second row
         * confirms a table, its quote and indentation are still text. */
        tf->header = tf->line;
        tf->header_len = tf->line_len;
        tf->header_cap = tf->line_cap;
        tf->line = NULL;
        tf->line_len = tf->line_cap = 0;
        tf->state = 2;
        return MDF_OK;
    }
    if (tf->state == 2) {
        st = table_filter_begin(tf, ps, impl, renderer, sink);
        if (st != MDF_OK) return st;
        if (tf->header_start) {
            start = tf->header_start;
            tf->header_len -= start;
            tf->retained_bytes -= start;
            memmove(tf->header, tf->header + start, tf->header_len + 1);
        }
        tf->state = 3;
        tf->has_header = table_parse_delimiter(tf, content, content_len, cols);
        if (tf->has_header) {
            table_filter_reset_line(tf);
            return MDF_OK;
        }
        tf->cols = cols > TABLE_MAX_COLUMNS ? TABLE_MAX_COLUMNS : cols;
        tf->truncated_columns = cols > TABLE_MAX_COLUMNS;
        memset(tf->align, 0, tf->cols * sizeof(tf->align[0]));
        if (table_filter_add_row(tf, tf->header, tf->header_len, &tf->header_len) != 0) return MDF_ERROR_NOMEM;
        table_filter_clear_header(tf);
    } else if (!tf->has_header && !tf->row_streaming) {
        if (cols > TABLE_MAX_COLUMNS) {
            cols = TABLE_MAX_COLUMNS;
            tf->truncated_columns = 1;
        }
        if (cols > tf->cols) {
            memset(tf->align + tf->cols, 0, (cols - tf->cols) * sizeof(tf->align[0]));
            tf->cols = cols;
        }
    }
    if (tf->row_streaming) {
        if (render_impl->format == MDF_FORMAT_ANSI) {
            st = table_render_ansi_row_continue(tf, renderer, sink, content, content_len);
            if (st != MDF_OK) return st;
        } else if (table_render_html_row(tf, renderer, sink, content, content_len, 0) != 0) {
            return MDF_ERROR_IO;
        }
    } else {
        if (table_filter_add_row(tf, content, content_len, &tf->line_len) != 0) return MDF_ERROR_NOMEM;
        /* The first body row or headerless pair fixes the earliest
         * layout. A full table also commits on the LF that fills it. */
        if (render_impl->opts.table_buffer_mode == MDF_TABLE_BUFFER_ROW ||
            tf->rows_len == TABLE_MAX_RETAINED_ROWS ||
            tf->retained_bytes == MDF_MAX_RETAINED_CONSTRUCT_BYTES) {
            st = table_filter_start_rows(tf, renderer, sink);
            if (st != MDF_OK) return st;
        }
    }
    table_filter_reset_line(tf);
    return MDF_OK;
}

static mdf_status table_filter_feed(table_filter *tf, parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, const char *buf, size_t n)
{
    size_t i;
    size_t batch;
    char ch;
    mdf_status st;

    batch = 0;
    if (n > 1 && mdf_renderer_is_builtin(renderer)) {
        const mdf_impl *render;

        render = (const mdf_impl *)renderer->impl;
        if (render->format == MDF_FORMAT_ANSI) batch = n;
        else if (!render->disable_word_spooling) {
            /* HTML flushes plain text after each token. Keep a batch in
             * memory and within one emission. In truncation mode retain
             * the original token boundaries regardless of feed size. */
            batch = render->word_memory_limit;
            if (batch > render->emit_cap) batch = render->emit_cap;
            /* Caller-supplied storage may exceed the per-write limit. */
            if (batch > render->emit_max_cap) batch = render->emit_max_cap;
        }
    }
    for (i = 0; i < n; i++) {
        int prefix;

        ch = buf[i];
        prefix = 1;
        if (tf->line_start && ch != '\n' && !impl->in_code_block && !impl->in_chart_block) {
            prefix = table_scan_prefix(tf, impl, ch);
            /* The first explicit quote separator settles the previous
             * blank even if a leading pipe could still start a table. */
            if (impl->pending_quote_blank_depth && !tf->state && !prefix && tf->prefix.depth == 1 &&
                (ch == ' ' || ch == '\t')) {
                st = flush_pending_quote_blank(ps, impl, renderer, sink, 1);
                if (st != MDF_OK) return st;
            }
            if (tf->state && prefix && (prefix < 0 || tf->prefix.level != tf->list_depth ||
                                        tf->prefix.depth < tf->quote_prefix ||
                                        (tf->prefix.depth > tf->quote_prefix && (ch != '|' || tf->cols == 1)))) {
                st = table_filter_end(tf, ps, impl, renderer, sink, 1);
                if (st != MDF_OK) return st;
            }
            tf->line_start = !prefix;
            if (!tf->state && prefix > 0 && ch == '|') table_header_prefix(tf, impl);
        }
        if (tf->state && ch == '\n') {
            st = table_filter_complete_line(tf, ps, impl, renderer, sink, 1);
            if (st != MDF_OK) return st;
            tf->line_start = 1;
            continue;
        }
        if (tf->state || !prefix) {
            /* Only completed rows can be released to make room for the
             * next input byte. The current line is still undecided. */
            if (tf->state == 3 && !tf->row_streaming && tf->retained_bytes == MDF_MAX_RETAINED_CONSTRUCT_BYTES) {
                st = table_filter_start_rows(tf, renderer, sink);
                if (st != MDF_OK) return st;
            }
            if (table_filter_append_line(tf, &ch, 1) != 0) return MDF_ERROR_NOMEM;
            continue;
        }
        if (tf->line_len) {
            st = table_filter_replay_line(ps, impl, renderer, sink, tf->line, tf->line_len, 0);
            if (st != MDF_OK) return st;
            table_filter_reset_line(tf);
        }
        st = feed_parse_bytes(ps, impl, renderer, sink, &ch, 1);
        if (st != MDF_OK) return st;
        tf->line_start = ch == '\n';
        /* The first letter resolved the block prefix and space. Never
         * await more input or batch across a delimiter. A feed boundary
         * must not become a word truncation boundary in HTML. */
        if (batch && i + 1 < n && table_is_ascii_letter(ch) && ps->decided &&
            ps->mode < 6 && ps->mode != 3 && !impl->in_code_block &&
            !ps->list_prefix) {
            size_t start;
            size_t end;

            start = i + 1;
            end = batch < n - start ? start + batch : n;
            while (i + 1 < end && table_is_ascii_letter(buf[i + 1])) i++;
            if (i >= start) {
                st = render_emit(renderer, sink, MDF_TOKEN_TEXT, buf + start, i - start + 1, 0);
                if (st != MDF_OK) return st;
            }
        }
    }
    return MDF_OK;
}

static mdf_status table_filter_finish(table_filter *tf, parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_status st;

    /* EOF decides a partial last row just like a newline, but a rejected
     * row must reach the block parser without a synthetic separator. */
    if (tf->line_len && (tf->state == 2 || tf->state == 3)) {
        st = table_filter_complete_line(tf, ps, impl, renderer, sink, 0);
        if (st != MDF_OK) return st;
    }
    if (tf->state == 2 || tf->state == 3)
        st = table_filter_end(tf, ps, impl, renderer, sink, 0);
    else
        st = table_filter_replay_line(ps, impl, renderer, sink, tf->line, tf->line_len, 0);
    table_filter_reset_line(tf);
    return st;
}

static size_t trim_left_span(const char *src, size_t start, size_t end)
{
    while (start < end && (src[start] == ' ' || src[start] == '\t' || src[start] == '\r' || src[start] == '\n')) {
        start++;
    }
    return start;
}

static size_t trim_right_span(const char *src, size_t start, size_t end)
{
    (void)start;
    while (end > 0 && (src[end - 1] == ' ' || src[end - 1] == '\t' || src[end - 1] == '\r' || src[end - 1] == '\n')) {
        end--;
    }
    return end;
}

static int span_equal(const char *src, size_t start, size_t end, const char *want)
{
    size_t n;

    n = strlen(want);
    return end >= start && end - start == n && memcmp(src + start, want, n) == 0;
}

static int next_line_span(const char *src, size_t len, size_t start, int eof, size_t *line_start, size_t *line_end, size_t *next)
{
    size_t i;

    if (start > len) {
        return 0;
    }
    if (start == len) {
        if (!eof) {
            return 0;
        }
        *line_start = start;
        *line_end = start;
        *next = start;
        return 1;
    }
    for (i = start; i < len; i++) {
        if (src[i] == '\n') {
            *line_start = start;
            *line_end = i;
            if (*line_end > *line_start && src[*line_end - 1] == '\r') {
                (*line_end)--;
            }
            *next = i + 1;
            return 1;
        }
    }
    if (!eof) {
        return 0;
    }
    *line_start = start;
    *line_end = len;
    if (*line_end > *line_start && src[*line_end - 1] == '\r') {
        (*line_end)--;
    }
    *next = len;
    return 1;
}

static int parse_opening_frontmatter(const char *src, size_t start, size_t end, char *delim)
{
    if (end - start >= 3 && (unsigned char)src[start] == 0xef && (unsigned char)src[start + 1] == 0xbb && (unsigned char)src[start + 2] == 0xbf) {
        start += 3;
    }
    start = trim_left_span(src, start, end);
    end = trim_right_span(src, start, end);
    if (span_equal(src, start, end, "---")) {
        memcpy(delim, "---", 3);
        return 1;
    }
    if (span_equal(src, start, end, "+++")) {
        memcpy(delim, "+++", 3);
        return 1;
    }
    if (span_equal(src, start, end, ";;;")) {
        memcpy(delim, ";;;", 3);
        return 1;
    }
    return 0;
}

static int frontmatter_metadata_likely(const char *src, size_t start, size_t end)
{
    size_t i;

    start = trim_left_span(src, start, end);
    end = trim_right_span(src, start, end);
    if (start >= end) {
        return 0;
    }
    if (src[start] == '{' || src[start] == '[') {
        return 1;
    }
    for (i = start; i < end; i++) {
        if (src[i] == ':' || src[i] == '=') {
            return 1;
        }
    }
    return 0;
}

static int find_frontmatter_close(const char *src, size_t len, size_t start, const char *delim, int eof, size_t *close_next)
{
    size_t line_start;
    size_t line_end;
    size_t next;
    size_t trim_start;
    size_t trim_end;

    while (start <= len) {
        if (!next_line_span(src, len, start, eof, &line_start, &line_end, &next)) {
            return 0;
        }
        trim_start = trim_left_span(src, line_start, line_end);
        trim_end = trim_right_span(src, trim_start, line_end);
        if (span_equal(src, trim_start, trim_end, delim)) {
            *close_next = next;
            return 1;
        }
        if (next == start) {
            return 0;
        }
        start = next;
        if (start == len && !eof) {
            return 0;
        }
    }
    return 0;
}

static int frontmatter_decide(frontmatter_filter *fm, int eof, const char **out, size_t *out_len, int *decided)
{
    size_t open_start;
    size_t open_end;
    size_t open_next;
    size_t second_start;
    size_t second_end;
    size_t second_next;
    size_t close_next;
    char delim[4];

    *out = NULL;
    *out_len = 0;
    *decided = 0;
    if (!eof && !frontmatter_opening_prefix_possible(fm->probe, fm->len)) {
        *out = fm->probe;
        *out_len = fm->len;
        fm->passthrough = 1;
        *decided = 1;
        return 0;
    }
    if (!next_line_span(fm->probe, fm->len, 0, eof, &open_start, &open_end, &open_next)) {
        return 0;
    }
    if (!parse_opening_frontmatter(fm->probe, open_start, open_end, delim)) {
        *out = fm->probe;
        *out_len = fm->len;
        fm->passthrough = 1;
        *decided = 1;
        return 0;
    }
    delim[3] = '\0';
    if (!next_line_span(fm->probe, fm->len, open_next, eof, &second_start, &second_end, &second_next)) {
        return 0;
    }
    if (!frontmatter_metadata_likely(fm->probe, second_start, second_end)) {
        *out = fm->probe;
        *out_len = fm->len;
        fm->passthrough = 1;
        *decided = 1;
        return 0;
    }
    if (!find_frontmatter_close(fm->probe, fm->len, second_next, delim, eof, &close_next)) {
        if (eof) {
            *out = fm->probe;
            *out_len = fm->len;
            fm->passthrough = 1;
            *decided = 1;
        }
        return 0;
    }
    *out = fm->probe + close_next;
    *out_len = fm->len - close_next;
    fm->passthrough = 1;
    *decided = 1;
    return 0;
}

static mdf_status flush_immediate_spaces(parse_state *ps, mdf_renderer *renderer, mdf_sink *sink)
{
    size_t i;
    mdf_status st;

    for (i = 0; i < ps->immediate_spaces_len; i++) {
        st = render_emit(renderer, sink, MDF_TOKEN_SPACE, ps->immediate_spaces + i, 1, 0);
        if (st != MDF_OK) {
            return st;
        }
    }
    ps->immediate_spaces_len = 0;
    return MDF_OK;
}

static mdf_status emit_space_prefix(mdf_renderer *renderer, mdf_sink *sink, size_t count)
{
    char spaces[32];
    size_t n;
    mdf_status st;

    while (count > 0) {
        n = count < sizeof(spaces) ? count : sizeof(spaces);
        memset(spaces, ' ', n);
        st = render_emit(renderer, sink, MDF_TOKEN_TEXT, spaces, n, 0);
        if (st != MDF_OK) {
            return st;
        }
        count -= n;
    }
    return MDF_OK;
}

static mdf_status emit_quote_prefix_depth_level(parse_state *ps, mdf_renderer *renderer, mdf_sink *sink, int depth, int level);
static mdf_status emit_quote_suffixes(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink);

static mdf_status flush_pending_list_item_end(mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    if (!impl->list_boundary) {
        return MDF_OK;
    }
    impl->list_boundary = LIST_CLOSED;
    return render_emit(renderer, sink, MDF_TOKEN_LIST_ITEM_END, NULL, 0, 0);
}

/* A blank line or a confirmed child ends the item's inline paragraph.
 * Finish it before emitting structural newlines, which an open emphasis
 * span could otherwise consume as soft breaks. Keep the list itself. */
static mdf_status finish_list_paragraph(mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    if (impl->list_boundary != LIST_SOFT_BREAK && impl->list_boundary != LIST_HARD_BREAK) return MDF_OK;
    return render_emit(renderer, sink, MDF_TOKEN_PARAGRAPH_END, NULL, 0, 0);
}

static mdf_status flush_pending_list_blank_breaks(mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_status st;

    impl->list_boundary = LIST_BLOCK_BREAK;
    st = render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0);
    if (st != MDF_OK) return st;
    return render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0);
}

static mdf_status emit_pending_list_item_start(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    int quote_level;

    if (!ps->list_item_start_pending) {
        return MDF_OK;
    }
    ps->list_item_start_pending = 0;
    quote_level = ps->quote_depth > 0 ? ps->quote_depth : ps->pending_quote_depth;
    if (quote_level <= 0 && impl != NULL) {
        quote_level = impl->prev_quote_depth;
    }
    return render_emit(renderer,
                sink,
                MDF_TOKEN_LIST_ITEM_START,
                ps->list_marker,
                ps->list_marker_len,
                quote_level);
}

static mdf_status flush_pending_quote_blank(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, int keep_quote)
{
    mdf_impl *render;
    mdf_status st;

    if (impl->pending_quote_blank_depth <= 0) return MDF_OK;
    render = mdf_renderer_is_builtin(renderer) ? (mdf_impl *)renderer->impl : NULL;
    /* An explicit blank marker supplies the separator itself. A break
     * from the previous owner cannot follow it into the next paragraph. */
    if (render) {
        render->pending_quote_paragraph_separator = 0;
        render->pending_list_quote_blank_indent = 0;
    }
    if (keep_quote > 0) {
        if (render) {
            size_t padding;

            padding = fitting_padding(renderer, impl->pending_quote_blank_depth, impl->pending_quote_blank_padding);
            render->quote_prefix_indent = (int)padding + render->opts.margin_left;
        }
        st = emit_quote_prefix_depth_level(ps, renderer, sink, impl->pending_quote_blank_depth,
                                           MDF_QUOTE_NEW_LINE | MDF_QUOTE_END_INLINE);
        impl->pending_quote_blank_depth = 0;
        if (st != MDF_OK) {
            return st;
        }
        return emit_quote_suffixes(ps, impl, renderer, sink);
    }
    impl->pending_quote_blank_depth = 0;
    impl->prev_quote_depth = 0;
    if (keep_quote == 0) {
        /* A paragraph or heading can already own this separation.
         * Its queued breaks will be emitted with the next block. */
        if (render && !render->pending_quote_end && render->pending_breaks) return MDF_OK;
        /* A newline inside an open quote repeats its prefix. Outside
         * the quote the same blank line ends the paragraph instead. */
        return render_emit(renderer, sink, render && render->pending_quote_end ?
                           MDF_TOKEN_PARAGRAPH_END : MDF_TOKEN_NEWLINE, NULL, 0, 0);
    }
    return MDF_OK;
}

static int blank_quote_depth(parse_state *ps)
{
    size_t i;

    i = mdf_indent_bytes(ps->prefix, ps->prefix_len, SIZE_MAX, NULL);
    if (i == ps->prefix_len) return ps->pending_quote_depth;
    return i + 1 == ps->prefix_len && ps->prefix[i] == '>' ? ps->pending_quote_depth + 1 : -1;
}

static mdf_status emit_quote_prefix_depth_level(parse_state *ps, mdf_renderer *renderer, mdf_sink *sink, int depth, int level)
{
    mdf_status st;

    while (ps->quote_depth < depth) {
        st = render_emit(renderer, sink, MDF_TOKEN_BLOCKQUOTE_START, NULL, 0, level);
        if (st != MDF_OK) {
            return st;
        }
        ps->quote_depth++;
    }
    return MDF_OK;
}

static mdf_status flush_pending_quote_prefix(parse_state *ps, mdf_parser_impl *impl,
                                             mdf_renderer *renderer, mdf_sink *sink)
{
    int flags;
    int depth;

    depth = ps->pending_quote_depth;
    if (!depth) return MDF_OK;
    ps->pending_quote_depth = 0;
    flags = impl->prev_quote_depth > depth || impl->list_boundary == LIST_BLOCK_BREAK ? MDF_QUOTE_NEW_LINE : 0;
    if (impl->prev_quote_depth && impl->prev_quote_depth != depth) flags |= MDF_QUOTE_END_INLINE;
    if (ps->quote_parent && mdf_renderer_is_builtin(renderer)) {
        mdf_impl *render;
        size_t padding;

        render = (mdf_impl *)renderer->impl;
        padding = fitting_padding(renderer, depth, list_container(impl, 0, SIZE_MAX)->padding);
        render->quote_prefix_indent = (int)padding + render->opts.margin_left;
    }
    set_quote_gaps(impl, renderer, ps->quote_parent ? depth : 0);
    return emit_quote_prefix_depth_level(ps, renderer, sink, depth, flags);
}

static mdf_status emit_quote_suffixes(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_status st;

    if (ps->quote_depth <= 0) {
        impl->prev_quote_depth = 0;
        return MDF_OK;
    }
    impl->prev_quote_depth = ps->quote_depth;
    while (ps->quote_depth > 0) {
        st = render_emit(renderer, sink, MDF_TOKEN_BLOCKQUOTE_END, NULL, 0, 0);
        if (st != MDF_OK) {
            return st;
        }
        ps->quote_depth--;
    }
    return MDF_OK;
}

static mdf_status close_fence_quotes(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_status st;

    while (impl->fence_quote_depth > 0) {
        st = render_emit(renderer, sink, MDF_TOKEN_BLOCKQUOTE_END, NULL, 0, 0);
        if (st != MDF_OK) {
            return st;
        }
        impl->fence_quote_depth--;
    }
    impl->prev_quote_depth = 0;
    ps->quote_depth = 0;
    ps->pending_quote_depth = 0;
    return MDF_OK;
}

static mdf_status emit_chart_block(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, int kind)
{
    mdf_status st;

    st = render_emit(renderer, sink, MDF_TOKEN_CHART_BLOCK, impl->fence_buf, impl->fence_len, kind);
    impl->fence_len = 0;
    if (impl->fence_buf != NULL) {
        impl->fence_buf[0] = '\0';
    }
    if (st != MDF_OK) return st;
    return close_fence_quotes(ps, impl, renderer, sink);
}

/* A separator settles the previous word before the block parser
 * knows whether the separator itself will be visible. */
static mdf_status settle_ansi_word(mdf_renderer *renderer, mdf_sink *sink, char boundary)
{
    mdf_impl *render;

    if (!mdf_renderer_is_builtin(renderer)) return MDF_OK;
    render = (mdf_impl *)renderer->impl;
    if (render->format != MDF_FORMAT_ANSI) return MDF_OK;
    /* A tab belongs to an ordinary layout word, but it rules out
     * punctuation attached to a closed code span or link. */
    if (boundary == '\t' && !render->placement.kind && render->inline_mode != ANSI_CODE) return MDF_OK;
    if (ansi_emit_space_boundary_word(render, sink) < 0)
        return mdf_renderer_fail_from_impl(renderer, render, "sink write failed");
    return MDF_OK;
}

static mdf_status feed_separator(parse_state *ps, mdf_renderer *renderer, mdf_sink *sink, char c)
{
    mdf_status st;

    if (!ps->immediate_spaces_len) {
        st = settle_ansi_word(renderer, sink, c);
        if (st != MDF_OK) return st;
    }
    if (c == '\t') ps->trailing_spaces = 0;
    else if (ps->trailing_spaces < 2) ps->trailing_spaces++;
    if (ps->immediate_spaces_len == sizeof(ps->immediate_spaces)) {
        st = flush_immediate_spaces(ps, renderer, sink);
        if (st != MDF_OK) return st;
        return render_emit(renderer, sink, MDF_TOKEN_SPACE, &c, 1, 0);
    }
    ps->immediate_spaces[ps->immediate_spaces_len++] = c;
    return MDF_OK;
}

/* The separator that rules out a marker is already the first byte
 * of the next whitespace decision. Keep structural padding as text. */
static mdf_status emit_probe_text(parse_state *ps, mdf_renderer *renderer, mdf_sink *sink, const char *text, size_t len)
{
    size_t n;
    mdf_status st;

    n = len;
    while (n && (text[n - 1] == ' ' || text[n - 1] == '\t')) n--;
    if (!n) n = len;
    st = render_emit(renderer, sink, MDF_TOKEN_TEXT, text, n, 0);
    while (st == MDF_OK && n < len) st = feed_separator(ps, renderer, sink, text[n++]);
    return st;
}

static mdf_status flush_prefix(parse_state *ps, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_status st;

    if (ps->prefix_len == 0) {
        return MDF_OK;
    }
    if (ps->pending_soft_space) {
        st = render_emit(renderer, sink, MDF_TOKEN_SPACE, " ", 1, 0);
        if (st != MDF_OK) {
            return st;
        }
        ps->pending_soft_space = 0;
    }
    st = emit_probe_text(ps, renderer, sink, ps->prefix, ps->prefix_len);
    ps->prefix_len = 0;
    return st;
}

/* Hard breaks and explicit quote lines preserve literal indentation
 * beyond the item. Ordinary paragraph starts normalize leading spaces. */
static size_t continuation_indent(const mdf_parser_impl *impl, const mdf_list_level *list, size_t indent)
{
    if ((impl->list_boundary == LIST_HARD_BREAK || (list->quote_depth && impl->list_boundary == LIST_BLOCK_BREAK)) &&
        list->content && indent > list->content)
        return list->content;
    return indent;
}

/* The first non-marker byte, newline and EOF all reject a partial
 * list marker or fence in the same way. Keep the quote and drop only
 * the continuation padding before passing the literal prefix on. */
static mdf_status flush_quoted_item_text(parse_state *ps, mdf_parser_impl *impl,
                                         mdf_renderer *renderer, mdf_sink *sink)
{
    size_t i;
    int depth;
    mdf_status st;

    depth = ps->pending_quote_depth ? ps->pending_quote_depth :
            ps->quote_depth ? ps->quote_depth : impl->prev_quote_depth;
    i = mdf_indent_bytes(ps->prefix, ps->prefix_len, SIZE_MAX, NULL);
    /* A nested quote repeats its prefix on a fresh line. Restore all
     * its markers before applying the item's continuation indent. */
    if ((depth > 1 || impl->prev_quote_depth > depth) && current_list(impl)->quote_depth == depth)
        impl->list_boundary = LIST_BLOCK_BREAK;
    i = continuation_indent(impl, list_container(impl, depth, SIZE_MAX), i);
    st = ps->pending_quote_depth ? flush_pending_quote_prefix(ps, impl, renderer, sink) :
         emit_quote_prefix_depth_level(ps, renderer, sink, depth,
                                       impl->list_boundary == LIST_BLOCK_BREAK ? MDF_QUOTE_NEW_LINE : 0);
    if (st != MDF_OK) return st;
    if (impl->list_boundary == LIST_BLOCK_BREAK && mdf_renderer_is_builtin(renderer)) {
        mdf_impl *render;

        render = (mdf_impl *)renderer->impl;
        render->ansi_quoted_list = ANSI_QUOTED_CONTINUATION;
        render->suppress_list_hardbreak_space = 1;
    }
    if (i) {
        memmove(ps->prefix, ps->prefix + i, ps->prefix_len - i);
        ps->prefix_len -= i;
    }
    ps->pending_soft_space = 0;
    ps->decided = 1;
    return flush_prefix(ps, renderer, sink);
}

/* Shared by quote interruption, list continuation and item start.
 * Return -1 while undecided, 0 for text or the index of the separator. */
static int list_marker_prefix(const char *s, size_t len, size_t i)
{
    size_t j;

    j = i;
    while (j - i < 10 && j < len && s[j] >= '0' && s[j] <= '9') j++;
    /* Markdown permits one to nine digits. A tenth digit settles
     * ordinary text before conversion, even on a 32-bit target. */
    if (j - i > 9) return 0;
    if (j == len) return -1;
    if (j == i ? (s[j] != '-' && s[j] != '*' && s[j] != '+') :
                 (s[j] != '.' && s[j] != ')')) return 0;
    if (j + 1 == len) return -1;
    return s[j + 1] == ' ' || s[j + 1] == '\t' ? (int)j + 1 : 0;
}

/* Unordered items probe at most four further bytes. A partial task
 * changes no indent until the space after the closing bracket. */
static int list_task_prefix(const char *s, size_t len)
{
    return len && s[0] == '[' && (len < 2 || s[1] == ' ' || s[1] == 'x' || s[1] == 'X') &&
           (len < 3 || s[2] == ']') && (len < 4 || s[3] == ' ');
}

/* Like a list marker, a heading is undecided up to the separator. */
static int heading_prefix(const char *s, size_t len, size_t i)
{
    size_t start;

    start = i;
    while (i - start < 7 && i < len && s[i] == '#') i++;
    if (i == start || i - start > 6) return 0;
    if (i == len) return -1;
    return s[i] == ' ' ? (int)(i - start) : 0;
}

static mdf_status resolve_prefix(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, int final);

/* Each indented line already emitted its quote suffixes. The previous
 * depth describes the code owner, not a set of open quote tokens. */
static mdf_status finish_indented_code(mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    impl->in_indent_code = 0;
    impl->prev_quote_depth = 0;
    impl->prev_quote_line_text = 0;
    return render_emit(renderer, sink, MDF_TOKEN_CODE_BLOCK_END, NULL, 0, 0);
}

static mdf_status end_line(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, int newline)
{
    mdf_status st;
    int blank_depth;

    if (ps->mode == 7) {
        /* Inline recovery and chart recognition consume the same
         * complete info string, independent of prefix indentation. */
        impl->chart_kind = impl->fence_len ? chart_info_kind(impl->fence_buf, impl->fence_len) : 0;
        if (impl->fence_len) release_fence_buffer(impl);
        /* A marker on this line already establishes its list item.
         * Otherwise the confirmed block selects its owning container. */
        if (!ps->list_marker_len && !ps->quote_depth) {
            st = resolve_prefix(ps, impl, renderer, sink, 0);
            if (st != MDF_OK) return st;
        }
        st = finish_block_paragraph(ps, impl, renderer, sink);
        if (st != MDF_OK) return st;
        if (ps->list_marker_len || impl->list_boundary) impl->list_boundary = LIST_BLOCK_BREAK;
        impl->fence_quote_depth = ps->quote_depth;
        if (!impl->chart_kind) {
            impl->in_code_block = 1;
            st = render_emit(renderer, sink, MDF_TOKEN_CODE_BLOCK_START, NULL, 0, 0);
        } else {
            impl->in_chart_block = newline;
            st = newline ? MDF_OK : emit_chart_block(ps, impl, renderer, sink, impl->chart_kind);
        }
        goto reset_line;
    }
    if (impl->in_chart_block) {
        if (ps->fence_close_ticks >= impl->fence_ticks) {
            int kind;

            kind = impl->chart_kind;
            impl->in_chart_block = 0;
            impl->chart_kind = 0;
            ps->prefix_len = 0;
            ps->decided = 1;
            ps->mode = 6;
            st = emit_chart_block(ps, impl, renderer, sink, kind);
            if (st != MDF_OK) {
                return st;
            }
            goto reset_line;
        }
        st = emit_fenced_line_prefix(ps, impl, renderer, sink);
        if (st != MDF_OK) return st;
        if (fence_append(impl, "\n", 1) != 0) {
            return MDF_ERROR_NOMEM;
        }
        st = MDF_OK;
        goto reset_line;
    }
    if (impl->in_code_block && !ps->decided) {
        if (ps->fence_close_ticks >= impl->fence_ticks) {
            impl->in_code_block = 0;
            ps->mode = 6;
            st = render_emit(renderer, sink, MDF_TOKEN_CODE_BLOCK_END, NULL, 0, 0);
            if (st == MDF_OK) st = close_fence_quotes(ps, impl, renderer, sink);
        } else {
            st = emit_fenced_line_prefix(ps, impl, renderer, sink);
            if (st == MDF_OK) st = render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0);
        }
        goto reset_line;
    }
    /* LF and EOF reject incomplete task and fence prefixes alike. */
    ps->hard_break = newline && ps->trailing_spaces >= 2;
    if (ps->list_prefix) {
        ps->list_prefix = LIST_PREFIX_NONE;
        st = emit_pending_list_item_start(ps, impl, renderer, sink);
        if (st != MDF_OK) return st;
        st = flush_prefix(ps, renderer, sink);
        if (st != MDF_OK) return st;
    }
    blank_depth = ps->decided ? -1 : blank_quote_depth(ps);
    /* LF and EOF confirm a bare quote just like its optional space.
     * Resolve its owner before saving a deferred blank line. */
    if (blank_depth > ps->pending_quote_depth) {
        st = resolve_prefix(ps, impl, renderer, sink, 1);
        if (st != MDF_OK) return st;
    }
    if (blank_depth >= 0) {
        if (impl->in_indent_code) {
            ps->pending_soft_space = 0;
            st = finish_indented_code(impl, renderer, sink);
            if (st != MDF_OK || !blank_depth) goto reset_line;
        }
        /* Another explicit marker confirms the prior quoted blank.
         * An unquoted paragraph boundary supplies its own separator. */
        st = flush_pending_quote_blank(ps, impl, renderer, sink, blank_depth ? 1 : -1);
        if (st != MDF_OK) return st;
        trim_quote_lists(impl, blank_depth);
        impl->prev_quote_line_text = 0;
    }
    if (blank_depth > 0) {
        ps->immediate_spaces_len = 0;
        st = flush_pending_list_item_end(impl, renderer, sink);
        if (st != MDF_OK) return st;
        ps->pending_soft_space = 0;
        impl->pending_quote_blank_padding = list_container(impl, 0, SIZE_MAX)->padding;
        impl->pending_quote_blank_depth = blank_depth;
        st = MDF_OK;
    } else if (!ps->decided && ps->thematic_count >= 3) {
        ps->immediate_spaces_len = 0;
        st = end_block_lists(impl, ps, renderer, sink);
        if (st != MDF_OK) return st;
        st = finish_block_paragraph(ps, impl, renderer, sink);
        if (st != MDF_OK) return st;
        st = render_emit(renderer, sink, MDF_TOKEN_THEMATIC_BREAK, NULL, 0, 0);
        impl->prev_quote_depth = 0;
    } else if (blank_depth == 0) {
        int ended_item;

        ended_item = impl->list_boundary;
        ps->immediate_spaces_len = 0;
        ps->pending_soft_space = 0;
        ps->prefix_len = 0;
        if (impl->list_boundary && !impl->prev_quote_depth) {
            st = finish_list_paragraph(impl, renderer, sink);
            if (st != MDF_OK) return st;
            impl->list_boundary = LIST_BLANK_PENDING;
            goto reset_line;
        }
        st = flush_pending_list_item_end(impl, renderer, sink);
        if (st != MDF_OK) return st;
        if (ended_item) {
            impl->prev_quote_depth = 0;
            st = render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0);
        } else if (impl->prev_hard_break && !impl->prev_quote_depth) {
            st = render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0);
        } else {
            st = render_emit(renderer, sink, MDF_TOKEN_PARAGRAPH_END, NULL, 0, 0);
            impl->prev_quote_depth = 0;
        }
    } else {
        ps->immediate_spaces_len = 0;
        /* A line ending rejects an unfinished marker. Resolve the same
         * container and paragraph boundary as any other rejecting byte. */
        st = !ps->decided && ps->prefix_len ? resolve_prefix(ps, impl, renderer, sink, 1) :
             flush_prefix(ps, renderer, sink);
        if (st != MDF_OK) return st;
        if (newline && !ps->hard_break && !impl->in_code_block && !ps->quote_depth && ps->mode == 0) {
            st = settle_ansi_word(renderer, sink, '\n');
            if (st != MDF_OK) return st;
        }
        if (ps->mode == 6) {
            st = MDF_OK;
        } else if (impl->in_code_block || ps->mode == 3) {
            st = render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0);
        } else if (ps->mode == 1) {
            st = render_emit(renderer, sink, MDF_TOKEN_HEADING_END, NULL, 0, ps->heading_level);
        } else {
            if (ps->mode == 4 || impl->list_boundary) {
                impl->list_boundary = ps->hard_break ? LIST_HARD_BREAK : LIST_SOFT_BREAK;
                impl->prev_quote_line_text = 0;
            } else if (ps->quote_depth && (!current_list(impl)->content || (ps->quote_parent && !impl->list_stack[ps->quote_parent].quote_depth))) {
                impl->prev_quote_line_text = 1;
            }
            ps->pending_soft_space = !ps->quote_depth && !ps->hard_break && ps->mode != 4;
            if (ps->hard_break) {
                mdf_impl *render;

                /* Commit the break now. Only the next line can establish
                 * whether a quote or list prefix belongs after it. */
                render = mdf_renderer_is_builtin(renderer) ? (mdf_impl *)renderer->impl : NULL;
                if (render) render->source_hard_break = 1;
                st = render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0);
                if (st == MDF_OK) st = emit_quote_suffixes(ps, impl, renderer, sink);
                if (render) render->source_hard_break = 0;
                goto reset_line;
            }
            if (ps->mode == 4) st = render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, -1);
        }
        if (st == MDF_OK) {
            st = emit_quote_suffixes(ps, impl, renderer, sink);
            /* Only paragraph lines can continue a quote lazily. A
             * heading ends here, even when it belongs to a list. */
            if (ps->mode == 1) {
                impl->prev_quote_depth = 0;
                impl->prev_quote_line_text = 0;
            }
        }
    }
reset_line:
    parse_reset_line(ps, impl);
    return st;
}

static mdf_status feed_decided(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, char c);

/* Plan the level without popping ancestors or advancing an ordinal
 * until the normalized marker fits the renderer's token. */
static mdf_list_level *plan_list_level(mdf_parser_impl *impl, size_t indent, int quote_depth,
                                       int ordered, mdf_list_level *level)
{
    mdf_list_level *parent;

    parent = current_list(impl);
    while (parent->quote_depth > quote_depth || (parent->quote_depth == quote_depth && parent->source > indent))
        parent--;
    if (parent != impl->list_stack && parent->quote_depth == quote_depth && parent->source == indent) {
        *level = *parent;
        return parent;
    }
    if (parent == impl->list_stack + MDF_MAX_LIST_DEPTH) return NULL;
    level->quote_depth = quote_depth;
    level->source = (unsigned short)indent;
    level->visual = indent ? 2 : 0;
    if (parent->quote_depth == quote_depth) {
        level->visual += parent->visual;
        /* Numbered sublists use a compact step unless renumbering
         * widened the parent marker. Its padding survives quote breaks. */
        if (indent >= parent->content && level->visual < parent->padding &&
            (!ordered || parent->padding - parent->visual > parent->content - parent->source))
            level->visual = parent->padding;
    }
    level->next = 0;
    return parent + 1;
}

static mdf_status start_list_item(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer,
                                  mdf_sink *sink, size_t indent, size_t separator)
{
    mdf_list_level level;
    mdf_list_level *slot;
    char marker[32];
    int length;
    size_t i;
    int ordered;
    int child;
    mdf_list_level *parent;
    mdf_status st;

    ordered = separator > indent + 1;
    parent = current_list(impl);
    slot = plan_list_level(impl, indent, ps->quote_depth, ordered, &level);
    if (!slot || separator + 1 >= sizeof(ps->prefix)) {
        ps->decided = 1;
        return flush_prefix(ps, renderer, sink);
    }
    child = !ordered && impl->list_boundary && slot - 1 == parent &&
            parent->quote_depth == ps->quote_depth && indent >= parent->content;
    if (ordered) {
        unsigned long number;

        number = level.next;
        if (!number) {
            for (i = indent; i + 1 < separator; i++)
                number = number * 10 + (unsigned long)(ps->prefix[i] - '0');
        }
        /* A generated ordinal may grow beyond the source digit limit.
         * Never roll its successor over to the unnumbered sentinel. */
        if (number == ULONG_MAX) {
            ps->decided = 1;
            return flush_prefix(ps, renderer, sink);
        }
        length = sprintf(marker, "%lu%c", number, ps->prefix[separator - 1]);
        level.next = number + 1;
    } else {
        level.next = 0;
        marker[0] = '-';
        length = 1;
    }
    if (length <= 0 || level.visual + (size_t)length >= sizeof(ps->list_marker)) {
        ps->decided = 1;
        return flush_prefix(ps, renderer, sink);
    }
    memset(ps->list_marker, ' ', level.visual);
    memcpy(ps->list_marker + level.visual, marker, (size_t)length);
    ps->list_marker_len = level.visual + (size_t)length;
    if (child) {
        st = finish_list_paragraph(impl, renderer, sink);
        if (st != MDF_OK) return st;
        st = impl->list_boundary == LIST_SOFT_BREAK ?
            render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0) : MDF_OK;
        impl->list_boundary = LIST_CLOSED;
        if (st == MDF_OK && parent->next)
            st = render_emit(renderer, sink, MDF_TOKEN_NEWLINE, NULL, 0, 0);
    } else {
        st = flush_pending_list_item_end(impl, renderer, sink);
    }
    if (st != MDF_OK) return st;
    /* The required separator counts once, including a tab. Further
     * source padding belongs to the item prefix. */
    level.content = (unsigned short)(separator + 1);
    level.padding = (unsigned char)(ps->list_marker_len + 1);
    *slot = level;
    impl->list_stack_len = (size_t)(slot - impl->list_stack);
    st = finish_block_paragraph(ps, impl, renderer, sink);
    if (st != MDF_OK) return st;
    ps->prefix_len = 0;
    ps->decided = 1;
    ps->mode = 4;
    ps->list_prefix = LIST_PREFIX_ITEM;
    ps->list_item_start_pending = 1;
    return ordered ? emit_pending_list_item_start(ps, impl, renderer, sink) : MDF_OK;
}

/* The opening run alone cannot end a paragraph. Keep its original
 * prefix intact until a line ending confirms a block or a backtick
 * sends the prefix through ordinary inline continuation. */
static mdf_status probe_fence(parse_state *ps, mdf_parser_impl *impl, size_t start)
{
    impl->fence_marker = ps->prefix[start];
    impl->fence_ticks = 3;
    ps->decided = 1;
    ps->mode = 7;
    return MDF_OK;
}

/* Both list kinds measure source padding before classifying the first
 * content. Only a bullet can introduce a task. A fence uses the same
 * opener, info string and container as on a continuation line. */
static mdf_status feed_list_prefix(parse_state *ps, mdf_parser_impl *impl,
                                   mdf_renderer *renderer, mdf_sink *sink, char c)
{
    mdf_list_level *list;
    mdf_status st;
    size_t start;
    int task;
    int fence;

    list = current_list(impl);
    ps->prefix[ps->prefix_len++] = c;
    start = table_trim_left(ps->prefix, 0, ps->prefix_len);
    if (start == ps->prefix_len) {
        if (ps->list_prefix == LIST_PREFIX_ITEM) list->content += c == '\t' ? 4 - list->content % 4 : 1;
        else ps->trailing_spaces = c == '\t' ? 0 : ps->trailing_spaces + 1;
        if (start < LIST_PREFIX_PADDING_LIMIT) return MDF_OK;
    } else ps->trailing_spaces = 0;
    task = ps->list_prefix == LIST_PREFIX_ITEM && !list->next &&
           list_task_prefix(ps->prefix + start, ps->prefix_len - start);
    if (task && ps->prefix_len - start < 4) return MDF_OK;
    st = emit_pending_list_item_start(ps, impl, renderer, sink);
    if (st != MDF_OK) return st;
    fence = fence_prefix(ps->prefix + start, ps->prefix_len - start, impl->deck_slide);
    if (fence < 0) {
        /* The first tick already confirms the visible list marker. */
        if (mdf_renderer_is_builtin(renderer)) {
            mdf_impl *render;

            render = (mdf_impl *)renderer->impl;
            if (render->format == MDF_FORMAT_ANSI && ansi_flush_pending_list_marker_if_any(render, sink) != 0)
                return mdf_renderer_fail_from_impl(renderer, render, "sink write failed");
        }
        return MDF_OK;
    }
    if (!task) {
        ps->list_prefix = LIST_PREFIX_NONE;
        return fence ? probe_fence(ps, impl, start) : flush_prefix(ps, renderer, sink);
    }
    /* Confirm the checkbox and its separator together. The renderer
     * owns its placement, including when a fence supplies the body. */
    list->content += 4;
    list->padding += 4;
    ps->prefix_len = 0;
    ps->list_prefix = LIST_PREFIX_TASK_BODY;
    st = ps->prefix[start + 1] == ' ' ? render_emit(renderer, sink, MDF_TOKEN_TASK_UNCHECKED, NULL, 0, 0) :
         render_emit(renderer, sink, MDF_TOKEN_TASK_CHECKED, ps->prefix + start + 1, 1, 0);
    if (st != MDF_OK) return st;
    return render_emit(renderer, sink, MDF_TOKEN_SPACE, " ", 1, 0);
}

static mdf_status start_indented_code(parse_state *ps, mdf_parser_impl *impl,
                                      mdf_renderer *renderer, mdf_sink *sink, const mdf_list_level *list)
{
    size_t padding;
    mdf_status st;

    impl->list_stack_len = list->content ? (size_t)(list - impl->list_stack) : ps->quote_parent;
    st = flush_pending_list_item_end(impl, renderer, sink);
    if (st != MDF_OK) return st;
    st = flush_pending_quote_prefix(ps, impl, renderer, sink);
    if (st != MDF_OK) return st;
    if (ps->quote_depth) {
        impl->prev_quote_line_text = 0;
    } else {
        st = finish_block_paragraph(ps, impl, renderer, sink);
        if (st != MDF_OK) return st;
    }
    padding = code_list_padding(impl, renderer, ps->quote_depth, list->padding);
    if (padding && !ps->quote_depth) {
        st = emit_space_prefix(renderer, sink, padding);
        if (st != MDF_OK) return st;
    }
    if (!impl->in_indent_code) {
        st = render_emit(renderer, sink, MDF_TOKEN_CODE_BLOCK_START, NULL, 0, ps->quote_depth);
        if (st != MDF_OK) return st;
        impl->in_indent_code = 1;
    }
    ps->decided = 1;
    ps->mode = 3;
    if (padding && ps->quote_depth) {
        st = emit_fence_run(impl, renderer, sink, ' ', padding);
        if (st != MDF_OK) return st;
    }
    st = emit_code_prefix(ps, impl, renderer, sink, list->content + 4u);
    ps->prefix_len = 0;
    return st;
}

static int prefix_quote_depth(const parse_state *ps)
{
    return ps->pending_quote_depth ? ps->pending_quote_depth : ps->quote_depth;
}

static void consume_quote_prefix(parse_state *ps)
{
    ps->prefix_len = ps->cursor.extra;
    if (ps->prefix_len) memset(ps->prefix, ' ', ps->prefix_len);
}

static mdf_status decide_prefix(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, char c)
{
    mdf_status st;

    if (c == '\r') {
        return MDF_OK;
    }
    if (c == '\n') return end_line(ps, impl, renderer, sink, 1);
    advance_prefix(&ps->cursor, c);
    if (ps->fence_quote_space) {
        ps->fence_quote_space = 0;
        if (c == ' ' || c == '\t') {
            consume_quote_prefix(ps);
            return MDF_OK;
        }
    }
    if (ps->fence_close_ticks > 0) {
        if (!ps->fence_close_padding && c == impl->fence_marker) {
            ps->fence_close_ticks++;
        } else if (ps->fence_close_ticks >= impl->fence_ticks && (c == ' ' || c == '\t')) {
            ps->fence_close_padding = 1;
        } else {
            st = emit_fenced_line_prefix(ps, impl, renderer, sink);
            if (st != MDF_OK) return st;
            return feed_decided(ps, impl, renderer, sink, c);
        }
        return retain_fence_byte(ps, impl, c);
    }
    if (ps->prefix_len >= sizeof(ps->prefix)) {
        ps->decided = 1;
        if (impl->in_code_block || impl->in_chart_block) {
            st = emit_fenced_line_prefix(ps, impl, renderer, sink);
        } else {
            st = flush_prefix(ps, renderer, sink);
        }
        if (st != MDF_OK) {
            return st;
        }
        return feed_decided(ps, impl, renderer, sink, c);
    }
    ps->prefix[ps->prefix_len++] = c;
    if (impl->in_code_block || impl->in_chart_block) {
        size_t content_start;
        int content;

        content = fence_content_start(impl, ps, &content_start);
        if (content == 0) {
            /* Consume each confirmed marker and its optional separator
             * as on the opener. Only the next indentation remains pending. */
            if (c == '>') {
                ps->fence_quotes++;
                ps->fence_quote_space = 1;
                ps->prefix_len = 0;
            }
            return MDF_OK;
        }
        if (content > 0 && ps->prefix[content_start] == impl->fence_marker) {
            ps->fence_close_ticks = 1;
            return MDF_OK;
        }
        return emit_fenced_line_prefix(ps, impl, renderer, sink);
    }
    return resolve_prefix(ps, impl, renderer, sink, 0);
}

static mdf_status resolve_prefix(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, int final)
{
    size_t i;
    size_t marker_visual_indent;
    int marker;
    int block;
    int depth;
    mdf_list_level *list;
    int opens_fence;
    int leaves_quote;
    int indented;
    int hashes;
    int quote;
    char c;
    mdf_status st;

    c = ps->prefix[ps->prefix_len - 1];
    i = mdf_indent_bytes(ps->prefix, ps->prefix_len, SIZE_MAX, &marker_visual_indent);
    if (i == ps->prefix_len && !ps->quote_padding_pending) return MDF_OK;
    depth = prefix_quote_depth(ps);
    list = list_container(impl, depth, i == ps->prefix_len ? SIZE_MAX : marker_visual_indent);
    indented = marker_visual_indent >= list->content + 4u;
    quote = i < ps->prefix_len && !indented && ps->prefix[i] == '>' &&
            (i + 1 == ps->prefix_len || ps->prefix[i + 1] == ' ' || ps->prefix[i + 1] == '\t');
    /* Content or code indentation settles the outer list padding.
     * A blank quote or a possible deeper marker is still undecided. */
    if (ps->quote_padding_pending && !quote && (indented || i < ps->prefix_len)) {
        st = emit_space_prefix(renderer, sink, fitting_padding(renderer, depth, ps->quote_padding_pending));
        if (st != MDF_OK) return st;
        ps->quote_padding_pending = 0;
    }
    if (i == ps->prefix_len || (!final && ps->prefix[0] == '`' && ps->prefix_len < 3)) return MDF_OK;
    if (impl->list_boundary == LIST_BLANK_PENDING) {
        st = flush_pending_list_blank_breaks(impl, renderer, sink);
        if (st != MDF_OK) {
            return st;
        }
    }
    /* Only the same quote container can continue indented code.
     * While consuming its markers the indentation is still undecided. */
    if (impl->in_indent_code && !(quote && depth < impl->prev_quote_depth) &&
        !(indented && depth == impl->prev_quote_depth)) {
        st = finish_indented_code(impl, renderer, sink);
        if (st != MDF_OK) return st;
    }
    if (quote && !final && i + 1 == ps->prefix_len) return MDF_OK;
    if (depth && !quote) trim_quote_lists(impl, depth);
    if (impl->pending_quote_blank_depth) {
        st = flush_pending_quote_blank(ps, impl, renderer, sink, quote);
        if (st != MDF_OK) return st;
    }
    block = impl->list_boundary == LIST_BLOCK_BREAK || !impl->list_boundary;
    if (quote) {
        int changed_owner;

        changed_owner = list_container(impl, depth, SIZE_MAX) != list;
        if (ps->pending_soft_space || changed_owner) {
            st = finish_block_paragraph(ps, impl, renderer, sink);
            if (st != MDF_OK) return st;
        }
        /* Quote ownership comes from the source indent. Ending a line
         * can clear both the renderer's padding and the pending item. */
        if (list->content) ps->quote_parent = (size_t)(list - impl->list_stack);
        if (changed_owner) {
            st = end_block_lists(impl, ps, renderer, sink);
            if (st != MDF_OK) return st;
            impl->prev_quote_depth = 0;
        }
        if (!depth) {
            mdf_impl *render;

            render = mdf_renderer_is_builtin(renderer) ? (mdf_impl *)renderer->impl : NULL;
            if (render && !list->content) render->quote_prefix_indent = 0;
            if (list->content && !impl->prev_quote_depth &&
                !(impl->list_boundary && current_list(impl)->quote_depth && render)) {
                if (render && render->pending_quote_paragraph_separator) ansi_defer_list_quote_blank(render);
                st = flush_pending_list_item_end(impl, renderer, sink);
                if (st != MDF_OK) return st;
                ps->quote_padding_pending = list->padding;
            }
        }
        ps->pending_quote_depth = depth + 1;
        consume_quote_prefix(ps);
        return MDF_OK;
    }
    marker = final ? 0 : list_marker_prefix(ps->prefix, ps->prefix_len, i);
    if (indented && (block || impl->in_indent_code || ps->prefix[i] == '>' || (!list->content && !marker))) {
        return start_indented_code(ps, impl, renderer, sink, list);
    }
    /* List markers and hanging text use column offsets in the prefix.
     * Normalize only after literal code has taken its original bytes. */
    if (i < marker_visual_indent && impl->list_stack_len &&
        marker_visual_indent - i <= sizeof(ps->prefix) - ps->prefix_len) {
        memmove(ps->prefix + marker_visual_indent, ps->prefix + i, ps->prefix_len - i);
        memset(ps->prefix, ' ', marker_visual_indent);
        if (marker > 0) marker += (int)(marker_visual_indent - i);
        ps->prefix_len += marker_visual_indent - i;
        i = marker_visual_indent;
    }
    /* Plain hanging text continues the item. In an explicit quote a
     * heading owns its line, while the list still owns its numbering. */
    hashes = final || indented || (!depth && list->content) ? 0 : heading_prefix(ps->prefix, ps->prefix_len, i);
    opens_fence = final || indented ? 0 : fence_prefix(ps->prefix + i, ps->prefix_len - i, impl->deck_slide);
    /* After a blank quoted item the hanging indent belongs to text,
     * but a new list marker supplies its own. Keep the prefix together
     * until the marker probe has settled that choice. */
    if (opens_fence < 0 || (marker < 0 && ps->pending_quote_depth && block && list->content)) return MDF_OK;
    /* Only a new quote has the same owner for both interpretations.
     * In a continuing quote, prose can inherit an item that a block
     * would leave. Keep that choice open until the line resolves. */
    if (opens_fence && ps->mode != 7 &&
        (!ps->pending_quote_depth || (impl->list_boundary && depth <= impl->prev_quote_depth)))
        return probe_fence(ps, impl, i);
    /* Source depth and indentation determine ownership. A marker
     * resolves its own level in start_list_item. Only unindented
     * prose can inherit a deeper quote as a lazy continuation. */
    leaves_quote = i && !marker && !hashes && !opens_fence && current_list(impl)->quote_depth > depth;
    if (leaves_quote) impl->prev_quote_depth = 0;
    if (!leaves_quote && hashes <= 0 && !opens_fence && (!block || marker)) {
        list = current_list(impl);
    } else if (list->content) {
        enter_list_block(impl, renderer, list);
    } else {
        st = end_block_lists(impl, ps, renderer, sink);
        if (st != MDF_OK) return st;
    }
    if (ps->pending_quote_depth) {
        if (impl->list_boundary && !opens_fence) {
            if (marker < 0 || hashes < 0) return MDF_OK;
            if (!marker && !hashes)
                return flush_quoted_item_text(ps, impl, renderer, sink);
            st = flush_pending_list_item_end(impl, renderer, sink);
            if (st != MDF_OK) return st;
        }
        if (impl->prev_quote_line_text && marker) {
            if (marker < 0) return MDF_OK;
            st = render_emit(renderer, sink, MDF_TOKEN_PARAGRAPH_END, NULL, 0, 0);
            if (st != MDF_OK) return st;
            impl->prev_quote_line_text = 0;
        }
        st = flush_pending_quote_prefix(ps, impl, renderer, sink);
        if (st != MDF_OK) return st;
    }
    /* An explicit quote or a list continuation owns its literal
     * markers. Only a block-level rule can interrupt a lazy quote.
     * Count the whole retained run, including a possible first bullet. */
    if (!final && !ps->quote_depth && marker_visual_indent < 4 &&
        !(impl->deck_slide && impl->prev_quote_depth) &&
        (c == '-' || c == '*' || c == '_') && c == ps->prefix[i] &&
        !list_container(impl, 0, marker_visual_indent)->content) {
        ps->thematic_count = ps->prefix_len - i;
        return MDF_OK;
    }
    /* Only plain text inherits a lazy quote. A fence needs the previous
     * depth until finish_block_paragraph closes that block. */
    if (impl->prev_quote_depth && !ps->quote_depth && (!i || i < list->content)) {
        if (marker < 0 || hashes < 0) return MDF_OK;
        if (marker || hashes) {
            impl->prev_quote_depth = 0;
            impl->prev_quote_line_text = 0;
        } else if (!opens_fence && !i) {
            if (impl->list_boundary && current_list(impl)->quote_depth == impl->prev_quote_depth)
                return flush_quoted_item_text(ps, impl, renderer, sink);
            st = emit_quote_prefix_depth_level(ps, renderer, sink, impl->prev_quote_depth, 0);
            if (st != MDF_OK) return st;
        }
    }
    if (marker < 0 && list->content &&
        (i >= 4 || i >= list->content)) return MDF_OK;
    if (opens_fence) return ps->mode == 7 ? MDF_OK : probe_fence(ps, impl, i);
    if (!marker && !hashes && list->content &&
        (i >= list->content || (impl->list_boundary == LIST_HARD_BREAK && !ps->quote_depth))) {
        size_t padding;

        i = continuation_indent(impl, list, i);
        /* Excess source indentation is literal. Drop optional alignment
         * before it can displace the first content column. */
        padding = fitting_padding(renderer, 0, list->padding + marker_visual_indent - i) ? list->padding : 0;
        if ((impl->list_boundary == LIST_BLOCK_BREAK || impl->list_boundary == LIST_HARD_BREAK) &&
            i != padding) {
            st = emit_space_prefix(renderer, sink, padding);
            if (st != MDF_OK) return st;
            memmove(ps->prefix, ps->prefix + i, ps->prefix_len - i);
            ps->prefix_len -= i;
        }
        ps->decided = 1;
        ps->pending_soft_space = impl->list_boundary == LIST_SOFT_BREAK;
        return flush_prefix(ps, renderer, sink);
    }
    if (hashes < 0) return MDF_OK;
    if (hashes) {
        ps->prefix_len = 0;
        ps->decided = 1;
        ps->mode = 1;
        ps->heading_level = hashes;
        return render_emit(renderer, sink, MDF_TOKEN_HEADING_START, NULL, 0, hashes);
    }
    if (marker > 0) return start_list_item(ps, impl, renderer, sink, i, (size_t)marker);
    if (marker < 0) return MDF_OK;
    ps->decided = 1;
    if (impl->list_boundary == LIST_SOFT_BREAK) {
        ps->pending_soft_space = 1;
    } else if (impl->list_boundary != LIST_HARD_BREAK) {
        st = end_block_lists(impl, ps, renderer, sink);
        if (st != MDF_OK) return st;
    }
    if (i > 0 && i < 4 &&
        !current_list(impl)->content &&
        impl->prev_quote_depth == 0 &&
        ps->pending_quote_depth == 0 &&
        ps->quote_depth == 0) {
        memmove(ps->prefix, ps->prefix + i, ps->prefix_len - i);
        ps->prefix_len -= i;
    }
    st = flush_prefix(ps, renderer, sink);
    return st;
}

/* A backtick after the opening run rules out a fence immediately.
 * The inline parser owns the run and its payload from that byte on.
 * No part of this candidate has reached the sink. */
static mdf_status reject_fence(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_status st;

    if (ps->fence_info_overflow) {
        strcpy(impl->error, "inline code exceeds the 1 MiB retention limit");
        return MDF_ERROR_PARSE;
    }
    ps->mode = ps->list_marker_len ? 4 : 0;
    if (ps->list_marker_len) st = flush_prefix(ps, renderer, sink);
    else if (ps->quote_depth && impl->list_boundary) st = flush_quoted_item_text(ps, impl, renderer, sink);
    else st = resolve_prefix(ps, impl, renderer, sink, 1);
    if (st != MDF_OK) return st;
    /* The prefix already supplies the first three backticks. */
    impl->fence_ticks -= 3;
    while (impl->fence_ticks) {
        size_t ticks;

        ticks = impl->fence_ticks < 3 ? impl->fence_ticks : 3;
        st = render_emit(renderer, sink, MDF_TOKEN_TEXT, "```", ticks, 0);
        if (st != MDF_OK) return st;
        impl->fence_ticks -= ticks;
    }
    st = render_emit(renderer, sink, MDF_TOKEN_TEXT, impl->fence_buf, impl->fence_len, 0);
    release_fence_buffer(impl);
    if (st != MDF_OK) return st;
    return render_emit(renderer, sink, MDF_TOKEN_TEXT, "`", 1, 0);
}

static mdf_status feed_decided(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, char c)
{
    mdf_status st;

    if (c == '\r') {
        return MDF_OK;
    }
    if (ps->mode == 7) {
        if (c == '\n') return end_line(ps, impl, renderer, sink, 1);
        if (!impl->fence_len && !ps->fence_info_overflow && c == impl->fence_marker) {
            impl->fence_ticks++;
        } else if (impl->fence_marker == '`' && c == '`') {
            return reject_fence(ps, impl, renderer, sink);
        } else if (!ps->fence_info_overflow) {
            /* Beyond the syntax limit only an ordinary code block
             * remains possible. A later backtick reports overflow. */
            if (impl->fence_len == MDF_ANSI_SYNTAX_MAX_BYTES) {
                ps->fence_info_overflow = 1;
                release_fence_buffer(impl);
            } else if (fence_append(impl, &c, 1) != 0) return MDF_ERROR_NOMEM;
        }
        return MDF_OK;
    }
    if (ps->mode == 8) {
        if (c == '\n') {
            if (fence_append(impl, "\n", 1) != 0) {
                return MDF_ERROR_NOMEM;
            }
            parse_reset_line(ps, impl);
            return MDF_OK;
        }
        if (fence_append(impl, &c, 1) != 0) {
            return MDF_ERROR_NOMEM;
        }
        return MDF_OK;
    }
    if (c == '\n') {
        return end_line(ps, impl, renderer, sink, 1);
    }
    if (ps->mode == 6) {
        return MDF_OK;
    }
    if (ps->list_prefix) return feed_list_prefix(ps, impl, renderer, sink, c);
    if (impl->in_code_block || ps->mode == 3) {
        return render_emit(renderer, sink, MDF_TOKEN_CODE_TEXT, &c, 1, 0);
    }
    if (c == ' ' || c == '\t') return feed_separator(ps, renderer, sink, c);
    if (ps->immediate_spaces_len) {
        st = flush_immediate_spaces(ps, renderer, sink);
        if (st != MDF_OK) return st;
    }
    ps->trailing_spaces = 0;
    return render_emit(renderer, sink, MDF_TOKEN_TEXT, &c, 1, 0);
}

static mdf_status feed_parse_bytes(parse_state *ps, mdf_parser_impl *impl, mdf_renderer *renderer, mdf_sink *sink, const char *buf, size_t n)
{
    size_t i;
    mdf_status st;

    for (i = 0; i < n; i++) {
        if (!ps->decided) {
            st = decide_prefix(ps, impl, renderer, sink, buf[i]);
        } else {
            st = feed_decided(ps, impl, renderer, sink, buf[i]);
        }
        if (st != MDF_OK) {
            return st;
        }
    }
    return MDF_OK;
}

typedef struct parser_stream_state {
    parse_state parse;
    frontmatter_filter frontmatter;
    table_filter tables;
} parser_stream_state;

static parser_stream_state *parser_stream_state_get(mdf_parser *self, int create)
{
    mdf_parser_impl *impl;
    parser_stream_state *state;

    impl = (mdf_parser_impl *)self->impl;
    state = (parser_stream_state *)impl->stream_state;
    if (state != NULL || !create) {
        return state;
    }
    state = (parser_stream_state *)mdf_alloc(&impl->allocator, sizeof(*state));
    if (state == NULL) {
        mdf_parser_set_error(self, "out of memory");
        return NULL;
    }
    memset(state, 0, sizeof(*state));
    state->frontmatter.allocator = &impl->allocator;
    table_filter_init(&state->tables, &impl->allocator);
    impl->stream_state = state;
    return state;
}

void mdf_parser_release_stream(mdf_parser *self)
{
    mdf_parser_impl *impl;
    parser_stream_state *state;

    if (self == NULL || self->impl == NULL) {
        return;
    }
    impl = (mdf_parser_impl *)self->impl;
    state = (parser_stream_state *)impl->stream_state;
    if (state != NULL) {
        table_filter_destroy(&state->tables);
        mdf_free_mem(state->frontmatter.allocator,
                     state->frontmatter.probe,
                     state->frontmatter.cap);
        mdf_free_mem(&impl->allocator, state, sizeof(*state));
        impl->stream_state = NULL;
    }
    release_fence_buffer(impl);
    close_fence_tail(impl);
    memset(&impl->plain_input, 0, sizeof(impl->plain_input));
    memset(impl->error, 0,
           offsetof(mdf_parser_impl, stream_state) - offsetof(mdf_parser_impl, error));
}

static mdf_status finish_frontmatter(mdf_parser *self, parser_stream_state *state,
                                      mdf_renderer *renderer, mdf_sink *sink)
{
    const char *filtered;
    size_t len;
    int decided;

    if (state->frontmatter.passthrough || !state->frontmatter.len) return MDF_OK;
    if (frontmatter_decide(&state->frontmatter, 1, &filtered, &len, &decided) != 0) {
        mdf_parser_set_error(self, "frontmatter filter failed");
        return MDF_ERROR_PARSE;
    }
    if (!decided || !len) return MDF_OK;
    return table_filter_feed(&state->tables, &state->parse, (mdf_parser_impl *)self->impl,
                             renderer, sink, filtered, len);
}

/* The private slide receiver gets a complete source line. A thematic
 * break cannot be part of an unfinished metadata or table header.
 * Resolve those in source order before consulting the block owner. */
static mdf_status deck_check_break(mdf_parser *self, parser_stream_state *state, mdf_renderer *renderer,
                                   mdf_sink *sink, const char *line, size_t len)
{
    mdf_parser_impl *impl;
    mdf_status st;
    size_t i;
    size_t indent;
    size_t count;
    char marker;

    if (len && line[len - 1] == '\n') len--;
    if (len && line[len - 1] == '\r') len--;
    indent = 0;
    while (indent < len && indent < 4 && line[indent] == ' ') indent++;
    if (indent >= 4 || indent == len) return MDF_OK;
    marker = line[indent];
    if (marker != '-' && marker != '*' && marker != '_') return MDF_OK;
    count = 0;
    for (i = indent; i < len; i++) {
        if (line[i] == marker) count++;
        else if (line[i] != ' ' && line[i] != '\t') return MDF_OK;
    }
    if (count < 3) return MDF_OK;
    impl = (mdf_parser_impl *)self->impl;
    st = finish_frontmatter(self, state, renderer, sink);
    if (st != MDF_OK) return st;
    if (state->tables.state == 2) {
        st = table_filter_end(&state->tables, &state->parse, impl, renderer, sink, 1);
        if (st != MDF_OK) return st;
    }
    if (!impl->in_code_block && !impl->in_chart_block &&
        (!impl->prev_quote_depth || impl->pending_quote_blank_depth || impl->in_indent_code) &&
        !list_container(impl, 0, indent)->content) impl->deck_slide = MDF_SLIDE_END;
    return MDF_OK;
}

static mdf_status mdf_parser_feed_unfiltered(mdf_parser *self,
                           mdf_renderer *renderer,
                           mdf_sink *sink,
                           const char *data,
                           size_t len)
{
    mdf_parser_impl *impl;
    parser_stream_state *state;
    const char *filtered;
    size_t filtered_len;
    size_t probe_len;
    int decided;
    mdf_status st;

    if (self == NULL || self->impl == NULL || renderer == NULL || sink == NULL || sink->write == NULL ||
        (data == NULL && len != 0)) {
        mdf_parser_set_error(self, "feed requires parser, renderer, sink, and data");
        return MDF_ERROR_INVALID;
    }
    impl = (mdf_parser_impl *)self->impl;
    state = parser_stream_state_get(self, 1);
    if (state == NULL) {
        return MDF_ERROR_NOMEM;
    }
    if (len == 0) {
        return MDF_OK;
    }
    if (impl->deck_slide) {
        st = deck_check_break(self, state, renderer, sink, data, len);
        if (st != MDF_OK || impl->deck_slide == MDF_SLIDE_END) return st;
    }
    if (state->frontmatter.passthrough ||
        (!state->frontmatter.len && !frontmatter_opening_prefix_possible(data, 1))) {
        state->frontmatter.passthrough = 1;
        st = table_filter_feed(&state->tables, &state->parse, impl, renderer, sink, data, len);
        goto done;
    }
    if (len > MDF_MAX_FRONTMATTER_PROBE - state->frontmatter.len) {
        probe_len = MDF_MAX_FRONTMATTER_PROBE - state->frontmatter.len;
        if (probe_len > 0 && fm_append(&state->frontmatter, data, probe_len) != 0) {
            mdf_parser_set_error(self, "out of memory");
            return MDF_ERROR_NOMEM;
        }
        if (frontmatter_decide(&state->frontmatter, 0, &filtered, &filtered_len, &decided) != 0) {
            mdf_parser_set_error(self, "frontmatter filter failed");
            return MDF_ERROR_PARSE;
        }
        if (!decided) {
            filtered = state->frontmatter.probe;
            filtered_len = state->frontmatter.len;
            state->frontmatter.passthrough = 1;
        }
        if (filtered_len > 0) {
            st = table_filter_feed(&state->tables, &state->parse, impl, renderer, sink, filtered, filtered_len);
            if (st != MDF_OK) {
                goto done;
            }
        }
        st = table_filter_feed(&state->tables, &state->parse, impl, renderer, sink,
                               data + probe_len, len - probe_len);
        goto done;
    }
    if (fm_append(&state->frontmatter, data, len) != 0) {
        mdf_parser_set_error(self, "out of memory");
        return MDF_ERROR_NOMEM;
    }
    if (frontmatter_decide(&state->frontmatter, 0, &filtered, &filtered_len, &decided) != 0) {
        mdf_parser_set_error(self, "frontmatter filter failed");
        return MDF_ERROR_PARSE;
    }
    if (!decided || filtered_len == 0) {
        return MDF_OK;
    }
    st = table_filter_feed(&state->tables, &state->parse, impl, renderer, sink, filtered, filtered_len);
done:
    if (st == MDF_ERROR_NOMEM &&
        (impl->retention_limit_exceeded || state->tables.retention_limit_exceeded)) {
        mdf_parser_set_error(self, "pending row or construct exceeds the 65536-byte retention limit");
        return MDF_ERROR_PARSE;
    }
    return st;
}

typedef struct plain_parser_input {
    mdf_parser *parser;
    mdf_renderer *renderer;
    mdf_sink *sink;
} plain_parser_input;

static mdf_status plain_parser_consume(void *userdata, const char *data, size_t len)
{
    plain_parser_input *input;
    input = (plain_parser_input *)userdata;
    return mdf_parser_feed_unfiltered(input->parser, input->renderer, input->sink, data, len);
}

mdf_status mdf_parser_feed(mdf_parser *self, mdf_renderer *renderer, mdf_sink *sink,
                           const char *data, size_t len)
{
    plain_parser_input input;
    mdf_impl *render_impl;
    mdf_parser_impl *impl;

    if (self == NULL || self->impl == NULL || renderer == NULL || !mdf_renderer_is_builtin(renderer) ||
        sink == NULL || sink->write == NULL || (data == NULL && len != 0)) {
        return mdf_parser_feed_unfiltered(self, renderer, sink, data, len);
    }
    render_impl = (mdf_impl *)renderer->impl;
    if (render_impl->format != MDF_FORMAT_ANSI || render_impl->opts.ansi_mode != MDF_ANSI_OFF) {
        return mdf_parser_feed_unfiltered(self, renderer, sink, data, len);
    }
    impl = (mdf_parser_impl *)self->impl;
    input.parser = self;
    input.renderer = renderer;
    input.sink = sink;
    return mdf_plain_filter_feed(&impl->plain_input, data, len, plain_parser_consume, &input);
}

mdf_status mdf_parser_flush(mdf_parser *self, mdf_renderer *renderer, mdf_sink *sink)
{
    if (self == NULL || self->impl == NULL || renderer == NULL || sink == NULL || sink->write == NULL) {
        mdf_parser_set_error(self, "flush requires parser, renderer, and sink");
        return MDF_ERROR_INVALID;
    }
    /* Feed and parser tokens are the only places that can make a rendering
     * decision.  A transport flush must never manufacture a boundary, resolve
     * syntax, or turn retained input into output.  The synchronous sink has no
     * second output queue to drain, so there is deliberately nothing to do. */
    return MDF_OK;
}

mdf_status mdf_parser_finish_document(mdf_parser *self, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_parser_impl *impl;
    parser_stream_state *state;
    mdf_status st;

    if (self == NULL || self->impl == NULL || renderer == NULL || sink == NULL || sink->write == NULL) {
        mdf_parser_set_error(self, "finish_document requires parser, renderer, and sink");
        return MDF_ERROR_INVALID;
    }
    impl = (mdf_parser_impl *)self->impl;
    {
        plain_parser_input input;
        input.parser = self;
        input.renderer = renderer;
        input.sink = sink;
        st = mdf_plain_filter_finish(&impl->plain_input, plain_parser_consume, &input);
        if (st != MDF_OK) return st;
    }
    state = parser_stream_state_get(self, 1);
    if (state == NULL) {
        return MDF_ERROR_NOMEM;
    }
    st = finish_frontmatter(self, state, renderer, sink);
    if (st == MDF_OK) st = table_filter_finish(&state->tables, &state->parse, impl, renderer, sink);
    if (st != MDF_OK) {
        if (st == MDF_ERROR_NOMEM &&
            (impl->retention_limit_exceeded || state->tables.retention_limit_exceeded)) {
            mdf_parser_set_error(self, "pending row or construct exceeds the 65536-byte retention limit");
            return MDF_ERROR_PARSE;
        }
        return st;
    }
    if (state->parse.prefix_len || state->parse.fence_quotes || state->parse.decided) {
        st = end_line(&state->parse, impl, renderer, sink, 0);
        if (st != MDF_OK) {
            if (st == MDF_ERROR_NOMEM &&
                (impl->retention_limit_exceeded || state->tables.retention_limit_exceeded)) {
                mdf_parser_set_error(self, "pending row or construct exceeds the 65536-byte retention limit");
                return MDF_ERROR_PARSE;
            }
            return st;
        }
    }
    st = flush_pending_quote_blank(&state->parse, impl, renderer, sink, -1);
    if (st != MDF_OK) return st;
    st = flush_pending_list_item_end(impl, renderer, sink);
    if (st != MDF_OK) return st;
    if (impl->in_chart_block) {
        int kind;

        kind = impl->chart_kind;
        impl->in_chart_block = 0;
        impl->chart_kind = 0;
        st = emit_chart_block(&state->parse, impl, renderer, sink, kind);
        if (st != MDF_OK) return st;
    }
    st = render_emit(renderer, sink, MDF_TOKEN_DOCUMENT_END, NULL, 0, 0);
    if (st != MDF_OK) return st;
    st = mdf_renderer_is_builtin(renderer) ?
             mdf_renderer_finish_internal(renderer, sink) : renderer->finish(renderer);
    if (st == MDF_OK) {
        mdf_parser_release_stream(self);
    }
    return st;
}

mdf_status mdf_parse_stream(mdf_parser *self, mdf_source *source, mdf_renderer *renderer, mdf_sink *sink)
{
    mdf_impl *renderer_impl;
    mdf_sink *previous_sink;
    mdf_sink_callback_guard sink_guard;
    mdf_sink guarded_sink;
    mdf_sink *output_sink;
    char buf[4096];
    size_t n;
    int err;
    int owns_render_active;
    mdf_status st;

    if (self == NULL || self->impl == NULL || source == NULL || source->read == NULL || renderer == NULL || sink == NULL) {
        mdf_parser_set_error(self, "parse requires parser, source, renderer, and sink");
        return MDF_ERROR_INVALID;
    }
    /* Parser entry remains an explicit-sink API.  A standard receiver borrows
     * this call's sink only while parsing; it must not retain a potentially
     * stack-owned sink record after parser->parse returns. */
    renderer_impl = (mdf_impl *)renderer->impl;
    previous_sink = NULL;
    output_sink = sink;
    owns_render_active = 0;
    if (renderer_impl != NULL) {
        if (renderer_impl->render_active && renderer_impl->render_parser != self) {
            mdf_set_error(renderer, "parse cannot interrupt an active render operation");
            mdf_parser_set_error(self, "parse cannot interrupt an active render operation");
            return MDF_ERROR_INVALID;
        }
        if (!renderer_impl->render_active) {
            renderer_impl->render_active = 1;
            renderer_impl->render_parser = self;
            owns_render_active = 1;
        }
        if (renderer_impl->active_sink != sink) {
            mdf_sink_callback_guard_init(&sink_guard, renderer_impl, sink, &guarded_sink);
            output_sink = &guarded_sink;
        }
        previous_sink = renderer_impl->active_sink;
        renderer_impl->active_sink = output_sink;
    }
    err = 0;
    for (;;) {
        n = source->read(source->userdata, buf, sizeof(buf), &err);
        if (err != 0) {
            mdf_parser_set_error(self, "source read failed");
            st = MDF_ERROR_IO;
            goto done;
        }
        if (n == 0) {
            break;
        }
        st = mdf_parser_feed(self, renderer, output_sink, buf, n);
        if (st != MDF_OK) {
            goto done;
        }
    }
    st = mdf_parser_finish_document(self, renderer, output_sink);

done:
    if (renderer_impl != NULL) {
        renderer_impl->active_sink = previous_sink;
        if (owns_render_active) {
            renderer_impl->render_parser = NULL;
            renderer_impl->render_active = 0;
        }
    }
    return st;
}
