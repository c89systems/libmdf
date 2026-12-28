#include "render_internal.h"
#include "unicode_classify.h"

#include <float.h>
#include <limits.h>
#include <math.h>

#define ANSI_LINK_LABEL_MAX_NESTING 16
#define ANSI_LINK_LABEL_MAX_FAILED_CODE_SPANS 16

enum { ANSI_URL_HOST = 1, ANSI_URL_TEXT };
enum { ANSI_INLINE_URL_ENTITY = 14 };
enum { ANSI_EMPH_LEFT_TEXT, ANSI_EMPH_LEFT_PUNCT, ANSI_EMPH_LEFT_SPACE, ANSI_EMPH_LEFT_ALNUM };

enum ansi_punct_state {
    ANSI_PUNCT_NONE,
    ANSI_PUNCT_QUOTE_ASCII,
    ANSI_PUNCT_SCHEME_COLON,
    ANSI_PUNCT_SCHEME_SLASH,
    ANSI_PUNCT_SENTENCE
};

static int ansi_scheme_pending(const mdf_impl *impl)
{
    return impl->ansi_punct_pending == ANSI_PUNCT_SCHEME_COLON ||
           impl->ansi_punct_pending == ANSI_PUNCT_SCHEME_SLASH;
}

static const char *ansi_punct_prefix(int pending)
{
    switch (pending) {
    case 0xc2: return "\302";
    case 0xe2: return "\342";
    case 0xe280: return "\342\200";
    default: return NULL;
    }
}

static int ansi_source_byte(mdf_impl *impl, mdf_text_view text, size_t offset)
{
    if (offset < text.parts[0].len && text.parts[0].data != NULL)
        return (unsigned char)text.parts[0].data[text.parts[0].offset + offset];
    return mdf_text_byte(impl, text, offset);
}

static size_t ansi_source_decode(mdf_impl *impl, mdf_text_view text, size_t offset, unsigned long *cp)
{
    if (text.parts[1].len == 0 && text.parts[0].data != NULL && offset < text.len)
        return utf8_decode_codepoint(text.parts[0].data + text.parts[0].offset + offset, text.len - offset, cp);
    return mdf_text_decode(impl, text, offset, cp);
}

static size_t ansi_word_limit(const mdf_impl *impl);

int ansi_inline_append(mdf_impl *impl, char **buf, size_t *len, size_t *cap, const char *src, size_t n)
{
    char *next;
    size_t new_cap;
    size_t need;

    if (buf == &impl->word.data) {
        if (impl->inline_emph_pending && !impl->inline_emph_after_word)
            return mdf_word_append_after(impl, &impl->word,
                                         impl->emph_word.truncated ? ansi_word_limit(impl) : impl->emph_word.len, src, n);
        return mdf_word_append(impl, &impl->word, src, n);
    }
    if (buf == &impl->emph_word.data) {
        if (impl->inline_emph_after_word || impl->word.emitted)
            return mdf_word_append_after(impl, &impl->emph_word,
                                         impl->word.truncated ? ansi_word_limit(impl) : impl->word.emitted + impl->word.len, src, n);
        return mdf_word_append(impl, &impl->emph_word, src, n);
    }
    /* Link labels and destinations share one decision. Inline code and
     * wrapped preformatted lines are independent of the pending word. */
    if (impl->format == MDF_FORMAT_ANSI &&
        (n > MDF_ANSI_SYNTAX_MAX_BYTES - *len ||
         (buf == &impl->inline_url &&
          impl->inline_text_len > MDF_ANSI_SYNTAX_MAX_BYTES - *len - n))) {
        impl->ansi_construct_overflow = 1;
        return -1;
    }
    if (n > ((size_t)-1) - *len - 1) {
        return -1;
    }
    need = *len + n + 1;
    if (need > *cap) {
        new_cap = *cap == 0 ? 64 : *cap;
        while (new_cap < need) {
            new_cap *= 2;
        }
        if (impl->format == MDF_FORMAT_ANSI && new_cap > MDF_ANSI_SYNTAX_MAX_BYTES + 1)
            new_cap = MDF_ANSI_SYNTAX_MAX_BYTES + 1;
        next = (char *)mdf_realloc_mem(&impl->allocator, *buf, *cap, new_cap);
        if (next == NULL) {
            mdf_impl_mark_oom(impl);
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


int ansi_flush_word(mdf_impl *impl, mdf_sink *sink);
static int ansi_flush_pending_final_emph_word(mdf_impl *impl, mdf_sink *sink,
                                              char next, int *consumed);
int ansi_inline_emit_streamed_emphasis_word(mdf_impl *impl, mdf_sink *sink, int closing);
static const char *ansi_inline_emphasis_prefix(mdf_impl *impl, int continuation, char *buf, size_t buf_cap);
static const char *ansi_inline_outer_emphasis_prefix(mdf_impl *impl, int continuation, char *buf, size_t buf_cap);
static int ansi_inline_emit_pending_emphasis(mdf_impl *impl, mdf_sink *sink, size_t reserve_cols);
static int ansi_process_text(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len, int literal_brackets);
static int ansi_inline_flush_unmatched_nested_emphasis(mdf_impl *impl, mdf_sink *sink);
static int ansi_resume_outer_style(mdf_impl *impl, const char *closed_style);
static int ansi_resolve_emph_marker(mdf_impl *impl, mdf_sink *sink, unsigned long next);
static int ansi_resolve_empty_nested_run(mdf_impl *impl, mdf_sink *sink, int boundary);
static int inline_emphasis_punctuation(unsigned long cp);
static int inline_emphasis_boundary(unsigned long cp);
static int ansi_finish_emph_utf8(mdf_impl *impl, mdf_sink *sink);
static void ansi_begin_inline_emphasis(mdf_impl *impl, char delim);
static int ansi_recover_inline_literal(mdf_impl *impl, mdf_sink *sink);
static int ansi_inline_handle_streamed_emphasis_delim(mdf_impl *impl, mdf_sink *sink, int after_item);
enum ansi_url_boundary { ANSI_URL_CONTINUES, ANSI_URL_END, ANSI_URL_ATTACHED_SUFFIX };
static int ansi_resolve_url_delimiter(mdf_impl *impl, mdf_sink *sink, enum ansi_url_boundary boundary);
static int ansi_inline_close_streamed_emphasis(mdf_impl *impl, mdf_sink *sink);
static int ansi_inline_flush_streamed_emphasis_closers(mdf_impl *impl, mdf_sink *sink);
static int ansi_close_nested_emphasis(mdf_impl *impl, mdf_sink *sink, int skip_extra);
static int ansi_close_triple_part(mdf_impl *impl, mdf_sink *sink, int count);
static int ansi_resolve_triple_run(mdf_impl *impl, mdf_sink *sink, unsigned long next);
static int ansi_inline_emit_streamed_emphasis_literal_char(mdf_impl *impl, mdf_sink *sink, char c);
static int ansi_process_escaped_char(mdf_impl *impl, mdf_sink *sink, char c);
static const char *ansi_inline_nested_emphasis_style(mdf_impl *impl, int nested_count, char *buf, size_t buf_cap);
static int autolink_likely(const char *s, size_t len);
static int autolink_is_email(const char *s, size_t len);
static size_t visible_cols(const char *s, size_t len);
static int utf8_continuation_byte(char c);
size_t utf8_decode_codepoint(const char *s, size_t len, unsigned long *cp);
size_t utf8_display_width(unsigned long cp);
static int ansi_emit_newline(mdf_impl *impl, mdf_sink *sink);
int ansi_write_newline(mdf_impl *impl, mdf_sink *sink);
int ansi_ensure_left_margin(mdf_impl *impl, mdf_sink *sink);
static int ansi_write_word_byte(mdf_impl *impl, mdf_sink *sink, char c);
static int ansi_handle_visible_space(mdf_impl *impl, mdf_sink *sink);
int ansi_emit_visible_chunk(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len);
static int ansi_emit_text(mdf_impl *impl, mdf_sink *sink, mdf_text_view text, const char *style, int is_url);
static int ansi_write_direct_text(mdf_impl *impl, mdf_sink *sink, mdf_text_view text);
static int ansi_begin_osc8_link(mdf_impl *impl, mdf_sink *sink, const char *prefix, const char *url, size_t url_len);
static int ansi_emit_buffer_append_osc8_start(mdf_impl *impl, const char *prefix, const char *url, size_t url_len);
static int ansi_close_osc8_link(mdf_impl *impl, mdf_sink *sink);
static int ansi_suspend_osc8_link_for_newline(mdf_impl *impl, mdf_sink *sink);
static int ansi_reopen_osc8_link_if_needed(mdf_impl *impl, mdf_sink *sink);
static int ansi_flush_link_tail(mdf_impl *impl, mdf_sink *sink);
static int ansi_flush_link_word(mdf_impl *impl, mdf_sink *sink, int final);
static int ansi_pending_emit_append(mdf_impl *impl, const char *src, size_t len);
static int ansi_write_code_segment_with_prefix(mdf_impl *impl, mdf_sink *sink, const char *prefix, const char *segment, size_t len, int limit);
static int ansi_write_inline_code_segment_with_prefix(mdf_impl *impl, mdf_sink *sink, const char *prefix, const char *segment, size_t len, int limit);
static int ansi_current_prefix_width(mdf_impl *impl);
static int ansi_current_rendered_prefix_width(mdf_impl *impl);
static int ansi_left_margin_due(const mdf_impl *impl);
static int ansi_continuation_prefix_width(mdf_impl *impl);
static void ansi_update_url_output_state(mdf_impl *impl, const char *src, size_t len);
static int ansi_write_source_code_segment_with_prefix(mdf_impl *impl, mdf_sink *sink, const char *prefix, mdf_text_view source, int limit);

static int ansi_word_is_url_like(const char *s, size_t len);
static int ansi_pending_emit_append(mdf_impl *impl, const char *src, size_t len);
static void ansi_pre_code_reset_line_state(mdf_impl *impl);
static int ansi_pre_code_wrap_prefix_len(mdf_impl *impl);
static int ansi_pre_code_space_starts_wrap_prefix(mdf_impl *impl);
static void ansi_pre_code_note_segment(mdf_impl *impl, const char *segment, size_t len);
static int ansi_pre_code_prepare_segment(mdf_impl *impl, mdf_sink *sink, const char *segment, size_t len, const char **prefix);

static const char *ansi_store_owned_inline_style(mdf_impl *impl, const char *style)
{
    size_t style_len;

    if (style == NULL) {
        impl->ansi_owned_inline_style[0] = '\0';
        return NULL;
    }
    style_len = strlen(style);
    if (style_len >= sizeof(impl->ansi_owned_inline_style)) {
        mdf_impl_mark_oom(impl);
        return NULL;
    }
    memcpy(impl->ansi_owned_inline_style, style, style_len + 1);
    return impl->ansi_owned_inline_style;
}

static size_t ansi_source_columns(mdf_impl *impl, mdf_text_view text)
{
    if (text.parts[1].len == 0 && text.parts[0].data != NULL)
        return visible_cols(text.parts[0].data + text.parts[0].offset, text.len);
    return mdf_text_columns(impl, text);
}

static int ansi_is_quote_char(char c)
{
    return c == '"' || c == '\'';
}

int ansi_wrap_limit(const mdf_impl *impl)
{
    if (impl == NULL || impl->opts.width <= 0) {
        return 0;
    }
    return impl->opts.width;
}

static int ansi_terminal_link_wrap(const mdf_impl *impl)
{
    return impl->format == MDF_FORMAT_ANSI && impl->opts.width > 0 &&
           impl->opts.margin_right == 0 && !impl->opts.osc8 && !impl->table_cell_mode;
}

int ansi_content_limit(mdf_impl *impl)
{
    int limit;
    int prefix;

    limit = ansi_wrap_limit(impl);
    if (limit <= 0) {
        return 0;
    }
    if (impl->opts.margin_left == 0 && impl->opts.margin_right == 0) {
        return limit;
    }
    prefix = ansi_current_prefix_width(impl);
    if (prefix < impl->opts.margin_left) {
        prefix = impl->opts.margin_left;
    }
    if (prefix >= limit) {
        return 1;
    }
    return limit - prefix;
}

/* Measure retained text at the decision boundary. A count of UTF-8 lead
 * bytes misses both wide characters and combining marks. */
static size_t ansi_pending_word_columns(mdf_impl *impl)
{
    return impl->word.non_ascii ? ansi_source_columns(impl, mdf_text_word(&impl->word)) : impl->word.len;
}

static int ansi_word_fits_here(mdf_impl *impl, size_t columns, int separator)
{
    int limit;
    size_t used;

    limit = ansi_wrap_limit(impl);
    if (limit == 0) return 1;
    used = (size_t)impl->ansi_col + (size_t)ansi_left_margin_due(impl) + (size_t)separator;
    return used <= (size_t)limit && columns <= (size_t)limit - used;
}

static int ansi_word_content_limit(mdf_impl *impl)
{
    int limit;
    int prefix;

    limit = ansi_wrap_limit(impl);
    if (limit <= 0) return limit;
    /* Quote, heading and list prefixes occupy columns even with zero
     * margins. Dotted paths use the same content width as ordinary text. */
    prefix = ansi_continuation_prefix_width(impl) + impl->opts.margin_left;
    return prefix < limit ? limit - prefix : 1;
}

static int ansi_word_needs_split(mdf_impl *impl, size_t columns)
{
    /* With both margins zero, preserve a word that fits the terminal
     * on its own even if the prefix causes terminal autowrap. Once a
     * split is necessary every chunk must allow for its prefix. */
    if (!impl->opts.margin_left && !impl->opts.margin_right)
        return impl->opts.width > 0 && columns > (size_t)impl->opts.width;
    return impl->opts.width > 0 && columns > (size_t)ansi_word_content_limit(impl);
}

static int ansi_is_ordered_list_marker(const char *s, size_t len)
{
    size_t i;

    if (len < 2) {
        return 0;
    }
    for (i = 0; i + 1 < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
    }
    return s[len - 1] == '.' || s[len - 1] == ')';
}

static int ansi_source_suffix_trailing_only(mdf_impl *impl, mdf_text_view text)
{
    char c;

    if (text.len == 0) {
        return 0;
    }
    c = ((char)ansi_source_byte(impl, text, 0));
    switch (c) {
    case '.':
    case ',':
        return 1;
    case ':':
    case ';':
    case '!':
    case '?':
    case ')':
    case ']':
    case '}':
        return 1;
    default:
        return 0;
    }
}

static int ansi_emphasis_suffix_trailing_only(const char *s, size_t len)
{
    return ansi_source_suffix_trailing_only(NULL, mdf_text_memory(s, len));
}

static int ansi_attached_punct_char(char c)
{
    return c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?';
}

static int ansi_source_contains_space(mdf_impl *impl, mdf_text_view text)
{
    size_t i;

    for (i = 0; i < text.len; i++) {
        char c;

        c = (char)ansi_source_byte(impl, text, i);
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            return 1;
        }
    }
    return 0;
}


static int ansi_source_has_em_dash_prefix(mdf_impl *impl, mdf_text_view text)
{
    return text.len >= 3 &&
           (unsigned char)((char)ansi_source_byte(impl, text, 0)) == 0xe2 &&
           (unsigned char)((char)ansi_source_byte(impl, text, 1)) == 0x80 &&
           (unsigned char)((char)ansi_source_byte(impl, text, 2)) == 0x94;
}


static int ansi_is_quote_codepoint(unsigned long cp)
{
    return cp == '"' || cp == '\'' ||
           cp == 0x2018 || cp == 0x2019 ||
           cp == 0x201c || cp == 0x201d;
}

static int ansi_word_punctuation(char c)
{
    return c == ',' || c == ';' || c == ':' || c == '!' || c == '?';
}

static int ansi_is_closing_punct_char(char c)
{
    return c == ')' || c == ']' || c == '}';
}

static int ansi_word_is_opening_punct_only(mdf_impl *impl, mdf_word_storage *word)
{
    mdf_text_view text;
    size_t i;

    /* A retained "(" or "{" cannot establish a standalone opener if
     * part of this word has already been emitted or discarded. */
    if (word->emitted || word->truncated || !word->len) return 0;
    text = mdf_text_word(word);
    for (i = 0; i < text.len; i++) {
        switch (((char)ansi_source_byte(impl, text, i))) {
        case '(':
        case '[':
        case '{':
            break;
        default:
            return 0;
        }
    }
    return 1;
}

static int ansi_source_has_break_before_cols(mdf_impl *impl, mdf_text_view text, int limit)
{
    size_t i;
    int cols;
    char c;
    char next;
    char first;

    if (limit <= 0 || !text.len) return 0;
    first = (char)ansi_source_byte(impl, text, 0);
    cols = 0;
    for (i = 0; i < text.len; i++) {
        c = (char)ansi_source_byte(impl, text, i);
        if (utf8_continuation_byte(c)) continue;
        if (++cols > limit) return 0;
        next = i + 1 < text.len ? (char)ansi_source_byte(impl, text, i + 1) : '\0';
        if ((c == '.' && next >= 'A' && next <= 'Z') ||
            (ansi_word_punctuation(c) && !ansi_is_quote_char(next)) ||
            (i > 0 && ((c == '/' && !(i == 1 && first == '/')) ||
                       c == '\\' || c == ':' || c == '?' || c == '&'))) return 1;
    }
    return 0;
}

static int ansi_source_contains_byte(mdf_impl *impl, mdf_text_view text, char want)
{
    size_t i;

    if (text.parts[1].len == 0 && text.parts[0].word != NULL &&
        text.parts[0].offset == 0 && text.len == text.parts[0].word->len) {
        if (want == '<') return text.parts[0].word->has_angle;
        if (want == '?') return text.parts[0].word->has_question;
    }
    for (i = 0; i < text.len; i++) {
        if (((char)ansi_source_byte(impl, text, i)) == want) {
            return 1;
        }
    }
    return 0;
}

static int ansi_word_contains_byte(const char *s, size_t len, char want)
{
    return ansi_source_contains_byte(NULL, mdf_text_memory(s, len), want);
}

static int ansi_word_is_url_like(const char *s, size_t len)
{
    return mdf_word_url_prefix((const unsigned char *)s, len) != 0;
}

static int ansi_word_in_url(const mdf_word_storage *word)
{
    return mdf_word_url_prefix(word->head, word->head_len) != 0;
}

/* Nonbreaking whitespace restarts recognition without splitting layout. */
static int ansi_word_contains_url(const mdf_word_storage *word)
{
    return word->emitted_url || mdf_word_layout_url_prefix(word, word->len);
}

static size_t ansi_piece_url_prefix(mdf_impl *impl, mdf_text_view text)
{
    const mdf_text_piece *piece;
    char head[sizeof(piece->word->head)];
    size_t n;

    piece = &text.parts[0];
    n = piece->len;
    if (n < 2) return 0;
    if (piece->data != NULL)
        return mdf_word_url_prefix((const unsigned char *)piece->data + piece->offset, n);
    /* A wrapped continuation can start on the last byte of a file cache
     * window. Read only the bounded prefix of this same visible slice. */
    if (n > sizeof(head)) n = sizeof(head);
    if (mdf_word_copy(impl, piece->word, piece->offset, head, n) != 0) return 0;
    return mdf_word_url_prefix((const unsigned char *)head, n);
}

static size_t ansi_source_url_prefix(mdf_impl *impl, mdf_text_view text)
{
    const mdf_text_piece *piece;

    piece = &text.parts[0];
    if (piece->word) {
        size_t prefix;

        /* A layout split cannot turn /var/log//application into a URL.
         * Only check a continuation for URL break points if the original
         * word already had a recognized prefix within the visible range. */
        prefix = mdf_word_layout_url_prefix(piece->word, piece->offset + piece->len);
        if (!prefix || !piece->offset) return prefix;
    }
    return ansi_piece_url_prefix(impl, text);
}

static int ansi_source_is_url_like(mdf_impl *impl, mdf_text_view text)
{
    return ansi_source_url_prefix(impl, text) != 0;
}

static int ansi_source_ends_with_open_bracket(mdf_impl *impl, mdf_text_view text)
{
    if (text.len == 0) {
        return 0;
    }
    return ((char)ansi_source_byte(impl, text, text.len - 1)) == '(' || ((char)ansi_source_byte(impl, text, text.len - 1)) == '[' || ((char)ansi_source_byte(impl, text, text.len - 1)) == '{';
}


static int unicode_is_combining(unsigned long cp);

/* Keep trailing marks with their base when measuring a split or emitting
 * a single character. Read only the current word, including across file reads. */
static size_t ansi_source_marked_rune(mdf_impl *impl, mdf_text_view text, size_t offset, unsigned long *cp)
{
    size_t len;

    len = ansi_source_decode(impl, text, offset, cp);
    while (len && offset + len < text.len && ansi_source_byte(impl, text, offset + len) >= 0xcc) {
        size_t adv;
        unsigned long mark;

        adv = ansi_source_decode(impl, text, offset + len, &mark);
        if (!adv || !unicode_is_combining(mark)) break;
        len += adv;
    }
    return len;
}

static size_t ansi_source_rune_split(mdf_impl *impl, mdf_text_view text, int limit)
{
    size_t i;
    int cols;
    size_t split;
    size_t adv;
    unsigned long cp;
    unsigned long next_cp;
    size_t next_adv;
    size_t last_rune_start;
    unsigned long last_rune_cp;

    if (limit <= 0) {
        return 0;
    }
    cols = 0;
    split = 0;
    i = 0;
    last_rune_start = 0;
    last_rune_cp = 0;
    while (i < text.len) {
        adv = ansi_source_marked_rune(impl, text, i, &cp);
        if (adv == 0) {
            break;
        }
        if (cols + (int)utf8_display_width(cp) > limit) {
            /* An oversized base occupies one continuation together with
             * its marks. The next base still needs a fresh fit decision. */
            if (i == 0) return adv;
            break;
        }
        last_rune_start = i;
        last_rune_cp = cp;
        cols += (int)utf8_display_width(cp);
        i += adv;
        split = i;
    }
    if (split < text.len) {
        next_adv = ansi_source_marked_rune(impl, text, split, &next_cp);
        if (last_rune_start > 0 &&
            (ansi_is_quote_codepoint(last_rune_cp) ||
             (next_adv > 0 && split + next_adv == text.len && ansi_is_quote_codepoint(next_cp)))) {
            split = last_rune_start;
        }
    }
    return split;
}

static size_t ansi_rune_split_offset(const char *s, size_t len, int limit)
{
    return ansi_source_rune_split(NULL, mdf_text_memory(s, len), limit);
}

static size_t ansi_source_word_split(mdf_impl *impl, mdf_text_view text, int limit)
{
    size_t i;
    int cols;
    size_t last_break;
    size_t split;
    size_t adv;
    unsigned long cp;
    unsigned long next_cp;
    size_t next_adv;
    size_t last_rune_start;
    unsigned long last_rune_cp;

    if (limit <= 0) {
        return 0;
    }
    /* Hard wrapping only considers separators that fit this row.
     * A later :// can belong to a nested URL in a query. Never scan
     * ahead for it or extend the row past the content limit. */
    cols = 0;
    last_break = 0;
    split = 0;
    i = 0;
    last_rune_start = 0;
    last_rune_cp = 0;
    while (i < text.len) {
        adv = ansi_source_marked_rune(impl, text, i, &cp);
        if (adv == 0) {
            break;
        }
        if (cols + (int)utf8_display_width(cp) > limit) {
            break;
        }
        last_rune_start = i;
        last_rune_cp = cp;
        cols += (int)utf8_display_width(cp);
        i += adv;
        split = i;
        if (cp == '/' || cp == '\\' || cp == ':' || cp == '?' || cp == '&') {
            last_break = i;
        }
    }
    if (last_break > 0) {
        return last_break;
    }
    if (split < text.len) {
        next_adv = ansi_source_marked_rune(impl, text, split, &next_cp);
        if (last_rune_start > 0 &&
            (ansi_is_quote_codepoint(last_rune_cp) ||
             (next_adv > 0 && split + next_adv == text.len && ansi_is_quote_codepoint(next_cp)))) {
            split = last_rune_start;
        }
    }
    return split;
}

static size_t ansi_word_split_offset(const char *s, size_t len, int limit)
{
    return ansi_source_word_split(NULL, mdf_text_memory(s, len), limit);
}

/* An address may start after a separator on an occupied line.
 * Only subsequent chunks have the whole continuation width. */
static int ansi_url_first_chunk_limit(mdf_impl *impl, int limit)
{
    int remaining;

    remaining = impl->opts.width - impl->ansi_col;
    return remaining > 0 && remaining < limit ? remaining : limit;
}

static size_t ansi_url_lead(mdf_text_view text)
{
    const mdf_word_storage *word;
    size_t start;

    word = text.parts[0].word;
    if (!word || word->emitted_url) return 0;
    start = word->previous_url ? word->previous_url_offset : word->head_offset;
    if (start <= text.parts[0].offset || start - text.parts[0].offset >= text.len) return 0;
    return start - text.parts[0].offset;
}

static int ansi_emit_terminal_word(mdf_impl *impl, mdf_sink *sink, mdf_text_view text, const char *style);

static int ansi_write_split_source_full_width(mdf_impl *impl, mdf_sink *sink, mdf_text_view text)
{
    size_t off;
    size_t remaining_cols;
    int url_like;
    int limit;

    limit = ansi_word_content_limit(impl);
    if (limit <= 0) {
        return ansi_write_direct_text(impl, sink, text);
    }
    url_like = ansi_source_is_url_like(impl, text);
    if (url_like && ansi_terminal_link_wrap(impl)) {
        return ansi_emit_terminal_word(impl, sink, text, NULL);
    }
    if (url_like) limit = ansi_url_first_chunk_limit(impl, limit);
    remaining_cols = ansi_source_columns(impl, text);
    off = 0;
    while (off < text.len) {
        size_t split;
        size_t rem_len;

        rem_len = text.len - off;
        if ((int)remaining_cols <= limit) {
            if (url_like) {
                size_t q;

                for (q = off; q < text.len; q++) {
                    if (((char)ansi_source_byte(impl, text, q)) == '?' && q + 1 < text.len) {
                        if (ansi_emit_text(impl, sink, mdf_text_slice(text, off, q - off + 1), NULL, 0) != 0) {
                            return -1;
                        }
                        return ansi_emit_text(impl, sink, mdf_text_slice(text, q + 1, text.len - q - 1), NULL, 0);
                    }
                }
                return ansi_emit_text(impl, sink, mdf_text_slice(text, off, rem_len), NULL, 0);
            }
            return ansi_write_direct_text(impl, sink, mdf_text_slice(text, off, rem_len));
        }
        split = url_like ? ansi_source_word_split(impl, mdf_text_slice(text, off, rem_len), limit) : 0;
        if (split == 0) {
            split = ansi_source_rune_split(impl, mdf_text_slice(text, off, rem_len), limit);
        }
        if (split == 0) {
            if (url_like) {
                return ansi_emit_text(impl, sink, mdf_text_slice(text, off, rem_len), NULL, 0);
            }
            return ansi_write_direct_text(impl, sink, mdf_text_slice(text, off, rem_len));
        }
        if (url_like) {
            if (ansi_emit_text(impl, sink, mdf_text_slice(text, off, split), NULL, 0) != 0) {
                return -1;
            }
            remaining_cols -= ansi_source_columns(impl, mdf_text_slice(text, off, split));
            off += split;
            if (off < text.len) {
                if (ansi_emit_newline(impl, sink) != 0) return -1;
                limit = ansi_word_content_limit(impl);
            }
            continue;
        }
        {
            int saved_flushing_word;

            saved_flushing_word = impl->ansi_flushing_word;
            impl->ansi_flushing_word = 1;
            if (ansi_write_direct_text(impl, sink, mdf_text_slice(text, off, split)) != 0) {
                impl->ansi_flushing_word = saved_flushing_word;
                return -1;
            }
            impl->ansi_flushing_word = saved_flushing_word;
        }
        remaining_cols -= ansi_source_columns(impl, mdf_text_slice(text, off, split));
        off += split;
        if (off < text.len) {
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            limit = ansi_word_content_limit(impl);
        }
    }
    return 0;
}


static int ansi_write_styled_split_source_full_width(mdf_impl *impl, mdf_sink *sink, const char *style, mdf_text_view text)
{
    size_t off;
    int need_style;
    int chunk_cols;
    int limit;
    int url_like;

    url_like = ansi_source_is_url_like(impl, text);
    if (url_like && ansi_terminal_link_wrap(impl)) return ansi_emit_terminal_word(impl, sink, text, style);
    limit = ansi_word_content_limit(impl);
    if (limit <= 0) {
        if (ansi_emit_styled_prefix(impl, sink, style) != 0) return -1;
        return ansi_write_direct_text(impl, sink, text);
    }
    if (url_like) limit = ansi_url_first_chunk_limit(impl, limit);
    off = 0;
    need_style = style != NULL && style[0] != '\0' && MDF_ANSI_STYLED(impl);
    chunk_cols = 0;
    while (off < text.len) {
        unsigned long cp;
        size_t adv;
        int cols;

        adv = ansi_source_marked_rune(impl, text, off, &cp);
        if (adv == 0) {
            break;
        }
        cols = (int)utf8_display_width(cp);
        if (chunk_cols > 0 && chunk_cols + cols > limit) {
            if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            limit = ansi_word_content_limit(impl);
            need_style = style != NULL && style[0] != '\0' && MDF_ANSI_STYLED(impl);
            chunk_cols = 0;
        }
        if (need_style) {
            if (ansi_emit_text(impl, sink, mdf_text_slice(text, off, adv), style, 0) != 0) return -1;
            need_style = 0;
        } else if (ansi_emit_text(impl, sink, mdf_text_slice(text, off, adv), NULL, 0) != 0) {
            return -1;
        }
        chunk_cols += cols;
        off += adv;
    }
    return 0;
}


static int ansi_write_styled_split_source_reset_suffix(mdf_impl *impl, mdf_sink *sink,
                                                       const char *style,
                                                       mdf_text_view text,
                                                       mdf_text_view suffix)
{
    size_t suffix_cols;

    if (ansi_write_styled_split_source_full_width(impl, sink, style, text) != 0) {
        return -1;
    }
    if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) {
        return -1;
    }
    if (suffix.len == 0) {
        return 0;
    }
    suffix_cols = ansi_source_columns(impl, suffix);
    if (impl->opts.width > 0 && impl->ansi_col > 0 &&
        impl->ansi_col + (int)suffix_cols > impl->opts.width) {
        if (ansi_emit_newline(impl, sink) != 0) {
            return -1;
        }
    }
    return ansi_write_split_source_full_width(impl, sink, suffix);
}


static int ansi_write_split_source_preserve_prefix(mdf_impl *impl, mdf_sink *sink, mdf_text_view text)
{
    size_t split;
    size_t rem_len;
    int limit;

    limit = ansi_word_content_limit(impl);
    if (limit <= 0) {
        return ansi_write_direct_text(impl, sink, text);
    }
    rem_len = text.len;
    if (!ansi_word_needs_split(impl, ansi_source_columns(impl, text))) {
        size_t q;

        for (q = 0; q < text.len; q++) {
            if (((char)ansi_source_byte(impl, text, q)) == '?' && q + 1 < text.len) {
                if (ansi_emit_text(impl, sink, mdf_text_slice(text, 0, q + 1), NULL, 0) != 0) {
                    return -1;
                }
                return ansi_emit_text(impl, sink, mdf_text_slice(text, q + 1, text.len - q - 1), NULL, 0);
            }
        }
        return ansi_emit_text(impl, sink, mdf_text_slice(text, 0, rem_len), NULL, 0);
    }
    split = ansi_source_rune_split(impl, mdf_text_slice(text, 0, rem_len), limit);
    if (split == 0) {
        return ansi_emit_text(impl, sink, mdf_text_slice(text, 0, rem_len), NULL, 0);
    }
    {
        int saved_flushing_word;

        saved_flushing_word = impl->ansi_flushing_word;
        impl->ansi_flushing_word = 1;
        if (ansi_write_direct_text(impl, sink, mdf_text_slice(text, 0, split)) != 0) {
            impl->ansi_flushing_word = saved_flushing_word;
            return -1;
        }
        impl->ansi_flushing_word = saved_flushing_word;
    }
    if (split < text.len) {
        if (ansi_emit_newline(impl, sink) != 0) return -1;
        return ansi_write_split_source_full_width(impl, sink, mdf_text_slice(text, split, text.len - split));
    }
    return 0;
}


typedef enum ansi_sim_kind {
    ANSI_SIM_TEXT = 0,
    ANSI_SIM_URL = 1,
    ANSI_SIM_STRUCT = 2,
    ANSI_SIM_CODE = 3,
    /* A parenthesis which belongs to the following inline word. */
    ANSI_SIM_PREFIX = 4
} ansi_sim_kind;

#define ANSI_SIM_KIND_MASK 0xffu
#define ANSI_SIM_STYLE_LINK 0x100u
#define ANSI_SIM_STYLE_RESET 0x200u

typedef struct ansi_link_label_style {
    const struct ansi_link_label_style *parent;
    const char *style;
} ansi_link_label_style;

typedef struct ansi_sim_style {
    const char *flat;
    const ansi_link_label_style *link_label;
    int reset_styles;
} ansi_sim_style;

static const ansi_sim_style ansi_sim_empty_style = { "", NULL, 0 };

static int ansi_link_label_append_styles(mdf_impl *impl, const ansi_link_label_style *style)
{
    if (style == NULL) return 0;
    if (ansi_link_label_append_styles(impl, style->parent) != 0 ||
        (style->style != NULL && mdf_emit_buffer_append_cstr(impl, style->style) != 0)) {
        return -1;
    }
    return 0;
}

static ansi_sim_style ansi_sim_style_flat(const char *style)
{
    ansi_sim_style result;

    result.flat = style == NULL ? "" : style;
    result.link_label = NULL;
    result.reset_styles = 0;
    return result;
}

static int ansi_sim_style_is_empty(const ansi_sim_style *style)
{
    return style->link_label == NULL && (style->flat == NULL || style->flat[0] == '\0');
}

static int ansi_sim_style_equal(const ansi_sim_style *left, const ansi_sim_style *right)
{
    if (left->link_label != NULL || right->link_label != NULL) {
        return left->link_label == right->link_label &&
               left->reset_styles == right->reset_styles;
    }
    return strcmp(left->flat == NULL ? "" : left->flat,
                  right->flat == NULL ? "" : right->flat) == 0;
}

static int ansi_sim_style_has_underline(const ansi_sim_style *style)
{
    const ansi_link_label_style *link_style;

    if (style->link_label == NULL) {
        return style->flat != NULL && strstr(style->flat, "\033[4m") != NULL;
    }
    for (link_style = style->link_label; link_style != NULL; link_style = link_style->parent) {
        if (link_style->style != NULL && strstr(link_style->style, "\033[4m") != NULL) {
            return 1;
        }
    }
    return 0;
}

static int ansi_sim_style_append(mdf_impl *impl, const ansi_sim_style *style)
{
    if (style->link_label != NULL) {
        if ((style->reset_styles && mdf_emit_buffer_append_cstr(impl, "\033[0m") != 0) ||
            ansi_link_label_append_styles(impl, style->link_label) != 0) {
            return -1;
        }
        return 0;
    }
    return style->flat == NULL || style->flat[0] == '\0' ? 0 :
           mdf_emit_buffer_append_cstr(impl, style->flat);
}

static int ansi_sim_style_emit(mdf_impl *impl, mdf_sink *sink, const ansi_sim_style *style)
{
    if (ansi_sim_style_is_empty(style)) {
        return 0;
    }
    if (style->link_label == NULL) {
        return mdf_emit_cstr(impl, sink, style->flat);
    }
    if (mdf_emit_buffer_reset(impl) != 0 ||
        ansi_sim_style_append(impl, style) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    return mdf_emit_buffer_commit(impl, sink);
}

static int ansi_append_text(mdf_impl *impl, mdf_text_view text);
static void ansi_update_visible_source_state(mdf_impl *impl, mdf_text_view text);
static void ansi_update_source_output_state(mdf_impl *impl, mdf_text_view text, int terminal_wrap);

static int ansi_sim_emit_styled_source_chunk(mdf_impl *impl, mdf_sink *sink,
                                               const ansi_sim_style *style,
                                               mdf_text_view text)
{
    int reset_styles;

    if (style->link_label == NULL) {
        return ansi_emit_text(impl, sink, text, style->flat, 0);
    }
    if (text.len > 0 && ansi_source_byte(impl, text, 0) != '\n' && ansi_ensure_left_margin(impl, sink) != 0) {
        return -1;
    }
    if (text.len > 0 && ansi_source_byte(impl, text, 0) != '\n' && ansi_reopen_osc8_link_if_needed(impl, sink) != 0) {
        return -1;
    }
    reset_styles = (impl->ansi_pending_style_reset || impl->quote_text_open) &&
                   MDF_ANSI_STYLED(impl);
    if (mdf_emit_buffer_reset(impl) != 0 ||
        (reset_styles && mdf_emit_buffer_append_cstr(impl, "\033[0m") != 0) ||
        ansi_sim_style_append(impl, style) != 0 ||
        ansi_append_text(impl, text) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    impl->heading_style_pending_prefix = 0;
    impl->ansi_pending_style_reset = 0;
    impl->ansi_pending_attached_style = NULL;
    impl->quote_text_open = 0;
    ansi_update_visible_source_state(impl, text);
    return 0;
}

static int ansi_sim_emit_styled_visible_chunk(mdf_impl *impl, mdf_sink *sink,
                                               const ansi_sim_style *style,
                                               const char *src, size_t len)
{
    return ansi_sim_emit_styled_source_chunk(impl, sink, style, mdf_text_memory(src, len));
}

typedef struct ansi_sim_input {
    const char *text;
    size_t len;
    ansi_sim_style style;
    ansi_sim_kind kind;
} ansi_sim_input;


typedef struct ansi_sim_atom {
    size_t off;
    size_t len;
    /* Keep this workspace record compact: the HTML bridge reuses it across renders. */
    const char *style;
    unsigned int kind;
} ansi_sim_atom;

static unsigned int ansi_sim_atom_kind(const ansi_sim_atom *atom)
{
    return atom->kind & ANSI_SIM_KIND_MASK;
}

static ansi_sim_style ansi_sim_atom_style(const ansi_sim_atom *atom)
{
    ansi_sim_style style;

    style = ansi_sim_empty_style;
    if ((atom->kind & ANSI_SIM_STYLE_LINK) != 0) {
        style.link_label = (const ansi_link_label_style *)atom->style;
        style.reset_styles = (atom->kind & ANSI_SIM_STYLE_RESET) != 0;
    } else {
        style.flat = atom->style == NULL ? "" : atom->style;
    }
    return style;
}

typedef struct ansi_sim_word {
    char *buf;
    size_t len;
    size_t cap;
    ansi_sim_atom *atoms;
    size_t atom_count;
    size_t atom_cap;
    size_t cols;
    ansi_sim_style first_style;
    ansi_sim_kind first_kind;
    int has_url;
    int has_non_url;
} ansi_sim_word;

typedef enum ansi_sim_boundary {
    ANSI_SIM_BOUNDARY_NONE = 0,
    ANSI_SIM_BOUNDARY_SPACE = 1,
    ANSI_SIM_BOUNDARY_NEWLINE = 2,
    ANSI_SIM_BOUNDARY_PUNCT = 3,
    ANSI_SIM_BOUNDARY_PUNCT_END = 4
} ansi_sim_boundary;

static void ansi_sim_word_reset(ansi_sim_word *word)
{
    word->len = 0;
    word->atom_count = 0;
    word->cols = 0;
    word->first_style = ansi_sim_empty_style;
    word->first_kind = ANSI_SIM_TEXT;
    word->has_url = 0;
    word->has_non_url = 0;
}

static void ansi_sim_word_destroy(mdf_allocator *allocator, ansi_sim_word *word)
{
    mdf_free_mem(allocator, word->buf, word->cap);
    mdf_free_mem(allocator, word->atoms, word->atom_cap * sizeof(*word->atoms));
    memset(word, 0, sizeof(*word));
}

static int ansi_sim_word_append(mdf_allocator *allocator, ansi_sim_word *word, const char *text, size_t len, size_t cols, const ansi_sim_style *style, ansi_sim_kind kind)
{
    ansi_sim_atom *next_atoms;
    size_t new_cap;
    char *next_buf;
    size_t old_len;

    if (len == 0) {
        return 0;
    }
    if (word->atom_count == 0) {
        word->first_style = style == NULL ? ansi_sim_empty_style : *style;
        word->first_kind = kind;
    }
    if (word->len + len < word->len) {
        return -1;
    }
    if (word->len + len + 1 > word->cap) {
        new_cap = word->cap == 0 ? 64 : word->cap;
        while (new_cap < word->len + len + 1) {
            new_cap *= 2;
        }
        next_buf = (char *)mdf_realloc_mem(allocator, word->buf, word->cap, new_cap);
        if (next_buf == NULL) {
            return -1;
        }
        word->buf = next_buf;
        word->cap = new_cap;
    }
    if (word->atom_count + 1 > word->atom_cap) {
        new_cap = word->atom_cap == 0 ? 32 : word->atom_cap;
        while (new_cap < word->atom_count + 1) {
            new_cap *= 2;
        }
        next_atoms = (ansi_sim_atom *)mdf_realloc_mem(allocator, word->atoms, word->atom_cap * sizeof(*word->atoms), new_cap * sizeof(*word->atoms));
        if (next_atoms == NULL) {
            return -1;
        }
        word->atoms = next_atoms;
        word->atom_cap = new_cap;
    }
    old_len = word->len;
    memcpy(word->buf + word->len, text, len);
    word->len += len;
    word->buf[word->len] = '\0';
    word->atoms[word->atom_count].off = old_len;
    word->atoms[word->atom_count].len = len;
    if (style == NULL) style = &ansi_sim_empty_style;
    word->atoms[word->atom_count].style = style->link_label == NULL ? style->flat :
                                         (const char *)style->link_label;
    word->atoms[word->atom_count].kind = (unsigned int)kind;
    if (style->link_label != NULL) {
        word->atoms[word->atom_count].kind |= ANSI_SIM_STYLE_LINK;
        if (style->reset_styles) word->atoms[word->atom_count].kind |= ANSI_SIM_STYLE_RESET;
    }
    word->atom_count++;
    word->cols += cols;
    if (kind == ANSI_SIM_URL) {
        word->has_url = 1;
    } else {
        word->has_non_url = 1;
    }
    return 0;
}

static ansi_sim_boundary ansi_sim_classify_boundary(unsigned long cp, unsigned long next_cp)
{
    if (cp == '\n') {
        return ANSI_SIM_BOUNDARY_NEWLINE;
    }
    if (cp == ' ' || cp == '\t') {
        return ANSI_SIM_BOUNDARY_SPACE;
    }
    if (ansi_is_quote_codepoint(cp)) {
        return ANSI_SIM_BOUNDARY_NONE;
    }
    if (cp == '.') {
        return next_cp >= 'A' && next_cp <= 'Z' ? ANSI_SIM_BOUNDARY_PUNCT : ANSI_SIM_BOUNDARY_NONE;
    }
    if (cp == ',' || cp == ';' || cp == ':' || cp == '!' || cp == '?') {
        return ansi_is_quote_codepoint(next_cp) ? ANSI_SIM_BOUNDARY_NONE : ANSI_SIM_BOUNDARY_PUNCT;
    }
    return ANSI_SIM_BOUNDARY_NONE;
}

static int ansi_sim_style_switch(mdf_impl *impl, mdf_sink *sink, ansi_sim_style *current_style, const ansi_sim_style *style)
{
    const ansi_sim_style *target;

    target = style == NULL ? &ansi_sim_empty_style : style;
    if (ansi_sim_style_equal(current_style, target)) {
        return 0;
    }
    if (!ansi_sim_style_is_empty(current_style) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) {
        return -1;
    }
    if (ansi_sim_style_emit(impl, sink, target) != 0) {
        return -1;
    }
    *current_style = *target;
    return 0;
}

static int ansi_sim_emit_styled_source_direct(mdf_impl *impl, mdf_sink *sink, mdf_text_view source, const ansi_sim_style *style, ansi_sim_style *active_style)
{
    size_t off;
    unsigned long cp;
    int url_style;

    url_style = style != NULL && ansi_sim_style_has_underline(style);
    if (url_style && impl->opts.width > 0) {
        off = 0;
        while (off < source.len) {
            unsigned long cp;
            size_t adv;

            adv = ansi_source_marked_rune(impl, source, off, &cp);
            if (adv == 0) break;
            if (impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
                !ansi_word_fits_here(impl, utf8_display_width(cp), 0)) {
                if (ansi_sim_style_switch(impl, sink, active_style, &ansi_sim_empty_style) != 0) return -1;
                if (ansi_emit_newline(impl, sink) != 0) return -1;
            }
            if (!ansi_sim_style_equal(active_style, style)) {
                if (!ansi_sim_style_is_empty(active_style) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
                if (ansi_sim_emit_styled_source_chunk(impl, sink, style, mdf_text_slice(source, off, adv)) != 0) return -1;
                *active_style = *style;
            } else if (ansi_emit_text(impl, sink, mdf_text_slice(source, off, adv), NULL, 0) != 0) {
                return -1;
            }
            off += adv;
        }
        return 0;
    }
    off = 0;
    while (off < source.len) {
        int avail;
        size_t split;
        size_t adv;

        if (impl->opts.width <= 0) {
            if (ansi_sim_style_switch(impl, sink, active_style, style) != 0) return -1;
            if (ansi_write_direct_text(impl, sink, mdf_text_slice(source, off, source.len - off)) != 0) return -1;
            break;
        }
        /* Account for the lazy margin before sizing this visible chunk. */
        if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
        avail = impl->opts.width - impl->ansi_col;
        if (avail <= 0) {
            if (impl->ansi_col > ansi_current_rendered_prefix_width(impl)) {
                if (ansi_sim_style_switch(impl, sink, active_style, &ansi_sim_empty_style) != 0) return -1;
                if (ansi_emit_newline(impl, sink) != 0) return -1;
            }
            /* A continuation prefix can consume the entire configured width
             * (for example, "1. " at width three).  A further newline would
             * recreate that prefix without consuming input, so force one
             * codepoint through the overfull structural line. */
            if (impl->ansi_col >= impl->opts.width) {
                adv = ansi_source_marked_rune(impl, source, off, &cp);
                if (adv == 0) {
                    break;
                }
                if (ansi_sim_style_switch(impl, sink, active_style, style) != 0) return -1;
                if (ansi_write_direct_text(impl, sink, mdf_text_slice(source, off, adv)) != 0) return -1;
                off += adv;
            }
            continue;
        }
        split = ansi_source_rune_split(impl, mdf_text_slice(source, off, source.len - off), avail);
        if (!split) break;
        if (ansi_sim_style_switch(impl, sink, active_style, style) != 0) return -1;
        if (ansi_write_direct_text(impl, sink, mdf_text_slice(source, off, split)) != 0) return -1;
        off += split;
        if (off < source.len) {
            if (ansi_sim_style_switch(impl, sink, active_style, &ansi_sim_empty_style) != 0) return -1;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
        }
    }
    return 0;
}

static int ansi_sim_emit_styled_direct(mdf_impl *impl, mdf_sink *sink, const char *text, size_t len, const ansi_sim_style *style, ansi_sim_style *active_style)
{
    return ansi_sim_emit_styled_source_direct(impl, sink, mdf_text_memory(text, len), style, active_style);
}

static int ansi_sim_emit_first_chunk_ignoring_current_col(mdf_impl *impl, mdf_sink *sink, const char *text, size_t len, const ansi_sim_style *style, ansi_sim_style *active_style, int limit, size_t *emitted_bytes)
{
    size_t i;
    size_t split;
    size_t adv;
    unsigned long cp;

    if (limit <= 0) {
        *emitted_bytes = 0;
        return 0;
    }
    split = ansi_rune_split_offset(text, len, limit);
    if (!split) split = len;
    if (ansi_sim_style_switch(impl, sink, active_style, style) != 0) return -1;
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (mdf_emit_all(impl, sink, text, split) != 0) return -1;
    i = 0;
    while (i < split) {
        adv = utf8_decode_codepoint(text + i, split - i, &cp);
        if (adv == 0) {
            break;
        }
        impl->ansi_col += (int)utf8_display_width(cp);
        impl->ansi_prev_char = text[i + adv - 1];
        if (cp == ' ') {
            impl->ansi_line_has_space = 1;
        }
        i += adv;
    }
    *emitted_bytes = split;
    return 0;
}

static int ansi_sim_emit_first_chunk_runes_ignoring_current_col(mdf_impl *impl, mdf_sink *sink, const char *text, size_t len, const ansi_sim_style *style, ansi_sim_style *active_style, int limit, size_t *emitted_bytes)
{
    size_t split;
    size_t off;

    split = ansi_rune_split_offset(text, len, limit);
    if (split == 0) {
        split = len;
    }
    off = 0;
    while (off < split) {
        unsigned long cp;
        size_t adv;

        adv = ansi_source_marked_rune(NULL, mdf_text_memory(text, split), off, &cp);
        if (adv == 0) {
            break;
        }
        if (!ansi_sim_style_equal(active_style, style)) {
            const ansi_sim_style *target;

            target = style == NULL ? &ansi_sim_empty_style : style;
            if (!ansi_sim_style_is_empty(active_style) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            if (!ansi_sim_style_is_empty(target)) {
                if (ansi_sim_emit_styled_visible_chunk(impl, sink, target, text + off, adv) != 0) return -1;
            } else if (ansi_emit_visible_chunk(impl, sink, text + off, adv) != 0) {
                return -1;
            }
            *active_style = *target;
        } else if (ansi_emit_visible_chunk(impl, sink, text + off, adv) != 0) {
            return -1;
        }
        off += adv;
    }
    *emitted_bytes = split;
    return 0;
}

/* Keep the plain prefix and styled label in one write per fitted chunk.
 * The split point is a byte offset, but styles belong to individual atoms. */
static int ansi_sim_emit_mixed_word(mdf_impl *impl, mdf_sink *sink, const ansi_sim_word *word,
                                    ansi_sim_style *active_style, int split)
{
    size_t i;

    i = 0;
    while (i < word->atom_count) {
        ansi_sim_style current_style;
        int opened_osc8;
        size_t start;
        size_t len;

        if (i > 0) {
            if (ansi_sim_style_switch(impl, sink, active_style, &ansi_sim_empty_style) != 0) return -1;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
        }
        current_style = *active_style;
        opened_osc8 = 0;
        /* The margin is its own decision and shares the emission buffer. Emit
         * it before composing this mixed parenthesized-link decision. */
        if (ansi_ensure_left_margin(impl, sink) != 0 ||
            mdf_emit_buffer_reset(impl) != 0) return -1;
        start = word->atoms[i].off;
        len = word->len - start;
        if (split) {
            int avail;

            avail = impl->opts.width - impl->ansi_col;
            /* Even a full structural prefix must allow one marked rune. */
            len = ansi_rune_split_offset(word->buf + start, len, avail > 0 ? avail : 1);
            if (!len) return -1;
        }
        for (; i < word->atom_count && word->atoms[i].off < start + len; i++) {
            const ansi_sim_atom *atom;
            const ansi_sim_style *target;
            ansi_sim_style target_style;

            atom = &word->atoms[i];
            target_style = ansi_sim_atom_style(atom);
            target = ansi_sim_atom_kind(atom) == ANSI_SIM_PREFIX ? &ansi_sim_empty_style :
                     &target_style;
            if (!opened_osc8 && ansi_sim_atom_kind(atom) != ANSI_SIM_PREFIX &&
                impl->ansi_osc8_pending_reopen && impl->ansi_osc8_url != NULL) {
                if (ansi_emit_buffer_append_osc8_start(impl, impl->ansi_osc8_prefix,
                                                       impl->ansi_osc8_url,
                                                       impl->ansi_osc8_url_len) != 0) return -1;
                opened_osc8 = 1;
            }
            if (!ansi_sim_style_equal(&current_style, target)) {
                if (!ansi_sim_style_is_empty(&current_style) && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) return -1;
                if (ansi_sim_style_append(impl, target) != 0) return -1;
                current_style = *target;
            }
            if (mdf_emit_buffer_append(impl, word->buf + atom->off, atom->len) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
        }
        if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
        if (opened_osc8) {
            impl->ansi_osc8_active = 1;
            impl->ansi_osc8_pending_reopen = 0;
        }
        if (word->has_url) ansi_update_url_output_state(impl, word->buf + start, len);
        else ansi_update_visible_output_state(impl, word->buf + start, len);
        *active_style = current_style;
    }
    return 0;
}

static int ansi_sim_emit_atoms(mdf_impl *impl, mdf_sink *sink, const ansi_sim_word *word, ansi_sim_style *active_style)
{
    size_t i;

    i = 0;
    while (i < word->atom_count) {
        const ansi_sim_style *target;
        ansi_sim_style target_style;
        const char *text;
        size_t start;
        size_t len;
        size_t j;

        target_style = ansi_sim_atom_style(&word->atoms[i]);
        target = &target_style;
        start = word->atoms[i].off;
        len = word->atoms[i].len;
        j = i + 1;
        while (j < word->atom_count) {
            const ansi_sim_style *next_style;
            ansi_sim_style next_style_value;

            next_style_value = ansi_sim_atom_style(&word->atoms[j]);
            next_style = &next_style_value;
            if (!ansi_sim_style_equal(target, next_style) || word->atoms[j].off != start + len) {
                break;
            }
            len += word->atoms[j].len;
            j++;
        }
        text = word->buf + start;
        if (ansi_sim_atom_kind(&word->atoms[i]) == ANSI_SIM_STRUCT) {
            if (ansi_sim_style_switch(impl, sink, active_style, &ansi_sim_empty_style) != 0) return -1;
            if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
            if (mdf_emit_all(impl, sink, text, len) != 0) return -1;
            ansi_update_visible_output_state(impl, text, len);
        } else if (ansi_sim_style_has_underline(target) &&
            (ansi_sim_atom_kind(&word->atoms[i]) == ANSI_SIM_URL ||
             (ansi_sim_style_equal(active_style, target) &&
              (ansi_word_contains_byte(text, len, '/') ||
               ansi_word_contains_byte(text, len, '\\'))))) {
            size_t off;

            off = 0;
            while (off < len) {
                unsigned long cp;
                size_t adv;

                adv = utf8_decode_codepoint(text + off, len - off, &cp);
                if (adv == 0) break;
                (void)cp;
                if (!ansi_sim_style_equal(active_style, target)) {
                    if (!ansi_sim_style_is_empty(active_style) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
                    if (ansi_sim_emit_styled_visible_chunk(impl, sink, target, text + off, adv) != 0) return -1;
                    *active_style = *target;
                } else if (ansi_emit_visible_chunk(impl, sink, text + off, adv) != 0) {
                    return -1;
                }
                off += adv;
            }
        } else if (!ansi_sim_style_equal(active_style, target)) {
            if (!ansi_sim_style_is_empty(active_style) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            if (!ansi_sim_style_is_empty(target)) {
                if (ansi_sim_emit_styled_visible_chunk(impl, sink, target, text, len) != 0) return -1;
            } else if (ansi_emit_visible_chunk(impl, sink, text, len) != 0) {
                return -1;
            }
            *active_style = *target;
        } else if (ansi_emit_visible_chunk(impl, sink, text, len) != 0) {
            return -1;
        }
        i = j;
    }
    return 0;
}

static int ansi_sim_flush_word(mdf_impl *impl, mdf_sink *sink, ansi_sim_word *word, ansi_sim_style *active_style, ansi_sim_boundary boundary)
{
    int preserve_prefix_line;
    int force_plain_mixed_url_exact;
    int fit_label;

    if (word->atom_count == 0) {
        return 0;
    }
    force_plain_mixed_url_exact = impl->opts.width > 0 &&
                                  (boundary == ANSI_SIM_BOUNDARY_PUNCT || boundary == ANSI_SIM_BOUNDARY_PUNCT_END) &&
                                  word->has_url &&
                                  word->has_non_url &&
                                  word->cols == (size_t)impl->opts.width;
    /* With margins, visible label words share the ordinary continuation
     * width. A printed destination follows the URL layout rules below. */
    fit_label = !word->has_url && (impl->opts.margin_left || impl->opts.margin_right);
    preserve_prefix_line = impl->opts.width > 0 && !fit_label &&
                           impl->ansi_col > 0 &&
                           !impl->ansi_pending_space &&
                           !impl->ansi_line_has_space &&
                           impl->ansi_col + (int)word->cols > impl->opts.width;
    if (word->has_url && !word->has_non_url) {
        preserve_prefix_line = 0;
    }
    if (impl->opts.width > 0 && impl->ansi_col > 0 &&
        impl->ansi_pending_space && impl->ansi_col + 1 + (int)word->cols > impl->opts.width) {
        if (ansi_sim_style_switch(impl, sink, active_style, &ansi_sim_empty_style) != 0) return -1;
        if (ansi_emit_newline(impl, sink) != 0) return -1;
        impl->ansi_pending_space = 0;
        impl->ansi_pending_space_no_split = 0;
        impl->ansi_pending_space_plain = 0;
    }
    if (impl->ansi_pending_space) {
        impl->ansi_pending_space = 0;
        impl->ansi_pending_space_no_split = 0;
        impl->ansi_pending_space_plain = 0;
        if (ansi_write_word_byte(impl, sink, ' ') != 0) return -1;
    }
    if (impl->opts.width > 0 && impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
        impl->ansi_col + (int)word->cols > impl->opts.width) {
        if (!preserve_prefix_line) {
            if (ansi_sim_style_switch(impl, sink, active_style, &ansi_sim_empty_style) != 0) return -1;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
        }
    }
    if (word->has_url && ansi_terminal_link_wrap(impl)) {
        /* One contiguous URI decision lets the terminal mark continuation
         * rows as soft wraps, with no inserted newline or indentation. */
        if (ansi_sim_emit_mixed_word(impl, sink, word, active_style, 0) != 0) return -1;
    } else if (word->has_url && word->has_non_url && impl->opts.margin_right &&
               word->cols <= (size_t)impl->opts.width && !ansi_word_fits_here(impl, word->cols, 0)) {
        /* A normally styled destination can fit the terminal but overrun
         * an indented row. Preserve its style across that split. Longer
         * destinations keep the existing plain hard-wrap policy below. */
        if (ansi_sim_emit_mixed_word(impl, sink, word, active_style, 1) != 0) return -1;
    } else if (word->first_kind == ANSI_SIM_PREFIX && word->atom_count > 1) {
        if (ansi_sim_emit_mixed_word(impl, sink, word, active_style,
                                     ansi_word_needs_split(impl, word->cols)) != 0) return -1;
    } else if (force_plain_mixed_url_exact ||
               (impl->opts.width > 0 && word->cols > (size_t)impl->opts.width) ||
               (fit_label && ansi_word_needs_split(impl, word->cols))) {
        if (preserve_prefix_line) {
            size_t emitted;

            emitted = 0;
            if (ansi_sim_style_has_underline(&word->first_style) &&
                (ansi_word_contains_byte(word->buf, word->len, '/') ||
                 ansi_word_contains_byte(word->buf, word->len, '\\'))) {
                if (ansi_sim_emit_first_chunk_runes_ignoring_current_col(impl, sink, word->buf, word->len, &word->first_style, active_style, impl->opts.width, &emitted) != 0) return -1;
            } else if (ansi_sim_emit_first_chunk_ignoring_current_col(impl, sink, word->buf, word->len, &word->first_style, active_style, impl->opts.width, &emitted) != 0) return -1;
            if (emitted < word->len) {
                if (ansi_sim_style_switch(impl, sink, active_style, &ansi_sim_empty_style) != 0) return -1;
                if (ansi_emit_newline(impl, sink) != 0) return -1;
                if (ansi_sim_emit_styled_direct(impl, sink, word->buf + emitted, word->len - emitted, &word->first_style, active_style) != 0) return -1;
            }
        } else {
            if (ansi_sim_emit_styled_direct(impl, sink, word->buf, word->len, &word->first_style, active_style) != 0) return -1;
        }
    } else {
        if (ansi_sim_emit_atoms(impl, sink, word, active_style) != 0) return -1;
    }
    ansi_sim_word_reset(word);
    return 0;
}

static int ansi_sim_emit_inputs_active(mdf_impl *impl, mdf_sink *sink, const ansi_sim_input *inputs, size_t input_count, const ansi_sim_style *initial_active_style)
{
    ansi_sim_word word;
    size_t input_idx;
    size_t off;
    unsigned long cp;
    unsigned long next_cp;
    size_t adv;
    size_t next_adv;
    ansi_sim_boundary boundary;
    ansi_sim_style active_style;
    int punct_quote_pending;

    memset(&word, 0, sizeof(word));
    ansi_sim_word_reset(&word);
    active_style = initial_active_style == NULL ? ansi_sim_empty_style : *initial_active_style;
    punct_quote_pending = 0;
    for (input_idx = 0; input_idx < input_count; input_idx++) {
        off = 0;
        while (off < inputs[input_idx].len) {
            adv = utf8_decode_codepoint(inputs[input_idx].text + off, inputs[input_idx].len - off, &cp);
            if (adv == 0) {
                break;
            }
            next_cp = 0;
            if (off + adv < inputs[input_idx].len) {
                next_adv = utf8_decode_codepoint(inputs[input_idx].text + off + adv, inputs[input_idx].len - off - adv, &next_cp);
                (void)next_adv;
            } else if (input_idx + 1 < input_count && inputs[input_idx + 1].len > 0) {
                next_adv = utf8_decode_codepoint(inputs[input_idx + 1].text, inputs[input_idx + 1].len, &next_cp);
                (void)next_adv;
            }
            boundary = ansi_sim_classify_boundary(cp, next_cp);
            if (inputs[input_idx].kind == ANSI_SIM_PREFIX) {
                boundary = ANSI_SIM_BOUNDARY_NONE;
            }
            if (inputs[input_idx].kind == ANSI_SIM_CODE &&
                boundary != ANSI_SIM_BOUNDARY_NEWLINE) {
                /* Code spans preserve their interior whitespace verbatim. */
                boundary = ANSI_SIM_BOUNDARY_NONE;
            }
            if (punct_quote_pending) {
                if (ansi_is_quote_codepoint(cp)) {
                    boundary = ANSI_SIM_BOUNDARY_NONE;
                    punct_quote_pending = 0;
                } else {
                    if (ansi_sim_flush_word(impl, sink, &word, &active_style, ANSI_SIM_BOUNDARY_NONE) != 0) goto fail;
                    punct_quote_pending = 0;
                }
            }
            if (boundary == ANSI_SIM_BOUNDARY_NONE) {
                if (ansi_sim_word_append(&impl->allocator, &word, inputs[input_idx].text + off, adv, utf8_display_width(cp), &inputs[input_idx].style, inputs[input_idx].kind) != 0) goto nomem;
            } else if (boundary == ANSI_SIM_BOUNDARY_SPACE) {
                if (ansi_sim_flush_word(impl, sink, &word, &active_style, boundary) != 0) goto fail;
                if (impl->ansi_col == 0 || (impl->ansi_prev_char == ' ' && !impl->ansi_pending_space)) {
                    if (ansi_sim_style_switch(impl, sink, &active_style, &inputs[input_idx].style) != 0) goto fail;
                    if (ansi_write_word_byte(impl, sink, ' ') != 0) goto fail;
                } else {
                    impl->ansi_pending_space = 1;
                    impl->ansi_pending_space_no_split = 0;
                    impl->ansi_pending_space_plain = 0;
                }
            } else if (boundary == ANSI_SIM_BOUNDARY_NEWLINE) {
                if (ansi_sim_flush_word(impl, sink, &word, &active_style, boundary) != 0) goto fail;
                if (ansi_sim_style_switch(impl, sink, &active_style, &ansi_sim_empty_style) != 0) goto fail;
                if (ansi_emit_newline(impl, sink) != 0) goto fail;
            } else {
                if (inputs[input_idx].kind == ANSI_SIM_URL) {
                    if (ansi_sim_word_append(&impl->allocator, &word, inputs[input_idx].text + off, adv, utf8_display_width(cp), &inputs[input_idx].style, inputs[input_idx].kind) != 0) goto nomem;
                } else {
                    if (ansi_sim_word_append(&impl->allocator, &word, inputs[input_idx].text + off, adv, utf8_display_width(cp), &inputs[input_idx].style, inputs[input_idx].kind) != 0) goto nomem;
                    if (boundary == ANSI_SIM_BOUNDARY_PUNCT_END ||
                        (boundary == ANSI_SIM_BOUNDARY_PUNCT && next_cp == 0)) {
                        punct_quote_pending = 1;
                        off += adv;
                        continue;
                    }
                    if (ansi_sim_flush_word(impl, sink, &word, &active_style, boundary) != 0) goto fail;
                }
            }
            off += adv;
        }
    }
    if (ansi_sim_flush_word(impl, sink, &word, &active_style, ANSI_SIM_BOUNDARY_NONE) != 0) {
        goto fail;
    }
    ansi_sim_word_destroy(&impl->allocator, &word);
    return 0;

nomem:
fail:
    ansi_sim_word_destroy(&impl->allocator, &word);
    return -1;
}

static int ansi_sim_emit_inputs(mdf_impl *impl, mdf_sink *sink, const ansi_sim_input *inputs, size_t input_count)
{
    return ansi_sim_emit_inputs_active(impl, sink, inputs, input_count, &ansi_sim_empty_style);
}

static int ansi_flush_pending_exact_fallback(mdf_impl *impl, mdf_sink *sink, char next_char)
{
    ansi_sim_input inputs[3];
    const char *url_style;
    size_t fallback_cols;
    int content_limit;

    if (!impl->pending_fallback_exact) {
        return 0;
    }
    url_style = "";
    if (MDF_ANSI_STYLED(impl) && next_char != '.') {
        url_style = mdf_theme_link_url(impl);
    }
    content_limit = ansi_content_limit(impl);
    fallback_cols = visible_cols(impl->pending_fallback_url, impl->pending_fallback_url_len) + 2;
    if (url_style[0] != '\0' &&
        content_limit > 0 &&
        fallback_cols <= (size_t)content_limit) {
        if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
        if (mdf_emit_buffer_reset(impl) != 0 ||
            mdf_emit_buffer_append(impl, "(", 1) != 0 ||
            (url_style[0] != '\0' && mdf_emit_buffer_append(impl, url_style, strlen(url_style)) != 0) ||
            mdf_emit_buffer_append(impl, impl->pending_fallback_url, impl->pending_fallback_url_len) != 0 ||
            (url_style[0] != '\0' && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
            mdf_emit_buffer_append(impl, ")", 1) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
        ansi_update_visible_output_state(impl, "(", 1);
        ansi_update_visible_output_state(impl, impl->pending_fallback_url, impl->pending_fallback_url_len);
        ansi_update_visible_output_state(impl, ")", 1);
        impl->pending_fallback_exact = 0;
        impl->pending_fallback_url_len = 0;
        return 0;
    }
    if (!ansi_terminal_link_wrap(impl) && next_char == '.' &&
        impl->opts.width > 0 &&
        fallback_cols == (size_t)impl->opts.width && ansi_word_fits_here(impl, fallback_cols, 0)) {
        size_t i;

        if (ansi_emit_visible_chunk(impl, sink, "(", 1) != 0) return -1;
        for (i = 0; i < impl->pending_fallback_url_len; i++) {
            if (ansi_emit_visible_chunk(impl, sink, impl->pending_fallback_url + i, 1) != 0) return -1;
        }
        if (ansi_emit_visible_chunk(impl, sink, ")", 1) != 0) return -1;
        impl->pending_fallback_exact = 0;
        impl->pending_fallback_url_len = 0;
        return 0;
    }
    inputs[0].text = "(";
    inputs[0].len = 1;
    inputs[0].style = ansi_sim_style_flat("");
    inputs[0].kind = ANSI_SIM_TEXT;
    inputs[1].text = impl->pending_fallback_url;
    inputs[1].len = impl->pending_fallback_url_len;
    inputs[1].style = ansi_sim_style_flat(url_style);
    inputs[1].kind = ANSI_SIM_URL;
    inputs[2].text = ")";
    inputs[2].len = 1;
    inputs[2].style = ansi_sim_style_flat("");
    inputs[2].kind = ANSI_SIM_TEXT;
    if (ansi_sim_emit_inputs(impl, sink, inputs, 3) != 0) {
        return -1;
    }
    impl->pending_fallback_exact = 0;
    impl->pending_fallback_url_len = 0;
    return 0;
}

static int ansi_set_pending_exact_fallback(mdf_impl *impl, const char *url, size_t url_len)
{
    impl->pending_fallback_url_len = 0;
    if (ansi_inline_append(impl, &impl->pending_fallback_url, &impl->pending_fallback_url_len,
            &impl->pending_fallback_url_cap, url, url_len) != 0) return -1;
    impl->pending_fallback_exact = 1;
    return 0;
}

static int ansi_emit_pending_exact_fallback_with_period(mdf_impl *impl, mdf_sink *sink, int *consumed)
{
    size_t fallback_cols;
    const char *url_style;

    *consumed = 0;
    if (!impl->pending_fallback_exact) {
        return 0;
    }
    fallback_cols = visible_cols(impl->pending_fallback_url, impl->pending_fallback_url_len) + 2;
    if (impl->opts.width <= 0 || !ansi_word_fits_here(impl, fallback_cols + 1, 0)) {
        return 0;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    url_style = !MDF_ANSI_STYLED(impl) ? "" : mdf_theme_link_url(impl);
    if (mdf_emit_buffer_reset(impl) != 0 ||
        mdf_emit_buffer_append(impl, "(", 1) != 0 ||
        (url_style[0] != '\0' && mdf_emit_buffer_append_cstr(impl, url_style) != 0) ||
        mdf_emit_buffer_append(impl, impl->pending_fallback_url, impl->pending_fallback_url_len) != 0 ||
        (url_style[0] != '\0' && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
        mdf_emit_buffer_append(impl, ").", 2) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    ansi_update_visible_output_state(impl, "(", 1);
    ansi_update_visible_output_state(impl, impl->pending_fallback_url, impl->pending_fallback_url_len);
    ansi_update_visible_output_state(impl, ").", 2);
    impl->pending_fallback_exact = 0;
    impl->pending_fallback_url_len = 0;
    *consumed = 1;
    return 0;
}

static int ansi_emit_pending_exact_fallback_with_close(mdf_impl *impl, mdf_sink *sink, int *consumed)
{
    size_t fallback_cols;
    const char *url_style;

    *consumed = 0;
    if (!impl->pending_fallback_exact) {
        return 0;
    }
    fallback_cols = visible_cols(impl->pending_fallback_url, impl->pending_fallback_url_len) + 2;
    if (impl->opts.width <= 0 || !ansi_word_fits_here(impl, fallback_cols + 1, 0)) {
        return 0;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    url_style = !MDF_ANSI_STYLED(impl) ? "" : mdf_theme_link_url(impl);
    if (mdf_emit_buffer_reset(impl) != 0 ||
        mdf_emit_buffer_append(impl, "(", 1) != 0 ||
        (url_style[0] != '\0' && mdf_emit_buffer_append_cstr(impl, url_style) != 0) ||
        mdf_emit_buffer_append(impl, impl->pending_fallback_url, impl->pending_fallback_url_len) != 0 ||
        (url_style[0] != '\0' && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
        mdf_emit_buffer_append(impl, "))", 2) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    ansi_update_visible_output_state(impl, "(", 1);
    ansi_update_visible_output_state(impl, impl->pending_fallback_url, impl->pending_fallback_url_len);
    ansi_update_visible_output_state(impl, "))", 2);
    impl->pending_fallback_exact = 0;
    impl->pending_fallback_url_len = 0;
    *consumed = 1;
    return 0;
}

static int utf8_continuation_byte(char c)
{
    return ((unsigned char)c & 0xc0) == 0x80;
}

size_t utf8_expected_len(unsigned char lead)
{
    return lead < 0xc2 || lead > 0xf4 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
}

size_t utf8_decode_codepoint(const char *s, size_t len, unsigned long *cp)
{
    unsigned char c0;

    if (len == 0) {
        *cp = 0;
        return 0;
    }
    c0 = (unsigned char)s[0];
    if (c0 < 0x80) {
        *cp = c0;
        return 1;
    }
    if ((c0 & 0xe0) == 0xc0 && len >= 2 && utf8_continuation_byte(s[1])) {
        *cp = ((unsigned long)(c0 & 0x1f) << 6) |
              (unsigned long)((unsigned char)s[1] & 0x3f);
        if (*cp >= 0x80) {
            return 2;
        }
    }
    if ((c0 & 0xf0) == 0xe0 && len >= 3 &&
        utf8_continuation_byte(s[1]) && utf8_continuation_byte(s[2])) {
        *cp = ((unsigned long)(c0 & 0x0f) << 12) |
              ((unsigned long)((unsigned char)s[1] & 0x3f) << 6) |
              (unsigned long)((unsigned char)s[2] & 0x3f);
        if (*cp >= 0x800) {
            return 3;
        }
    }
    if ((c0 & 0xf8) == 0xf0 && len >= 4 &&
        utf8_continuation_byte(s[1]) && utf8_continuation_byte(s[2]) &&
        utf8_continuation_byte(s[3])) {
        *cp = ((unsigned long)(c0 & 0x07) << 18) |
              ((unsigned long)((unsigned char)s[1] & 0x3f) << 12) |
              ((unsigned long)((unsigned char)s[2] & 0x3f) << 6) |
              (unsigned long)((unsigned char)s[3] & 0x3f);
        if (*cp >= 0x10000 && *cp <= 0x10ffff) {
            return 4;
        }
    }
    *cp = c0;
    return 1;
}

static int unicode_is_combining(unsigned long cp)
{
    return (cp >= 0x0300 && cp <= 0x036f) ||
           (cp >= 0x0483 && cp <= 0x0489) ||
           (cp >= 0x0591 && cp <= 0x05bd) ||
           cp == 0x05bf ||
           (cp >= 0x05c1 && cp <= 0x05c2) ||
           (cp >= 0x05c4 && cp <= 0x05c5) ||
           cp == 0x05c7 ||
           (cp >= 0x0610 && cp <= 0x061a) ||
           (cp >= 0x064b && cp <= 0x065f) ||
           cp == 0x0670 ||
           (cp >= 0x06d6 && cp <= 0x06dc) ||
           (cp >= 0x06df && cp <= 0x06e4) ||
           (cp >= 0x06e7 && cp <= 0x06e8) ||
           (cp >= 0x06ea && cp <= 0x06ed) ||
           (cp >= 0x0711 && cp <= 0x0711) ||
           (cp >= 0x0730 && cp <= 0x074a) ||
           (cp >= 0x07a6 && cp <= 0x07b0) ||
           (cp >= 0x07eb && cp <= 0x07f3) ||
           (cp >= 0x0816 && cp <= 0x0819) ||
           (cp >= 0x081b && cp <= 0x0823) ||
           (cp >= 0x0825 && cp <= 0x0827) ||
           (cp >= 0x0829 && cp <= 0x082d) ||
           (cp >= 0x0859 && cp <= 0x085b) ||
           (cp >= 0x08d3 && cp <= 0x0902) ||
           cp == 0x093a ||
           cp == 0x093c ||
           (cp >= 0x0941 && cp <= 0x0948) ||
           cp == 0x094d ||
           (cp >= 0x0951 && cp <= 0x0957) ||
           (cp >= 0x0962 && cp <= 0x0963) ||
           cp == 0x0981 ||
           cp == 0x09bc ||
           cp == 0x09c1 ||
           cp == 0x09c2 ||
           cp == 0x09cd ||
           (cp >= 0x09e2 && cp <= 0x09e3) ||
           cp == 0x0a01 ||
           cp == 0x0a02 ||
           cp == 0x0a3c ||
           cp == 0x0a41 ||
           cp == 0x0a42 ||
           cp == 0x0a47 ||
           cp == 0x0a48 ||
           cp == 0x0a4b ||
           cp == 0x0a4c ||
           cp == 0x0a4d ||
           (cp >= 0x0a51 && cp <= 0x0a51) ||
           cp == 0x0a70 ||
           cp == 0x0a71 ||
           cp == 0x0a75 ||
           cp == 0x0a81 ||
           cp == 0x0abc ||
           (cp >= 0x0ac1 && cp <= 0x0ac5) ||
           (cp >= 0x0ac7 && cp <= 0x0ac8) ||
           cp == 0x0acd ||
           (cp >= 0x0ae2 && cp <= 0x0ae3) ||
           cp == 0x0b01 ||
           cp == 0x0b3c ||
           cp == 0x0b3f ||
           (cp >= 0x0b41 && cp <= 0x0b44) ||
           cp == 0x0b4d ||
           cp == 0x0b56 ||
           (cp >= 0x0b62 && cp <= 0x0b63) ||
           cp == 0x0b82 ||
           cp == 0x0bc0 ||
           cp == 0x0bcd ||
           cp == 0x0c00 ||
           cp == 0x0c04 ||
           (cp >= 0x0c3e && cp <= 0x0c40) ||
           (cp >= 0x0c46 && cp <= 0x0c48) ||
           (cp >= 0x0c4a && cp <= 0x0c4d) ||
           (cp >= 0x0c55 && cp <= 0x0c56) ||
           (cp >= 0x0c62 && cp <= 0x0c63) ||
           cp == 0x0c81 ||
           cp == 0x0cbc ||
           cp == 0x0cbf ||
           cp == 0x0cc6 ||
           cp == 0x0ccc ||
           cp == 0x0ccd ||
           (cp >= 0x0ce2 && cp <= 0x0ce3) ||
           cp == 0x0d00 ||
           cp == 0x0d01 ||
           (cp >= 0x0d3b && cp <= 0x0d3c) ||
           cp == 0x0d41 ||
           cp == 0x0d42 ||
           cp == 0x0d4d ||
           (cp >= 0x0d62 && cp <= 0x0d63) ||
           cp == 0x0dca ||
           (cp >= 0x0dd2 && cp <= 0x0dd4) ||
           cp == 0x0dd6 ||
           cp == 0x0e31 ||
           (cp >= 0x0e34 && cp <= 0x0e3a) ||
           (cp >= 0x0e47 && cp <= 0x0e4e) ||
           cp == 0x0eb1 ||
           (cp >= 0x0eb4 && cp <= 0x0ebc) ||
           (cp >= 0x0ec8 && cp <= 0x0ecd) ||
           cp == 0x0f18 ||
           cp == 0x0f19 ||
           cp == 0x0f35 ||
           cp == 0x0f37 ||
           cp == 0x0f39 ||
           (cp >= 0x0f71 && cp <= 0x0f7e) ||
           (cp >= 0x0f80 && cp <= 0x0f84) ||
           (cp >= 0x0f86 && cp <= 0x0f87) ||
           (cp >= 0x0f8d && cp <= 0x0f97) ||
           (cp >= 0x0f99 && cp <= 0x0fbc) ||
           cp == 0x0fc6 ||
           (cp >= 0x102d && cp <= 0x1030) ||
           (cp >= 0x1032 && cp <= 0x1037) ||
           (cp >= 0x1039 && cp <= 0x103a) ||
           (cp >= 0x103d && cp <= 0x103e) ||
           (cp >= 0x1058 && cp <= 0x1059) ||
           (cp >= 0x105e && cp <= 0x1060) ||
           (cp >= 0x1071 && cp <= 0x1074) ||
           cp == 0x1082 ||
           (cp >= 0x1085 && cp <= 0x1086) ||
           cp == 0x108d ||
           cp == 0x109d ||
           (cp >= 0x135d && cp <= 0x135f) ||
           (cp >= 0x1712 && cp <= 0x1714) ||
           (cp >= 0x1732 && cp <= 0x1734) ||
           (cp >= 0x1752 && cp <= 0x1753) ||
           (cp >= 0x1772 && cp <= 0x1773) ||
           (cp >= 0x17b4 && cp <= 0x17b5) ||
           (cp >= 0x17b7 && cp <= 0x17bd) ||
           cp == 0x17c6 ||
           (cp >= 0x17c9 && cp <= 0x17d3) ||
           cp == 0x17dd ||
           (cp >= 0x180b && cp <= 0x180f) ||
           cp == 0x1885 ||
           cp == 0x1886 ||
           (cp >= 0x18a9 && cp <= 0x18a9) ||
           (cp >= 0x1920 && cp <= 0x1922) ||
           (cp >= 0x1927 && cp <= 0x1928) ||
           cp == 0x1932 ||
           (cp >= 0x1939 && cp <= 0x193b) ||
           (cp >= 0x1a17 && cp <= 0x1a18) ||
           cp == 0x1a1b ||
           cp == 0x1a56 ||
           (cp >= 0x1a58 && cp <= 0x1a5e) ||
           cp == 0x1a60 ||
           cp == 0x1a62 ||
           (cp >= 0x1a65 && cp <= 0x1a6c) ||
           (cp >= 0x1a73 && cp <= 0x1a7c) ||
           cp == 0x1a7f ||
           (cp >= 0x1ab0 && cp <= 0x1ace) ||
           (cp >= 0x1b00 && cp <= 0x1b03) ||
           cp == 0x1b34 ||
           (cp >= 0x1b36 && cp <= 0x1b3a) ||
           cp == 0x1b3c ||
           cp == 0x1b42 ||
           (cp >= 0x1b6b && cp <= 0x1b73) ||
           (cp >= 0x1b80 && cp <= 0x1b81) ||
           (cp >= 0x1ba2 && cp <= 0x1ba5) ||
           (cp >= 0x1ba8 && cp <= 0x1ba9) ||
           (cp >= 0x1bab && cp <= 0x1bad) ||
           cp == 0x1be6 ||
           (cp >= 0x1be8 && cp <= 0x1be9) ||
           cp == 0x1bed ||
           (cp >= 0x1bef && cp <= 0x1bf1) ||
           (cp >= 0x1c2c && cp <= 0x1c33) ||
           (cp >= 0x1c36 && cp <= 0x1c37) ||
           (cp >= 0x1cd0 && cp <= 0x1cd2) ||
           (cp >= 0x1cd4 && cp <= 0x1ce0) ||
           (cp >= 0x1ce2 && cp <= 0x1ce8) ||
           cp == 0x1ced ||
           cp == 0x1cf4 ||
           cp == 0x1cf8 ||
           cp == 0x1cf9 ||
           (cp >= 0x1dc0 && cp <= 0x1dff) ||
           (cp >= 0x20d0 && cp <= 0x20ff) ||
           (cp >= 0xfe20 && cp <= 0xfe2f);
}

static int unicode_is_wide(unsigned long cp)
{
    return cp >= 0x1100 &&
           (cp <= 0x115f ||
            cp == 0x2329 || cp == 0x232a ||
            (cp >= 0x2e80 && cp <= 0xa4cf && cp != 0x303f) ||
            (cp >= 0xac00 && cp <= 0xd7a3) ||
            (cp >= 0xf900 && cp <= 0xfaff) ||
            (cp >= 0xfe10 && cp <= 0xfe19) ||
            (cp >= 0xfe30 && cp <= 0xfe6f) ||
            (cp >= 0xff00 && cp <= 0xff60) ||
            (cp >= 0xffe0 && cp <= 0xffe6) ||
            (cp >= 0x1f300 && cp <= 0x1f64f) ||
            (cp >= 0x1f900 && cp <= 0x1f9ff) ||
            (cp >= 0x20000 && cp <= 0x3fffd));
}

size_t utf8_display_width(unsigned long cp)
{
    if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0)) {
        return 0;
    }
    /* Printable ASCII and Latin characters precede every combining/wide
     * range. Avoid traversing those predicates for ordinary text. */
    if (cp < 0x0300) {
        return 1;
    }
    if (unicode_is_combining(cp)) {
        return 0;
    }
    if (unicode_is_wide(cp)) {
        return 2;
    }
    return 1;
}

static const char *ansi_heading_style(mdf_impl *impl, int level)
{
    return mdf_theme_heading(impl, level);
}

static const char *ansi_join_styles(const char *prefix, const char *suffix, char *buf, size_t buf_cap);

static const char *ansi_heading_inline_style(mdf_impl *impl, int level, const char *style, char *buf, size_t buf_cap)
{
    if (level <= 0 || level > 6) {
        level = 1;
    }
    if (strcmp(style, mdf_theme_emphasis(impl)) == 0) {
        return ansi_join_styles(ansi_heading_style(impl, level), mdf_theme_emphasis(impl), buf, buf_cap);
    }
    if (strcmp(style, mdf_theme_strong(impl)) == 0) {
        return ansi_join_styles(ansi_heading_style(impl, level), mdf_theme_strong(impl), buf, buf_cap);
    }
    if (strcmp(style, mdf_theme_emphasis_strong(impl)) == 0) {
        return ansi_join_styles(ansi_heading_style(impl, level), mdf_theme_emphasis_strong(impl), buf, buf_cap);
    }
    return style;
}

static const char *ansi_heading_inline_suffix(mdf_impl *impl, const char *style)
{
    if (strcmp(style, mdf_theme_emphasis(impl)) == 0) {
        return mdf_theme_emphasis(impl);
    }
    if (strcmp(style, mdf_theme_strong(impl)) == 0) {
        return mdf_theme_strong(impl);
    }
    if (strcmp(style, mdf_theme_emphasis_strong(impl)) == 0) {
        return mdf_theme_emphasis_strong(impl);
    }
    return style;
}

void ansi_reset_line_output_state(mdf_impl *impl)
{
    impl->ansi_col = 0;
    impl->ansi_soft_wrap_line = 0;
    impl->ansi_writing_left_margin = 0;
    impl->ansi_pending_left_margin = 1;
    impl->ansi_suppress_left_margin = 0;
    impl->ansi_pending_space = 0;
    impl->ansi_pending_space_no_split = 0;
    impl->ansi_pending_space_plain = 0;
    impl->ansi_line_has_space = 0;
    impl->ansi_prev_char = 0;
    impl->ansi_literal_underscore_run = 0;
}

static int ansi_emit_raw_newline(mdf_impl *impl, mdf_sink *sink)
{
    if (mdf_emit_cstr(impl, sink, "\n") != 0) {
        return -1;
    }
    ansi_reset_line_output_state(impl);
    return 0;
}

static int ansi_left_margin_due(const mdf_impl *impl)
{
    if (impl->format != MDF_FORMAT_ANSI ||
        impl->opts.margin_left <= 0 ||
        (!impl->ansi_pending_left_margin && impl->ansi_col != 0) ||
        impl->ansi_suppress_left_margin ||
        impl->ansi_writing_left_margin) {
        return 0;
    }
    return impl->opts.margin_left;
}

int ansi_ensure_left_margin(mdf_impl *impl, mdf_sink *sink)
{
    int columns;

    columns = ansi_left_margin_due(impl);
    if (columns == 0) return 0;
    impl->ansi_writing_left_margin = 1;
    if (ansi_write_spaces(impl, sink, (size_t)columns) != 0) {
        impl->ansi_writing_left_margin = 0;
        return -1;
    }
    impl->ansi_writing_left_margin = 0;
    impl->ansi_pending_left_margin = 0;
    return 0;
}

int ansi_emit_pending_style_reset(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->ansi_pending_style_reset) {
        return 0;
    }
    impl->ansi_pending_style_reset = 0;
    impl->quote_text_open = 0;
    if (!MDF_ANSI_STYLED(impl)) {
        return 0;
    }
    return mdf_emit_cstr(impl, sink, "\033[0m");
}

static int ansi_quote_text_active(const mdf_impl *impl)
{
    const char *style;

    if (!MDF_ANSI_STYLED(impl) || impl->in_pre || impl->heading_open) {
        return 0;
    }
    if (!(impl->quote_open || impl->quote_wrap_active || impl->quote_depth > 0)) {
        return 0;
    }
    style = mdf_theme_quote_text(impl);
    return style != NULL && style[0] != '\0';
}

static int ansi_line_start_quote_prefix_indent(const mdf_impl *impl)
{
    int prefix;

    prefix = impl->quote_prefix_indent;
    if (impl->opts.margin_left > 0 && prefix >= impl->opts.margin_left) {
        prefix -= impl->opts.margin_left;
    }
    return prefix;
}

static int ansi_close_quote_text(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->quote_text_open) {
        return 0;
    }
    impl->quote_text_open = 0;
    if (!MDF_ANSI_STYLED(impl)) {
        return 0;
    }
    return mdf_emit_cstr(impl, sink, "\033[0m");
}

int ansi_emit_quote_marker(mdf_impl *impl, mdf_sink *sink, int trailing_space)
{
    const char *style;

    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (ansi_close_quote_text(impl, sink) != 0) return -1;
    if (!MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, trailing_space ? "> " : ">") != 0) return -1;
        return 0;
    }
    style = mdf_theme_quote(impl);
    if (mdf_emit_buffer_reset(impl) != 0 ||
        mdf_emit_buffer_append_cstr(impl, style) != 0 ||
        mdf_emit_buffer_append(impl, ">", 1) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
    if (trailing_space && mdf_emit_cstr(impl, sink, " ") != 0) return -1;
    return 0;
}

typedef struct {
    int quote_depth;
    int quote_indent;
    int list_indent;
    int heading_indent;
} ansi_wrap_prefix;

/* Measure and emit the same continuation. A task's hanging indent can
 * fill the entire content area. Omit such padding on this line only,
 * keeping the original indent available after a resize. */
static int ansi_plan_wrap_prefix(const mdf_impl *impl, ansi_wrap_prefix *prefix)
{
    int available;
    int width;

    available = impl->opts.width - impl->opts.margin_left;
    prefix->quote_depth = impl->quote_depth > 0 ? impl->quote_depth : (impl->quote_wrap_active ? 1 : 0);
    width = prefix->quote_depth * 2;
    prefix->quote_indent = width ? ansi_line_start_quote_prefix_indent(impl) : 0;
    /* Quote markers carry meaning even if the terminal is narrower
     * than the quote itself. Only their leading padding is optional. */
    if (impl->opts.width > 0 && width + prefix->quote_indent >= available) prefix->quote_indent = 0;
    width += prefix->quote_indent;
    prefix->list_indent = !impl->quote_wrap_active || impl->ansi_wrap_indent_in_quote ? impl->ansi_wrap_indent : 0;
    if (impl->opts.width > 0 && width + prefix->list_indent >= available) prefix->list_indent = 0;
    width += prefix->list_indent;
    prefix->heading_indent = impl->heading_open && !impl->quote_wrap_active ? impl->heading_level + 1 : 0;
    if (impl->opts.width > 0 && width + prefix->heading_indent >= available) prefix->heading_indent = 0;
    return width + prefix->heading_indent;
}

static int ansi_emit_newline(mdf_impl *impl, mdf_sink *sink)
{
    ansi_wrap_prefix prefix;
    int i;
    int quote_depth;
    int quote_prefix_indent;
    size_t quote_wrap_extra;

    if (ansi_suspend_osc8_link_for_newline(impl, sink) != 0) return -1;
    if (ansi_close_quote_text(impl, sink) != 0) return -1;
    ansi_reset_line_output_state(impl);
    if (impl->ansi_active_inline_style != NULL && MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        impl->ansi_pending_inline_style = impl->ansi_active_inline_style;
    }
    if (ansi_emit_pending_style_reset(impl, sink) != 0) return -1;
    if (impl->heading_open && !impl->heading_style_suspended && MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
    }
    if (ansi_emit_raw_newline(impl, sink) != 0) {
        return -1;
    }
    if (impl->in_pre) return 0;
    ansi_plan_wrap_prefix(impl, &prefix);
    quote_depth = prefix.quote_depth;
    quote_prefix_indent = prefix.quote_indent;
    quote_wrap_extra = quote_depth && impl->ansi_wrap_indent_in_quote ? (size_t)prefix.list_indent : 0;
    if (quote_depth > 0) {
        if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
        if (quote_depth == 1) {
            if (ansi_emit_quote_prefix(impl, sink, (size_t)quote_prefix_indent, quote_wrap_extra) != 0) return -1;
        } else {
            size_t unit_len;
            const char *unit;
            char buf[256];
            size_t off;

            unit = !MDF_ANSI_STYLED(impl) ? "> " : "\033[90m>\033[0m ";
            unit_len = !MDF_ANSI_STYLED(impl) ? 2 : 11;
            off = 0;
            if (MDF_ANSI_STYLED(impl) && strcmp(mdf_theme_quote(impl), "\033[90m") != 0) {
                if (quote_prefix_indent > 0 &&
                    ansi_write_spaces(impl, sink, (size_t)quote_prefix_indent) != 0) return -1;
                for (i = 0; i < quote_depth; i++) {
                    if (ansi_emit_quote_prefix(impl, sink, 0, 0) != 0) return -1;
                }
                if (quote_wrap_extra > 0 && ansi_write_spaces(impl, sink, quote_wrap_extra) != 0) return -1;
            } else if ((size_t)quote_prefix_indent + quote_wrap_extra + ((size_t)quote_depth * unit_len) <= sizeof(buf)) {
                for (i = 0; i < quote_prefix_indent; i++) {
                    buf[off++] = ' ';
                }
                for (i = 0; i < quote_depth; i++) {
                    memcpy(buf + off, unit, unit_len);
                    off += unit_len;
                }
                for (i = 0; i < (int)quote_wrap_extra; i++) {
                    buf[off++] = ' ';
                }
                if (mdf_emit_all(impl, sink, buf, off) != 0) return -1;
                impl->ansi_col += quote_prefix_indent + (quote_depth * 2) + (int)quote_wrap_extra;
                impl->ansi_prev_char = ' ';
                impl->ansi_line_has_space = 1;
            } else {
                if (quote_prefix_indent > 0) {
                    if (ansi_write_spaces(impl, sink, (size_t)quote_prefix_indent) != 0) return -1;
                }
                for (i = 0; i < quote_depth; i++) {
                    if (ansi_emit_quote_prefix(impl, sink, 0, 0) != 0) return -1;
                }
                if (quote_wrap_extra > 0 && ansi_write_spaces(impl, sink, quote_wrap_extra) != 0) return -1;
            }
        }
    }
    if (prefix.list_indent > 0 && !quote_wrap_extra &&
        ansi_write_spaces(impl, sink, (size_t)prefix.list_indent) != 0) return -1;
    if (impl->heading_open) {
        if (prefix.heading_indent > 0 &&
            ansi_write_spaces(impl, sink, (size_t)prefix.heading_indent) != 0) return -1;
        impl->heading_style_pending_prefix = !MDF_ANSI_STYLED(impl) ? 0 : 1;
        impl->heading_style_suspended = 0;
    }
    return 0;
}

int ansi_emit_plain_newline(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_suspend_osc8_link_for_newline(impl, sink) != 0) return -1;
    if (ansi_close_quote_text(impl, sink) != 0) return -1;
    ansi_reset_line_output_state(impl);
    if (impl->ansi_active_inline_style != NULL && MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        impl->ansi_pending_inline_style = impl->ansi_active_inline_style;
    }
    if (ansi_emit_pending_style_reset(impl, sink) != 0) return -1;
    return ansi_emit_raw_newline(impl, sink);
}

int ansi_emit_quote_newline(mdf_impl *impl, mdf_sink *sink)
{
    int quote_depth;
    int quote_prefix_indent;
    size_t quote_wrap_extra;
    int i;

    if (ansi_suspend_osc8_link_for_newline(impl, sink) != 0) return -1;
    if (ansi_close_quote_text(impl, sink) != 0) return -1;
    ansi_reset_line_output_state(impl);
    if (impl->ansi_active_inline_style != NULL && MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        impl->ansi_pending_inline_style = impl->ansi_active_inline_style;
    }
    if (ansi_emit_pending_style_reset(impl, sink) != 0) return -1;
    if (ansi_emit_raw_newline(impl, sink) != 0) {
        return -1;
    }
    quote_depth = impl->quote_depth > 0 ? impl->quote_depth : 1;
    quote_prefix_indent = ansi_line_start_quote_prefix_indent(impl);
    quote_wrap_extra = 0;
    if (!impl->in_pre && impl->ansi_wrap_indent > 0 && impl->ansi_wrap_indent_in_quote) {
        quote_wrap_extra = (size_t)impl->ansi_wrap_indent;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (quote_depth == 1) {
        if (ansi_emit_quote_prefix_split(impl, sink, (size_t)quote_prefix_indent, quote_wrap_extra) != 0) return -1;
    } else {
        size_t unit_len;
        const char *unit;
        char buf[256];
        size_t off;
        int quote_prefix_emitted;

        unit = !MDF_ANSI_STYLED(impl) ? "> " : "\033[90m>\033[0m ";
        unit_len = !MDF_ANSI_STYLED(impl) ? 2 : 11;
        off = 0;
        quote_prefix_emitted = 0;
        if (MDF_ANSI_STYLED(impl) && strcmp(mdf_theme_quote(impl), "\033[90m") != 0) {
            if (quote_prefix_indent > 0 &&
                ansi_write_spaces(impl, sink, (size_t)quote_prefix_indent) != 0) return -1;
            for (i = 0; i < quote_depth; i++) {
                if (ansi_emit_quote_prefix(impl, sink, 0, 0) != 0) return -1;
            }
            if (quote_wrap_extra > 0 && ansi_write_spaces(impl, sink, quote_wrap_extra) != 0) return -1;
            quote_prefix_emitted = 1;
        } else if ((size_t)quote_prefix_indent + quote_wrap_extra + ((size_t)quote_depth * unit_len) <= sizeof(buf)) {
            for (i = 0; i < quote_prefix_indent; i++) {
                buf[off++] = ' ';
            }
            for (i = 0; i < quote_depth; i++) {
                memcpy(buf + off, unit, unit_len);
                off += unit_len;
            }
            for (i = 0; i < (int)quote_wrap_extra; i++) {
                buf[off++] = ' ';
            }
            if (mdf_emit_all(impl, sink, buf, off) != 0) return -1;
        } else {
            if (quote_prefix_indent > 0) {
                if (ansi_write_spaces(impl, sink, (size_t)quote_prefix_indent) != 0) return -1;
            }
            for (i = 0; i < quote_depth; i++) {
                if (mdf_emit_all(impl, sink, unit, unit_len) != 0) return -1;
            }
            if (quote_wrap_extra > 0) {
                if (ansi_write_spaces(impl, sink, quote_wrap_extra) != 0) return -1;
            }
        }
        if (!quote_prefix_emitted) {
            impl->ansi_col += quote_prefix_indent + (quote_depth * 2) + (int)quote_wrap_extra;
        }
    }
    impl->ansi_prev_char = ' ';
    impl->ansi_line_has_space = 1;
    impl->pending_quote_reopen_prefix = 1;
    return 0;
}

int ansi_emit_quote_blank_newline(mdf_impl *impl, mdf_sink *sink)
{
    int i;
    int quote_prefix_indent;

    if (impl->ansi_col) {
        if (ansi_close_quote_text(impl, sink) != 0) return -1;
        ansi_reset_line_output_state(impl);
        if (ansi_emit_pending_style_reset(impl, sink) != 0) return -1;
        if (ansi_emit_raw_newline(impl, sink) != 0) return -1;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    quote_prefix_indent = ansi_line_start_quote_prefix_indent(impl);
    if (quote_prefix_indent > 0) {
        for (i = 0; i < quote_prefix_indent; i++) {
            if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
        }
    }
    for (i = 0; i < (impl->quote_depth > 0 ? impl->quote_depth : 1); i++) {
        if (ansi_emit_quote_marker(impl, sink, 0) != 0) return -1;
        impl->ansi_col++;
        if (i + 1 < (impl->quote_depth > 0 ? impl->quote_depth : 1)) {
            if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
            impl->ansi_col++;
        }
    }
    impl->ansi_prev_char = '>';
    return 0;
}

static int ansi_emit_list_quote_blank(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (impl->pending_list_quote_blank_indent > 0) {
        size_t i;
        for (i = 0; i < (size_t)impl->pending_list_quote_blank_indent; i++) {
            if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
        }
    }
    if (ansi_emit_pending_style_reset(impl, sink) != 0) return -1;
    if (ansi_emit_quote_marker(impl, sink, 0) != 0) return -1;
    impl->pending_list_quote_blank_indent = 0;
    ansi_reset_line_output_state(impl);
    return ansi_emit_raw_newline(impl, sink);
}

int ansi_write_newline(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_flush_word(impl, sink) != 0) {
        return -1;
    }
    return ansi_emit_plain_newline(impl, sink);
}

static void ansi_update_source_output_state(mdf_impl *impl, mdf_text_view text, int terminal_wrap)
{
    const char *data;
    size_t i;

    data = text.parts[1].len == 0 && text.parts[0].data ?
           text.parts[0].data + text.parts[0].offset : NULL;
    i = 0;
    while (i < text.len) {
        unsigned long cp;
        size_t adv;
        int width;

        if (data && (unsigned char)data[i] >= 0x20 && (unsigned char)data[i] < 0x7f) {
            cp = (unsigned char)data[i];
            adv = 1;
            width = 1;
        } else {
            adv = ansi_source_decode(impl, text, i, &cp);
            if (adv == 0) break;
            width = (int)utf8_display_width(cp);
        }
        if (terminal_wrap && width > 0 && impl->ansi_col + width > impl->opts.width) {
            impl->ansi_col = 0;
            impl->ansi_soft_wrap_line = 1;
            impl->ansi_pending_left_margin = 0;
            impl->ansi_line_has_space = 0;
        }
        impl->ansi_col += width;
        if (cp == ' ') {
            impl->ansi_line_has_space = 1;
        }
        i += adv;
    }
    if (i) impl->ansi_prev_char = data ? data[i - 1] : (char)ansi_source_byte(impl, text, i - 1);
}

static void ansi_update_visible_source_state(mdf_impl *impl, mdf_text_view text)
{
    ansi_update_source_output_state(impl, text, ansi_terminal_link_wrap(impl) &&
                                    (impl->ansi_soft_wrap_line || ansi_source_is_url_like(impl, text)));
}

static void ansi_update_output_state(mdf_impl *impl, const char *src, size_t len, int terminal_wrap)
{
    ansi_update_source_output_state(impl, mdf_text_memory(src, len), terminal_wrap);
}

void ansi_update_visible_output_state(mdf_impl *impl, const char *src, size_t len)
{
    ansi_update_output_state(impl, src, len, ansi_terminal_link_wrap(impl) &&
                            (impl->ansi_soft_wrap_line || ansi_word_is_url_like(src, len)));
}

static void ansi_update_url_output_state(mdf_impl *impl, const char *src, size_t len)
{
    ansi_update_output_state(impl, src, len, ansi_terminal_link_wrap(impl));
}

static int ansi_append_text(mdf_impl *impl, mdf_text_view text)
{
    const char *data;
    size_t offset;
    size_t count;

    offset = 0;
    while (offset < text.len) {
        count = text.len - offset;
        data = mdf_text_read(impl, text, offset, &count);
        if (count == 0 || mdf_emit_buffer_append(impl, data, count) != 0) return -1;
        offset += count;
    }
    return 0;
}

/* Replay already composed decisions without introducing style/layout work at
 * storage boundaries. Prefix bytes belong only to the first emission. */
static int ansi_emit_raw_source(mdf_impl *impl, mdf_sink *sink, int reset,
                                const char *prefix, mdf_text_view text)
{
    size_t off;
    size_t count;
    unsigned long cp;

    off = 0;
    do {
        count = text.len - off;
        if (count > 4096) count = 4096;
        while (count > 0 && off + count < text.len &&
               utf8_continuation_byte((char)ansi_source_byte(impl, text, off + count))) count--;
        if (count == 0 && off < text.len) count = ansi_source_decode(impl, text, off, &cp);
        if (mdf_emit_buffer_reset(impl) != 0 ||
            (off == 0 && reset && mdf_emit_buffer_append_cstr(impl, "\033[0m") != 0) ||
            (off == 0 && prefix != NULL && mdf_emit_buffer_append_cstr(impl, prefix) != 0) ||
            ansi_append_text(impl, mdf_text_slice(text, off, count)) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
        off += count;
    } while (off < text.len);
    return 0;
}

static int ansi_emit_attached_sources(mdf_impl *impl, mdf_sink *sink,
                                      mdf_text_view first, const char *style, mdf_text_view second,
                                      int terminal_url)
{
    const char *leading;
    int leading_reset;
    int quote;
    int file_backed;

    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    /* A terminal URL may cross several decisions. Apply enclosing styles
     * before its first byte, never between the visible pieces. */
    leading_reset = MDF_ANSI_STYLED(impl) && impl->ansi_pending_style_reset;
    leading = NULL;
    quote = 0;
    if (terminal_url && MDF_ANSI_STYLED(impl)) {
        if (impl->heading_open && (impl->heading_style_pending_prefix || impl->heading_style_suspended)) {
            leading = ansi_heading_style(impl, impl->heading_level);
        } else if ((!impl->quote_text_open || leading_reset) && ansi_quote_text_active(impl)) {
            leading = mdf_theme_quote_text(impl);
            quote = 1;
        }
    }
    if (!MDF_ANSI_STYLED(impl)) style = NULL;
    file_backed = (first.parts[0].word != NULL && first.parts[0].word->file != NULL) ||
                  (second.parts[0].word != NULL && second.parts[0].word->file != NULL);
    if (file_backed && first.len + second.len > impl->word_memory_limit) {
        if ((first.len > 0 && ansi_emit_raw_source(impl, sink, leading_reset, leading, first) != 0) ||
            ansi_emit_raw_source(impl, sink, first.len == 0 && leading_reset,
                                 first.len == 0 ? leading : style, second) != 0) return -1;
    } else {
        if (mdf_emit_buffer_reset(impl) != 0 ||
            (leading_reset && mdf_emit_buffer_append_cstr(impl, "\033[0m") != 0) ||
            (leading != NULL && mdf_emit_buffer_append_cstr(impl, leading) != 0) ||
            ansi_append_text(impl, first) != 0 ||
            (style != NULL && mdf_emit_buffer_append_cstr(impl, style) != 0) ||
            ansi_append_text(impl, second) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    }
    if (leading_reset) impl->ansi_pending_style_reset = 0;
    if (leading_reset || quote) impl->quote_text_open = quote;
    if (leading != NULL && impl->heading_open) {
        impl->heading_style_pending_prefix = 0;
        impl->heading_style_suspended = 0;
    }
    if (terminal_url) {
        ansi_update_source_output_state(impl, first, 1);
        ansi_update_source_output_state(impl, second, 1);
    }
    return 0;
}


static int ansi_emit_visible_source(mdf_impl *impl, mdf_sink *sink, mdf_text_view text, int is_url)
{
    const char *reset;
    const char *quote_text;
    size_t reset_len;
    size_t quote_text_len;
    int first;
    int direct;
    int has_style_transition;
    const char *src;
    size_t len;

    len = text.len;
    direct = text.parts[1].len == 0 && text.parts[0].data != NULL;
    src = direct ? text.parts[0].data + text.parts[0].offset : NULL;

    if (len == 0) {
        return 0;
    }
    first = ansi_source_byte(impl, text, 0);
    if (first != '\n' && ansi_ensure_left_margin(impl, sink) != 0) {
        return -1;
    }
    if (first != '\n' && ansi_reopen_osc8_link_if_needed(impl, sink) != 0) {
        return -1;
    }
    if (!MDF_ANSI_STYLED(impl)) {
        impl->heading_style_pending_prefix = 0;
        impl->ansi_pending_inline_style = NULL;
        impl->ansi_pending_style_reset = 0;
        impl->ansi_pending_attached_style = NULL;
    }
    reset = "";
    reset_len = 0;
    if (impl->ansi_pending_style_reset && MDF_ANSI_STYLED(impl)) {
        reset = "\033[0m";
        reset_len = 4;
        impl->quote_text_open = 0;
    }
    quote_text = "";
    quote_text_len = 0;
    if (ansi_quote_text_active(impl) &&
        (impl->ansi_col == ansi_current_prefix_width(impl) ||
         impl->ansi_col + 1 == ansi_current_prefix_width(impl)) &&
        len > 0 &&
        first == ' ') {
        if (mdf_emit_all(impl, sink, " ", 1) != 0) {
            return -1;
        }
        ansi_update_visible_output_state(impl, " ", 1);
        return ansi_emit_visible_source(impl, sink, mdf_text_slice(text, 1, len - 1), is_url);
    }
    if (!impl->quote_text_open &&
        impl->heading_style_pending_prefix == 0 &&
        impl->ansi_pending_inline_style == NULL &&
        (impl->ansi_active_inline_style == NULL ||
         impl->ansi_pending_style_reset ||
         (len > 0 && (first == ':' || first == ';' || first == ',' ||
                      first == '.' || first == '!' || first == '?'))) &&
        ansi_quote_text_active(impl)) {
        quote_text = mdf_theme_quote_text(impl);
        quote_text_len = strlen(quote_text);
    }
    has_style_transition = (impl->heading_style_pending_prefix && MDF_ANSI_STYLED(impl)) ||
                           (impl->ansi_pending_inline_style != NULL && MDF_ANSI_STYLED(impl)) ||
                           reset_len > 0 || quote_text_len > 0;
    if (has_style_transition || !direct) {
        const char *style;
        const char *inline_style;
        size_t style_len;
        size_t inline_style_len;

        style = (impl->heading_style_pending_prefix && MDF_ANSI_STYLED(impl)) ? ansi_heading_style(impl, impl->heading_level) : "";
        inline_style = (impl->ansi_pending_inline_style != NULL && MDF_ANSI_STYLED(impl)) ? impl->ansi_pending_inline_style : "";
        style_len = strlen(style);
        inline_style_len = strlen(inline_style);
        if (mdf_emit_buffer_reset(impl) != 0 ||
            mdf_emit_buffer_append(impl, reset, reset_len) != 0 ||
            mdf_emit_buffer_append(impl, style, style_len) != 0 ||
            mdf_emit_buffer_append(impl, inline_style, inline_style_len) != 0 ||
            mdf_emit_buffer_append(impl, quote_text, quote_text_len) != 0 ||
            (direct ? mdf_emit_buffer_append(impl, src, len) : ansi_append_text(impl, text)) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        /* Reading a spool needs the emission buffer even for plain bytes.
         * That storage detail must not consume a pending enclosing style. */
        if (has_style_transition) {
            impl->heading_style_pending_prefix = 0;
            impl->ansi_pending_inline_style = NULL;
            if (inline_style_len > 0) {
                impl->ansi_active_inline_style = inline_style;
            }
            impl->ansi_pending_style_reset = 0;
            impl->ansi_pending_attached_style = NULL;
            impl->quote_text_open = quote_text_len > 0;
        }
        if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    } else {
        if (mdf_emit_all(impl, sink, src, len) != 0) {
            return -1;
        }
    }
    ansi_update_source_output_state(impl, text, ansi_terminal_link_wrap(impl) &&
                                    (is_url || impl->ansi_soft_wrap_line ||
                                     ansi_source_is_url_like(impl, text)));
    return 0;
}

int ansi_emit_visible_chunk(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len)
{
    return ansi_emit_visible_source(impl, sink, mdf_text_memory(src, len), 0);
}


static int ansi_emit_styled_source_chunk(mdf_impl *impl, mdf_sink *sink, const char *style, mdf_text_view text, int is_url)
{
    size_t style_len;
    const char *reset;
    const char *quote_text;
    size_t reset_len;
    size_t quote_text_len;
    size_t len;
    int first;

    len = text.len;
    first = len > 0 ? ansi_source_byte(impl, text, 0) : 0;

    if (len > 0 && first != '\n' && ansi_ensure_left_margin(impl, sink) != 0) {
        return -1;
    }
    if (len > 0 && first != '\n' && ansi_reopen_osc8_link_if_needed(impl, sink) != 0) {
        return -1;
    }
    if ((style == NULL || style[0] == '\0' || !MDF_ANSI_STYLED(impl)) &&
        !impl->ansi_pending_style_reset &&
        !impl->quote_text_open) {
        return ansi_emit_visible_source(impl, sink, text, is_url);
    }
    reset = "";
    reset_len = 0;
    if ((impl->ansi_pending_style_reset || impl->quote_text_open) && MDF_ANSI_STYLED(impl)) {
        reset = "\033[0m";
        reset_len = 4;
    }
    if (impl->ansi_pending_inline_style != NULL && style == NULL) {
        style = impl->ansi_pending_inline_style;
    }
    style_len = (style == NULL || !MDF_ANSI_STYLED(impl)) ? 0 : strlen(style);
    if (style_len == 0 && reset_len == 0) {
        return ansi_emit_visible_source(impl, sink, text, is_url);
    }
    quote_text = "";
    quote_text_len = 0;
    if (reset_len > 0 && style_len == 0 && len > 0 && first != ' ' && ansi_quote_text_active(impl)) {
        quote_text = mdf_theme_quote_text(impl);
        quote_text_len = strlen(quote_text);
    }
    if (style_len > 0) {
        impl->heading_style_pending_prefix = 0;
    }
    {
        if (mdf_emit_buffer_reset(impl) != 0 ||
            mdf_emit_buffer_append(impl, reset, reset_len) != 0 ||
            mdf_emit_buffer_append(impl, style, style_len) != 0 ||
            mdf_emit_buffer_append(impl, quote_text, quote_text_len) != 0 ||
            ansi_append_text(impl, text) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        impl->ansi_pending_style_reset = 0;
        if (style == impl->ansi_pending_inline_style) {
            impl->ansi_pending_inline_style = NULL;
        }
        if (reset_len > 0) {
            impl->ansi_pending_attached_style = NULL;
        }
        impl->quote_text_open = quote_text_len > 0;
        if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    }
    ansi_update_source_output_state(impl, text, ansi_terminal_link_wrap(impl) &&
                                    (is_url || impl->ansi_soft_wrap_line ||
                                     ansi_source_is_url_like(impl, text)));
    return 0;
}

int ansi_emit_styled_visible_chunk(mdf_impl *impl, mdf_sink *sink, const char *style, const char *src, size_t len)
{
    return ansi_emit_styled_source_chunk(impl, sink, style, mdf_text_memory(src, len), 0);
}

/* A decided file-backed word is replayed through the same emission surface.
 * Chunk edges are storage edges, never new syntax or wrapping decisions. */
static int ansi_emit_text(mdf_impl *impl, mdf_sink *sink, mdf_text_view text, const char *style, int is_url)
{
    size_t off;
    size_t count;
    size_t budget;
    size_t adv;
    unsigned long cp;
    int result;

    budget = impl->word_memory_limit;
    if (budget > 4096) budget = 4096;
    if (text.parts[1].len == 0 && text.parts[0].data != NULL)
        return style == NULL ? ansi_emit_visible_source(impl, sink, text, is_url) :
                               ansi_emit_styled_source_chunk(impl, sink, style, text, is_url);
    if (ansi_terminal_link_wrap(impl) && ansi_source_is_url_like(impl, text)) is_url = 1;
    result = 0;
    off = 0;
    while (off < text.len) {
        count = text.len - off;
        if (count > budget) count = budget;
        while (count > 0 && off + count < text.len &&
               utf8_continuation_byte((char)ansi_source_byte(impl, text, off + count))) count--;
        if (count == 0) {
            adv = ansi_source_decode(impl, text, off, &cp);
            count = adv == 0 ? 1 : adv;
        }
        if (off == 0 && style != NULL)
            result = ansi_emit_styled_source_chunk(impl, sink, style,
                                                   mdf_text_slice(text, off, count), is_url);
        else if (off == 0)
            result = ansi_emit_visible_source(impl, sink, mdf_text_slice(text, off, count), is_url);
        else {
            result = ansi_emit_raw_source(impl, sink, 0, NULL, mdf_text_slice(text, off, count));
            if (result == 0)
                ansi_update_source_output_state(impl, mdf_text_slice(text, off, count),
                    ansi_terminal_link_wrap(impl) && (is_url || impl->ansi_soft_wrap_line));
        }
        if (result != 0) break;
        off += count;
    }
    return result;
}

int ansi_emit_styled_prefix(mdf_impl *impl, mdf_sink *sink, const char *style)
{
    if (ansi_ensure_left_margin(impl, sink) != 0) {
        return -1;
    }
    if (ansi_emit_pending_style_reset(impl, sink) != 0) {
        return -1;
    }
    if (ansi_close_quote_text(impl, sink) != 0) {
        return -1;
    }
    if (style == NULL || style[0] == '\0' || !MDF_ANSI_STYLED(impl)) {
        return 0;
    }
    impl->heading_style_pending_prefix = 0;
    return mdf_emit_cstr(impl, sink, style);
}

/* The parser has already decided the style boundary. Keep the same
 * text, reset, suffix order for ordinary words and terminal URLs. */
static int ansi_emit_reset_chunk(mdf_impl *impl, mdf_sink *sink, const char *style,
                                 mdf_text_view text, mdf_text_view suffix, int terminal_url)
{
    size_t style_len;
    size_t prefix_reset_len;
    size_t reset_len;
    const char *quote_text;
    size_t quote_text_len;

    style_len = (style == NULL || !MDF_ANSI_STYLED(impl)) ? 0 : strlen(style);
    prefix_reset_len = style_len && impl->quote_text_open ? 4 : 0;
    reset_len = MDF_ANSI_STYLED(impl) ? 4 : 0;
    quote_text = "";
    if (suffix.len && ansi_source_byte(impl, suffix, 0) != ' ' && reset_len && ansi_quote_text_active(impl))
        quote_text = mdf_theme_quote_text(impl);
    quote_text_len = strlen(quote_text);
    if (text.len && ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if ((text.len && !text.parts[0].data) || (suffix.len && !suffix.parts[0].data)) {
        if ((prefix_reset_len && mdf_emit_cstr(impl, sink, "\033[0m") != 0) ||
            ansi_emit_raw_source(impl, sink, 0, style_len ? style : NULL, text) != 0 ||
            (reset_len && mdf_emit_cstr(impl, sink, "\033[0m") != 0) ||
            (suffix.len && ansi_emit_raw_source(impl, sink, 0, quote_text, suffix) != 0)) return -1;
    } else {
        if (mdf_emit_buffer_reset(impl) != 0) return -1;
        if ((prefix_reset_len && mdf_emit_buffer_append(impl, "\033[0m", prefix_reset_len) != 0) ||
            (style_len && mdf_emit_buffer_append(impl, style, style_len) != 0) ||
            ansi_append_text(impl, text) != 0 ||
            (reset_len && mdf_emit_buffer_append(impl, "\033[0m", reset_len) != 0) ||
            mdf_emit_buffer_append(impl, quote_text, quote_text_len) != 0 ||
            ansi_append_text(impl, suffix) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    }
    if (style_len) impl->heading_style_pending_prefix = 0;
    impl->quote_text_open = quote_text_len > 0;
    if (terminal_url) {
        ansi_update_source_output_state(impl, text, 1);
        ansi_update_source_output_state(impl, suffix, 1);
    } else {
        ansi_update_visible_source_state(impl, text);
        ansi_update_visible_source_state(impl, suffix);
    }
    return 0;
}

/* A layout word may contain several addresses separated by Unicode
 * spaces. A hard break is only possible in ordinary text. Scan up to
 * that break, keeping the terminal's cursor through the address. */
static size_t ansi_terminal_row_bytes(mdf_impl *impl, mdf_text_view text, size_t lead, int address)
{
    size_t off;
    int col;

    col = impl->ansi_col + ansi_left_margin_due(impl);
    if (lead) {
        size_t split;
        int limit;

        limit = ansi_url_first_chunk_limit(impl, ansi_word_content_limit(impl));
        split = ansi_source_rune_split(impl, mdf_text_slice(text, 0, lead), limit);
        if (split && split < lead) return split;
    }
    if (address && !text.parts[1].len && text.parts[0].word &&
        !text.parts[0].word->previous_url && !text.parts[0].word->emitted_url) return text.len;
    if (lead) col += (int)ansi_source_columns(impl, mdf_text_slice(text, 0, lead));
    off = lead;
    while (off < text.len) {
        unsigned long cp;
        size_t adv;
        int width;

        adv = ansi_source_marked_rune(impl, text, off, &cp);
        if (!adv) break;
        width = (int)utf8_display_width(cp);
        if (width && col + width > impl->opts.width) {
            if (!address && off) return off;
            col = 0;
        }
        col += width;
        off += adv;
        /* With no continuation prefix to restore, a nonbreaking suffix
         * stays joined under terminal wrap. &nbsp; is a visible space. */
        if (address && (cp == ' ' || cp == 0xa0 || cp == 0x202f) &&
            !impl->opts.margin_left && !ansi_continuation_prefix_width(impl)) continue;
        if (mdf_unicode_is_whitespace(cp) || cp == 0x85 || cp == 0x2028 || cp == 0x2029)
            address = ansi_piece_url_prefix(impl, mdf_text_slice(text, off, text.len - off)) != 0;
    }
    return text.len;
}

enum ansi_terminal_style { ANSI_TERMINAL_UNIFORM, ANSI_TERMINAL_RESET, ANSI_TERMINAL_ATTACH };

/* Split views, never the underlying word. A style change inside a row
 * stays in the same sink write, even when the next row needs a margin. */
static int ansi_emit_terminal_rows(mdf_impl *impl, mdf_sink *sink, mdf_text_view first,
                                   const char *style, mdf_text_view second, enum ansi_terminal_style change)
{
    mdf_text_view word;
    size_t lead;
    int address;

    address = 1;
    if (mdf_text_join(&word, first, second) != 0) return -1;
    lead = change == ANSI_TERMINAL_ATTACH && !ansi_word_contains_url(&impl->word) ?
           first.len + ansi_url_lead(second) : ansi_url_lead(first);
    while (word.len) {
        size_t split;
        const char *row_style;

        split = ansi_terminal_row_bytes(impl, word, lead, address);
        row_style = change == ANSI_TERMINAL_ATTACH ? NULL : style;
        if (change != ANSI_TERMINAL_UNIFORM && split >= first.len) {
            mdf_text_view tail;

            tail = mdf_text_slice(second, 0, split - first.len);
            if (change == ANSI_TERMINAL_RESET) {
                if (ansi_emit_reset_chunk(impl, sink, style, first, tail, 1) != 0) return -1;
                style = NULL;
            } else if (ansi_emit_attached_sources(impl, sink, first, style, tail, 1) != 0) return -1;
            change = ANSI_TERMINAL_UNIFORM;
            row_style = style;
        } else {
            if (ansi_emit_text(impl, sink, mdf_text_slice(word, 0, split), row_style, split > lead) != 0) return -1;
            if (change != ANSI_TERMINAL_UNIFORM) first = mdf_text_slice(first, split, first.len - split);
        }
        if (split == word.len) break;
        if (row_style && *row_style && MDF_ANSI_STYLED(impl)) impl->ansi_pending_style_reset = 1;
        if (ansi_emit_newline(impl, sink) != 0) return -1;
        word = mdf_text_slice(word, split, word.len - split);
        address = split < lead;
        lead = address ? lead - split : 0;
    }
    return 0;
}

static int ansi_emit_terminal_word(mdf_impl *impl, mdf_sink *sink, mdf_text_view text, const char *style)
{
    return ansi_emit_terminal_rows(impl, sink, text, style, mdf_text_memory(NULL, 0), ANSI_TERMINAL_UNIFORM);
}

static int ansi_emit_styled_source_reset_suffix(mdf_impl *impl, mdf_sink *sink, const char *style,
                                               mdf_text_view text, mdf_text_view suffix)
{
    if (ansi_terminal_link_wrap(impl) && ansi_source_is_url_like(impl, text))
        return ansi_emit_terminal_rows(impl, sink, text, style, suffix, ANSI_TERMINAL_RESET);
    return ansi_emit_reset_chunk(impl, sink, style, text, suffix, 0);
}

static int ansi_write_word_byte(mdf_impl *impl, mdf_sink *sink, char c)
{
    /* A mandatory quote prefix can already exceed the width. The
     * final byte of a split word must advance on that same row. */
    if (!impl->ansi_flushing_word && !impl->in_pre && impl->opts.width > 0 && !utf8_continuation_byte(c) &&
        impl->ansi_col > impl->opts.width && impl->ansi_col > ansi_current_rendered_prefix_width(impl)) {
        if (ansi_emit_newline(impl, sink) != 0) return -1;
    }
    return ansi_emit_visible_chunk(impl, sink, &c, 1);
}

int ansi_write_spaces(mdf_impl *impl, mdf_sink *sink, size_t count)
{
    static const char spaces[] =
        "                                                                ";

    if (count > 0 && ansi_ensure_left_margin(impl, sink) != 0) {
        return -1;
    }
    while (count > 0) {
        size_t chunk;

        chunk = count;
        if (chunk > sizeof(spaces) - 1) {
            chunk = sizeof(spaces) - 1;
        }
        if (mdf_emit_all(impl, sink, spaces, chunk) != 0) {
            return -1;
        }
        impl->ansi_col += (int)chunk;
        impl->ansi_prev_char = ' ';
        impl->ansi_line_has_space = 1;
        count -= chunk;
    }
    return 0;
}

typedef struct ansi_pending_emit_sink {
    mdf_impl *impl;
    int oom;
} ansi_pending_emit_sink;

static int ansi_pending_emit_append(mdf_impl *impl, const char *src, size_t len)
{
    char *next;
    size_t *next_offsets;
    size_t need;
    size_t cap;

    if (len == 0) {
        return 0;
    }
    if (len > ((size_t)-1) - impl->ansi_pending_emit_len) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    need = impl->ansi_pending_emit_len + len;
    if (need > impl->ansi_pending_emit_cap) {
        cap = impl->ansi_pending_emit_cap == 0 ? 32 : impl->ansi_pending_emit_cap;
        while (cap < need) {
            if (cap > ((size_t)-1) / 2) {
                cap = need;
                break;
            }
            cap *= 2;
        }
        next = (char *)mdf_realloc_mem(&impl->allocator,
                                       impl->ansi_pending_emit,
                                       impl->ansi_pending_emit_cap,
                                       cap);
        if (next == NULL) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        impl->ansi_pending_emit = next;
        impl->ansi_pending_emit_cap = cap;
    }
    memcpy(impl->ansi_pending_emit + impl->ansi_pending_emit_len, src, len);
    impl->ansi_pending_emit_len += len;
    if (impl->ansi_pending_emit_offsets_len == impl->ansi_pending_emit_offsets_cap) {
        cap = impl->ansi_pending_emit_offsets_cap == 0 ? 8 : impl->ansi_pending_emit_offsets_cap * 2;
        next_offsets = (size_t *)mdf_realloc_mem(&impl->allocator,
                                                 impl->ansi_pending_emit_offsets,
                                                 impl->ansi_pending_emit_offsets_cap * sizeof(impl->ansi_pending_emit_offsets[0]),
                                                 cap * sizeof(impl->ansi_pending_emit_offsets[0]));
        if (next_offsets == NULL) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        impl->ansi_pending_emit_offsets = next_offsets;
        impl->ansi_pending_emit_offsets_cap = cap;
    }
    impl->ansi_pending_emit_offsets[impl->ansi_pending_emit_offsets_len++] = impl->ansi_pending_emit_len;
    impl->ansi_pending_emit_valid = 1;
    return 0;
}

/* Extend the current pending decision without creating another sink write.
 * Attached punctuation is part of the preceding code, link, or URL decision. */
static int ansi_pending_emit_append_attached(mdf_impl *impl, const char *src, size_t len)
{
    size_t offset_count;

    offset_count = impl->ansi_pending_emit_offsets_len;
    if (ansi_pending_emit_append(impl, src, len) != 0) {
        return -1;
    }
    if (offset_count > 0) {
        impl->ansi_pending_emit_offsets_len = offset_count;
        impl->ansi_pending_emit_offsets[offset_count - 1] = impl->ansi_pending_emit_len;
    }
    return 0;
}

static int ansi_pending_emit_write(void *userdata, const char *src, size_t len)
{
    ansi_pending_emit_sink *pending;

    pending = (ansi_pending_emit_sink *)userdata;
    if (ansi_pending_emit_append(pending->impl, src, len) != 0) {
        pending->oom = 1;
        return -1;
    }
    return 0;
}

static int ansi_pending_emit_line_cols(mdf_impl *impl)
{
    size_t i;
    int cols;
    int esc;

    cols = impl->ansi_pending_emit_start_col;
    esc = 0;
    i = 0;
    while (i < impl->ansi_pending_emit_len) {
        unsigned long cp;
        size_t adv;
        unsigned char ch;

        ch = (unsigned char)impl->ansi_pending_emit[i];
        if (esc) {
            if ((ch >= 'A' && ch <= 'Z') ||
                (ch >= 'a' && ch <= 'z') ||
                ch == '\\') {
                esc = 0;
            }
            i++;
            continue;
        }
        if (ch == 0x1b) {
            esc = 1;
            i++;
            continue;
        }
        if (ch == '\n') {
            cols = 0;
            i++;
            continue;
        }
        adv = utf8_decode_codepoint(impl->ansi_pending_emit + i,
                                    impl->ansi_pending_emit_len - i,
                                    &cp);
        if (adv == 0) {
            break;
        }
        cols += (int)utf8_display_width(cp);
        i += adv;
    }
    return cols;
}

static void ansi_pending_emit_clear_output(mdf_impl *impl)
{
    impl->ansi_pending_emit_valid = 0;
    impl->ansi_pending_emit_len = 0;
    impl->ansi_pending_emit_offsets_len = 0;
    impl->ansi_pending_emit_start_col = 0;
    impl->ansi_pending_emit_leading_space = 0;
    impl->ansi_link_tail_leading_space_len = 0;
    impl->ansi_link_tail_leading_space_cols = 0;
}

static void ansi_pending_emit_clear(mdf_impl *impl)
{
    ansi_pending_emit_clear_output(impl);
    impl->ansi_pending_link_len = 0;
    impl->ansi_pending_link_kind = 0;
    impl->ansi_pending_code_len = 0;
    impl->ansi_pending_code_valid = 0;
}

static int ansi_pending_code_store(mdf_impl *impl, const char *code, size_t code_len)
{
    char *next;

    if (code_len > impl->ansi_pending_code_cap) {
        next = (char *)mdf_realloc_mem(&impl->allocator,
                                       impl->ansi_pending_code,
                                       impl->ansi_pending_code_cap,
                                       code_len);
        if (next == NULL) {
            return -1;
        }
        impl->ansi_pending_code = next;
        impl->ansi_pending_code_cap = code_len;
    }
    if (code_len > 0 && code != impl->ansi_pending_code) {
        memcpy(impl->ansi_pending_code, code, code_len);
    }
    impl->ansi_pending_code_len = code_len;
    return 0;
}

static void ansi_capture_pending_state(mdf_impl *impl, mdf_ansi_pending_state *state);
static void ansi_restore_pending_state(mdf_impl *impl, const mdf_ansi_pending_state *state);

static int ansi_pending_link_store(mdf_impl *impl,
                                   const char *url,
                                   size_t url_len,
                                   int kind)
{
    char *next;

    if (url_len > impl->ansi_pending_link_cap) {
        next = (char *)mdf_realloc_mem(&impl->allocator,
                                       impl->ansi_pending_link,
                                       impl->ansi_pending_link_cap,
                                       url_len);
        if (next == NULL) {
            return -1;
        }
        impl->ansi_pending_link = next;
        impl->ansi_pending_link_cap = url_len;
    }
    if (url_len > 0 && url != impl->ansi_pending_link) {
        memcpy(impl->ansi_pending_link, url, url_len);
    }
    impl->ansi_pending_link_len = url_len;
    impl->ansi_pending_link_kind = kind;
    /* The retained bytes begin at this committed cursor.  A link label or
     * separator may already have reached the sink. */
    impl->ansi_pending_emit_start_col = impl->ansi_col;
    ansi_capture_pending_state(impl, &impl->ansi_pending_link_state);
    return 0;
}

static int ansi_flush_pending_emit(mdf_impl *impl, mdf_sink *sink)
{
    size_t i;
    size_t start;
    char prev;

    if (!impl->ansi_pending_emit_valid || impl->ansi_pending_emit_len == 0) {
        ansi_pending_emit_clear(impl);
        return 0;
    }
    /* The pending output has already advanced the cursor. Its last
     * character follows the margin, so padding must not replace it.
     * Otherwise a space after a wrapped (url) is emitted as a second
     * space before the next word has been measured. */
    prev = impl->ansi_prev_char;
    if (ansi_ensure_left_margin(impl, sink) != 0) {
        ansi_pending_emit_clear(impl);
        return -1;
    }
    impl->ansi_prev_char = prev;
    start = 0;
    for (i = 0; i < impl->ansi_pending_emit_offsets_len; i++) {
        size_t end;

        end = impl->ansi_pending_emit_offsets[i];
        if (end > impl->ansi_pending_emit_len || end < start) {
            ansi_pending_emit_clear(impl);
            return -1;
        }
        if (end > start &&
            mdf_emit_all(impl, sink, impl->ansi_pending_emit + start, end - start) != 0) {
            ansi_pending_emit_clear(impl);
            return -1;
        }
        start = end;
    }
    if (start < impl->ansi_pending_emit_len &&
        mdf_emit_all(impl, sink, impl->ansi_pending_emit + start, impl->ansi_pending_emit_len - start) != 0) {
        ansi_pending_emit_clear(impl);
        return -1;
    }
    ansi_pending_emit_clear(impl);
    return 0;
}

static int ansi_flush_pending_code_emit(mdf_impl *impl, mdf_sink *sink)
{
    return ansi_flush_pending_emit(impl, sink);
}

static int ansi_pending_code_can_move_to_continuation(mdf_impl *impl, int code_cols)
{
    size_t text_start;
    size_t i;
    int has_space;

    text_start = impl->ansi_pending_emit_leading_space ? 1 : 0;
    has_space = 0;
    i = text_start;
    while (i < impl->ansi_pending_emit_len) {
        unsigned char ch;

        ch = (unsigned char)impl->ansi_pending_emit[i];
        if (ch == '\033' && i + 1 < impl->ansi_pending_emit_len &&
            impl->ansi_pending_emit[i + 1] == '[') {
            i += 2;
            while (i < impl->ansi_pending_emit_len &&
                   (impl->ansi_pending_emit[i] < '@' || impl->ansi_pending_emit[i] > '~')) {
                i++;
            }
            if (i < impl->ansi_pending_emit_len) {
                i++;
            }
            continue;
        }
        if (ch == ' ') {
            has_space = 1;
        }
        i++;
    }
    if (impl->opts.width <= 0 ||
        impl->ansi_pending_emit_len == 0 ||
        code_cols < 8 ||
        (has_space && impl->list_item_open) ||
        memchr(impl->ansi_pending_emit, '\n', impl->ansi_pending_emit_len) != NULL) {
        return 0;
    }
    return code_cols + 1 <= ansi_word_content_limit(impl);
}

static int ansi_emit_pending_code_with_punct_on_continuation(mdf_impl *impl, mdf_sink *sink, char c, int code_cols)
{
    size_t start;
    const char *outer;
    int saved_reset;
    int emitted_newline;
    int pending_starts_newline;

    start = impl->ansi_pending_emit_leading_space ? 1 : 0;
    outer = impl->inline_mode == 5 ? impl->ansi_pending_inline_style : NULL;
    saved_reset = impl->ansi_pending_style_reset;
    pending_starts_newline = start < impl->ansi_pending_emit_len &&
                              impl->ansi_pending_emit[start] == '\n';
    emitted_newline = 0;
    impl->ansi_pending_style_reset = 0;
    if (!pending_starts_newline &&
        impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
        impl->ansi_prev_char != ' ') {
        if (ansi_emit_newline(impl, sink) != 0) {
            impl->ansi_pending_style_reset = saved_reset;
            return -1;
        }
        emitted_newline = 1;
    }
    if (saved_reset && MDF_ANSI_STYLED(impl)) {
        if (ansi_pending_emit_append(impl, "\033[0m", 4) != 0) {
            mdf_impl_mark_oom(impl);
            ansi_pending_emit_clear(impl);
            return -1;
        }
    }
    if (outer) {
        if (ansi_pending_emit_append(impl, outer, strlen(outer)) != 0) return -1;
        impl->ansi_active_inline_style = outer;
        impl->ansi_pending_inline_style = NULL;
    }
    if (ansi_pending_emit_append(impl, &c, 1) != 0) {
        mdf_impl_mark_oom(impl);
        ansi_pending_emit_clear(impl);
        return -1;
    }
    if (start < impl->ansi_pending_emit_len &&
        impl->ansi_pending_emit[start] == '\n') {
        size_t probe;

        probe = start + 1;
        while (probe < impl->ansi_pending_emit_len &&
               impl->ansi_pending_emit[probe] == ' ') {
            probe++;
        }
        if (probe < impl->ansi_pending_emit_len &&
            impl->ansi_pending_emit[probe] == '\n') {
            start = probe;
        }
    }
    if (emitted_newline &&
        start < impl->ansi_pending_emit_len &&
        impl->ansi_pending_emit[start] == '\n') {
        start++;
        while (start < impl->ansi_pending_emit_len &&
               impl->ansi_pending_emit[start] == ' ') {
            start++;
        }
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) {
        ansi_pending_emit_clear(impl);
        return -1;
    }
    if (mdf_emit_all(impl, sink, impl->ansi_pending_emit + start, impl->ansi_pending_emit_len - start) != 0) {
        ansi_pending_emit_clear(impl);
        return -1;
    }
    ansi_pending_emit_clear(impl);
    impl->ansi_col += code_cols + 1;
    impl->ansi_prev_char = c;
    impl->ansi_line_has_space = 1;
    return 0;
}

static int ansi_emit_pending_code_with_punct(mdf_impl *impl, mdf_sink *sink, char c)
{
    int replay_chunks;
    int line_cols;
    int code_cols;
    int code_cols_without_leading_space;

    if (!impl->ansi_pending_emit_valid || impl->ansi_pending_emit_len == 0) {
        return 0;
    }
    line_cols = ansi_pending_emit_line_cols(impl);
    code_cols = line_cols - impl->ansi_pending_emit_start_col;
    if (code_cols < 0) {
        code_cols = line_cols;
    }
    code_cols_without_leading_space = code_cols;
    if (impl->ansi_pending_emit_leading_space && code_cols_without_leading_space > 0) {
        code_cols_without_leading_space--;
    }
    /* The pending row already includes the list prefix, if any.
     * Reserving it again detaches punctuation after a dropped indent. */
    if (impl->opts.width > 0 &&
        (line_cols + 1 > impl->opts.width ||
         (!impl->list_item_open && code_cols_without_leading_space + 1 > impl->opts.width - 2))) {
        if (MDF_ANSI_STYLED(impl) &&
            ansi_pending_code_can_move_to_continuation(impl, code_cols_without_leading_space)) {
            return ansi_emit_pending_code_with_punct_on_continuation(impl, sink, c, code_cols_without_leading_space);
        }
        if (ansi_flush_pending_code_emit(impl, sink) != 0) return -1;
        if (ansi_emit_newline(impl, sink) != 0) return -1;
        return ansi_emit_visible_chunk(impl, sink, &c, 1);
    }
    replay_chunks = code_cols != 1 ||
                    impl->ansi_pending_emit_offsets_len > 1 ||
                    memchr(impl->ansi_pending_emit, '\n', impl->ansi_pending_emit_len) != NULL;
    if (replay_chunks) {
        if (ansi_flush_pending_code_emit(impl, sink) != 0) return -1;
        if (impl->ansi_pending_style_reset && MDF_ANSI_STYLED(impl)) {
            if (mdf_emit_buffer_reset(impl) != 0 ||
                mdf_emit_buffer_append(impl, "\033[0m", 4) != 0 ||
                mdf_emit_buffer_append(impl, &c, 1) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            impl->ansi_pending_style_reset = 0;
            if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
        } else if (mdf_emit_all(impl, sink, &c, 1) != 0) {
            return -1;
        }
        impl->ansi_col++;
        impl->ansi_prev_char = c;
        impl->ansi_line_has_space = 1;
        return 0;
    }
    if (impl->ansi_pending_style_reset && MDF_ANSI_STYLED(impl)) {
        if (ansi_pending_emit_append(impl, "\033[0m", 4) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        impl->ansi_pending_style_reset = 0;
    }
    if (ansi_pending_emit_append(impl, &c, 1) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    impl->ansi_col++;
    impl->ansi_prev_char = c;
    impl->ansi_line_has_space = 1;
    if (mdf_emit_all(impl, sink, impl->ansi_pending_emit, impl->ansi_pending_emit_len) != 0) {
        ansi_pending_emit_clear(impl);
        return -1;
    }
    ansi_pending_emit_clear(impl);
    return 0;
}

/* A destination can also be committed by the ordinary word flush
 * when emphasis resumes. Its punctuation window ends with the same
 * output, so never track a second, independently cleared ready flag. */
enum { ANSI_LINK_AUTOLINK = 1, ANSI_LINK_FALLBACK = 2 };

static int ansi_pending_link_is(const mdf_impl *impl, int kind)
{
    return impl->ansi_pending_emit_valid && impl->ansi_pending_link_kind == kind;
}

static int ansi_flush_pending_autolink_emit(mdf_impl *impl, mdf_sink *sink)
{
    if (!ansi_pending_link_is(impl, ANSI_LINK_AUTOLINK)) return 0;
    return ansi_flush_pending_emit(impl, sink);
}

static int ansi_emit_pending_autolink_with_punct(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (!ansi_pending_link_is(impl, ANSI_LINK_AUTOLINK)) {
        return 0;
    }
    if (!ansi_terminal_link_wrap(impl) && !ansi_word_fits_here(impl, 1, 0)) {
        /* Only the pending link can move. If it fills a fresh line too,
         * preserve the whole address and wrap before the punctuation. */
        if (ansi_reflow_pending_link(impl, 1) != 0) return -1;
        if (!ansi_word_fits_here(impl, 1, 0)) {
            if (ansi_flush_pending_autolink_emit(impl, sink) != 0 ||
                ansi_emit_newline(impl, sink) != 0) return -1;
            return ansi_emit_visible_chunk(impl, sink, &c, 1);
        }
    }
    if (impl->ansi_pending_style_reset && MDF_ANSI_STYLED(impl)) {
        if (ansi_pending_emit_append_attached(impl, "\033[0m", 4) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        impl->ansi_pending_style_reset = 0;
        /* Punctuation follows the link inside the surrounding span.
         * Resume its style in this write, before the punctuation. */
        if (impl->ansi_pending_inline_style != NULL) {
            const char *style;

            style = impl->ansi_pending_inline_style;
            if (ansi_pending_emit_append_attached(impl, style, strlen(style)) != 0) return -1;
            impl->ansi_active_inline_style = style;
            impl->ansi_pending_inline_style = NULL;
        }
    }
    if (ansi_pending_emit_append_attached(impl, &c, 1) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) {
        ansi_pending_emit_clear(impl);
        return -1;
    }
    ansi_update_url_output_state(impl, &c, 1);
    impl->ansi_line_has_space = 1;
    return ansi_flush_pending_emit(impl, sink);
}

static int ansi_flush_pending_fallback_emit(mdf_impl *impl, mdf_sink *sink)
{
    if (!ansi_pending_link_is(impl, ANSI_LINK_FALLBACK)) return 0;
    return ansi_flush_pending_emit(impl, sink);
}

static int ansi_emit_fallback_punctuation(mdf_impl *impl, mdf_sink *sink, char c)
{
    /* The cursor already includes the destination, whether it is still
     * pending or a closing emphasis marker just committed it. Only the
     * punctuation can move. Keep terminal autowrap at zero right margin. */
    if (!ansi_terminal_link_wrap(impl) && !ansi_word_fits_here(impl, 1, 0)) {
        if (ansi_flush_pending_fallback_emit(impl, sink) != 0 ||
            ansi_emit_newline(impl, sink) != 0) return -1;
    }
    if (!ansi_pending_link_is(impl, ANSI_LINK_FALLBACK))
        return ansi_emit_visible_source(impl, sink, mdf_text_memory(&c, 1), 1);
    if (ansi_pending_emit_append_attached(impl, &c, 1) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    ansi_update_url_output_state(impl, &c, 1);
    return ansi_flush_pending_fallback_emit(impl, sink);
}

int ansi_emit_quote_prefix(mdf_impl *impl, mdf_sink *sink, size_t prefix_spaces, size_t extra_spaces)
{
    char buf[128];
    size_t off;
    size_t i;

    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    off = 0;
    if (prefix_spaces + extra_spaces + 16 > sizeof(buf)) {
        if (prefix_spaces > 0 && ansi_write_spaces(impl, sink, prefix_spaces) != 0) {
            return -1;
        }
        if (ansi_emit_quote_marker(impl, sink, 1) != 0) return -1;
        if (extra_spaces > 0 && ansi_write_spaces(impl, sink, extra_spaces) != 0) {
            return -1;
        }
        impl->ansi_col += 2;
        impl->ansi_prev_char = ' ';
        impl->ansi_line_has_space = 1;
        return 0;
    }
    for (i = 0; i < prefix_spaces; i++) {
        buf[off++] = ' ';
    }
    if (!MDF_ANSI_STYLED(impl)) {
        memcpy(buf + off, "> ", 2);
        off += 2;
    } else if (strcmp(mdf_theme_quote(impl), "\033[90m") == 0) {
        memcpy(buf + off, "\033[90m>\033[0m ", 11);
        off += 11;
    } else {
        if (off > 0 && mdf_emit_all(impl, sink, buf, off) != 0) return -1;
        if (ansi_emit_quote_marker(impl, sink, 1) != 0) return -1;
        off = 0;
    }
    for (i = 0; i < extra_spaces; i++) {
        buf[off++] = ' ';
    }
    if (mdf_emit_all(impl, sink, buf, off) != 0) {
        return -1;
    }
    impl->ansi_col += (int)(prefix_spaces + 2 + extra_spaces);
    impl->ansi_prev_char = ' ';
    impl->ansi_line_has_space = 1;
    return 0;
}

int ansi_emit_quote_prefix_split(mdf_impl *impl, mdf_sink *sink, size_t prefix_spaces, size_t extra_spaces)
{
    size_t i;

    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    for (i = 0; i < prefix_spaces; i++) {
        if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
        impl->ansi_col++;
    }
    if (!MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, ">") != 0) return -1;
    } else if (ansi_emit_quote_marker(impl, sink, 0) != 0) return -1;
    impl->ansi_col++;
    impl->ansi_prev_char = '>';
    if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
    impl->ansi_col++;
    for (i = 0; i < extra_spaces; i++) {
        if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
        impl->ansi_col++;
    }
    impl->ansi_prev_char = ' ';
    impl->ansi_line_has_space = 1;
    return 0;
}

static int ansi_can_wrap_after_space(mdf_impl *impl, mdf_text_view word)
{
    /* Only a scheme supplies a break before the host. A relative
     * address starts on a fresh line when hard wrapping is required. */
    return ansi_source_url_prefix(impl, word) > sizeof("www.") - 1 &&
           !ansi_source_contains_byte(impl, word, '<') &&
           ansi_source_has_break_before_cols(impl, word, impl->opts.width - impl->ansi_col - 1);
}

static void ansi_clear_final_emphasis(mdf_impl *impl)
{
    impl->ansi_pending_final_emph_style = NULL;
    impl->ansi_pending_final_emph_suffix = 0;
    impl->ansi_pending_final_emph_word_suffix = 0;
    impl->ansi_pending_final_emph_base_len = 0;
}

/* A narrow task can drop its hanging indent. Text that reaches the old
 * indent column is already occupying part of the continuation. */
static int ansi_can_preserve_prefix_line(mdf_impl *impl)
{
    if (impl->ansi_col <= 0 || impl->ansi_col != ansi_current_rendered_prefix_width(impl)) return 0;
    /* A line carrying only quote markers would repeat the same prefix
     * on wrap. List and heading markers can move text onto a hanging indent. */
    if (impl->quote_wrap_active && !impl->ansi_wrap_indent_in_quote) return 1;
    return impl->ansi_col == ansi_current_prefix_width(impl);
}

static int ansi_flush_word_reserved(mdf_impl *impl, mdf_sink *sink, size_t trailing_reserve)
{
    const char *punct_prefix;
    size_t word_cols;
    int wrap;
    int has_utf8;
    int prefix_only_line;
    int preserve_prefix_line;
    const char *final_emph_style;

    punct_prefix = ansi_punct_prefix(impl->ansi_punct_pending);
    if (punct_prefix != NULL) {
        impl->ansi_punct_pending = ANSI_PUNCT_NONE;
        impl->ansi_literal_punct_prefix = 0;
        if (ansi_flush_word_reserved(impl, sink, 0) != 0 ||
            ansi_write_visible_cstr(impl, sink, punct_prefix) != 0) return -1;
    }
    if (impl->ansi_punct_pending == ANSI_PUNCT_SCHEME_SLASH) {
        impl->ansi_punct_pending = ANSI_PUNCT_NONE;
        /* An unfinished scheme-like token ended at :/. Flush the ordinary
         * colon boundary, then emit the retained slash as normal text. */
        if (ansi_flush_word_reserved(impl, sink, 0) != 0 ||
            ansi_write_visible_char(impl, sink, '/') != 0) {
            return -1;
        }
        return ansi_flush_word_reserved(impl, sink, trailing_reserve);
    }
    if (impl->word.len == 0) {
        if (impl->word.truncated || impl->word.emitted) mdf_word_clear(&impl->word);
        impl->ansi_punct_pending = ANSI_PUNCT_NONE;
        if (ansi_flush_pending_code_emit(impl, sink) != 0) {
            return -1;
        }
        return 0;
    }
    if (ansi_flush_pending_code_emit(impl, sink) != 0) {
        return -1;
    }
    impl->ansi_punct_pending = ANSI_PUNCT_NONE;
    final_emph_style = impl->ansi_pending_final_emph_style;
    if (final_emph_style != NULL && !impl->ansi_pending_final_emph_suffix) {
        ansi_clear_final_emphasis(impl);
        if (MDF_ANSI_STYLED(impl) &&
            impl->ansi_active_inline_style != final_emph_style &&
            impl->ansi_pending_inline_style != final_emph_style) {
            impl->ansi_pending_attached_style = final_emph_style;
        }
    }
    word_cols = ansi_pending_word_columns(impl);
    wrap = impl->ansi_col > 0 && !ansi_word_fits_here(impl, word_cols + trailing_reserve, impl->ansi_pending_space);
    prefix_only_line = wrap && !impl->ansi_pending_space && ansi_can_preserve_prefix_line(impl);
    if (impl->ansi_pending_space) {
        int can_split_after_space;
        int no_split_after_space;
        int plain_space;

        no_split_after_space = impl->ansi_pending_space_no_split;
        plain_space = impl->ansi_pending_space_plain;
        impl->ansi_pending_space = 0;
        impl->ansi_pending_space_no_split = 0;
        impl->ansi_pending_space_plain = 0;
        can_split_after_space = ansi_terminal_link_wrap(impl) &&
                                ansi_word_contains_url(&impl->word) &&
                                impl->ansi_col + 1 == ansi_current_rendered_prefix_width(impl);
        if (wrap && !no_split_after_space && ansi_can_wrap_after_space(impl, mdf_text_word(&impl->word))) {
            can_split_after_space = 1;
        }
        if (wrap && !can_split_after_space) {
            if (ansi_emit_newline(impl, sink) != 0) return -1;
        } else {
            if (impl->heading_open && impl->heading_style_suspended && MDF_ANSI_STYLED(impl)) {
                impl->ansi_pending_style_reset = 1;
                impl->heading_style_pending_prefix = 1;
                impl->heading_style_suspended = 0;
            }
            if (ansi_quote_text_active(impl) &&
                impl->ansi_col == ansi_current_prefix_width(impl)) {
                if (mdf_emit_all(impl, sink, " ", 1) != 0) return -1;
                impl->ansi_col++;
                impl->ansi_prev_char = ' ';
                impl->ansi_line_has_space = 1;
            } else if (plain_space) {
                if (mdf_emit_all(impl, sink, " ", 1) != 0) return -1;
                impl->ansi_col++;
                impl->ansi_prev_char = ' ';
                impl->ansi_line_has_space = 1;
            } else if (impl->ansi_pending_style_reset ||
                (MDF_ANSI_STYLED(impl) && impl->ansi_pending_inline_style != NULL)) {
                if (ansi_emit_visible_chunk(impl, sink, " ", 1) != 0) return -1;
            } else if (ansi_write_word_byte(impl, sink, ' ') != 0) return -1;
        }
    } else if (wrap && !prefix_only_line && !(impl->word.emitted_url && ansi_terminal_link_wrap(impl))) {
        if (ansi_emit_newline(impl, sink) != 0) return -1;
    }
    if (impl->heading_open && impl->heading_style_suspended && MDF_ANSI_STYLED(impl)) {
        impl->ansi_pending_style_reset = 1;
        impl->heading_style_pending_prefix = 1;
        impl->heading_style_suspended = 0;
    }
    has_utf8 = impl->word.non_ascii;
    impl->ansi_flushing_word = has_utf8;
    preserve_prefix_line = wrap && ansi_can_preserve_prefix_line(impl);
    if (final_emph_style != NULL && impl->ansi_pending_final_emph_suffix) {
        const char *emit_style;

        if (impl->ansi_pending_final_emph_base_len > impl->word.len) {
            impl->ansi_pending_final_emph_base_len = impl->word.len;
        }
        emit_style = (MDF_ANSI_STYLED(impl) &&
                      impl->ansi_active_inline_style == final_emph_style &&
                      impl->ansi_pending_inline_style != final_emph_style) ? "" : final_emph_style;
        if (!ansi_word_fits_here(impl, word_cols, 0) &&
            !(ansi_terminal_link_wrap(impl) && ansi_word_contains_url(&impl->word))) {
            impl->ansi_active_inline_style = NULL;
            impl->ansi_pending_inline_style = NULL;
            /* Each hard break resets the style, including when the
             * preceding word already activated it on the first line. */
            if (ansi_write_styled_split_source_reset_suffix(impl, sink, final_emph_style,
                    mdf_text_slice(mdf_text_word(&impl->word), 0, impl->ansi_pending_final_emph_base_len),
                    mdf_text_slice(mdf_text_word(&impl->word), impl->ansi_pending_final_emph_base_len, impl->word.len - impl->ansi_pending_final_emph_base_len)) != 0) {
                impl->ansi_flushing_word = 0;
                return -1;
            }
        } else if (ansi_emit_styled_source_reset_suffix(impl, sink, emit_style,
                mdf_text_slice(mdf_text_word(&impl->word), 0, impl->ansi_pending_final_emph_base_len),
                mdf_text_slice(mdf_text_word(&impl->word), impl->ansi_pending_final_emph_base_len, impl->word.len - impl->ansi_pending_final_emph_base_len)) != 0) {
            impl->ansi_flushing_word = 0;
            return -1;
        }
        ansi_clear_final_emphasis(impl);
        impl->ansi_active_inline_style = NULL;
        impl->ansi_pending_inline_style = NULL;
        if (impl->heading_open) {
            impl->heading_style_suspended = 1;
        }
        final_emph_style = NULL;
    } else if (impl->ansi_pending_attached_style != NULL && MDF_ANSI_STYLED(impl)) {
        const char *style;

        style = impl->ansi_pending_attached_style;
        impl->ansi_pending_attached_style = NULL;
        impl->ansi_pending_style_reset = 0;
        if (ansi_word_needs_split(impl, word_cols)) {
            if (ansi_emit_styled_prefix(impl, sink, style) != 0) {
                impl->ansi_flushing_word = 0;
                return -1;
            }
            if (ansi_write_split_source_full_width(impl, sink, mdf_text_word(&impl->word)) != 0) {
                impl->ansi_flushing_word = 0;
                return -1;
            }
        } else if (ansi_emit_text(impl, sink, mdf_text_word(&impl->word), style, 0) != 0) {
            impl->ansi_flushing_word = 0;
            return -1;
        }
        impl->ansi_pending_style_reset = 1;
    } else if (ansi_terminal_link_wrap(impl) &&
               ansi_word_contains_url(&impl->word)) {
        if (ansi_emit_terminal_word(impl, sink, mdf_text_word(&impl->word), NULL) != 0) {
            impl->ansi_flushing_word = 0;
            return -1;
        }
    } else if (preserve_prefix_line && impl->opts.width > 0 &&
        impl->ansi_col > 0 &&
        !ansi_word_fits_here(impl, word_cols, 0)) {
        if (ansi_write_split_source_preserve_prefix(impl, sink, mdf_text_word(&impl->word)) != 0) {
            impl->ansi_flushing_word = 0;
            return -1;
        }
    } else if (ansi_word_needs_split(impl, word_cols) ||
               (wrap && !ansi_word_fits_here(impl, word_cols, 0) && ansi_word_contains_url(&impl->word))) {
        /* A scheme can start after a space on an occupied line. Use
         * the remaining columns for both ASCII and UTF-8 addresses. */
        if (ansi_write_split_source_full_width(impl, sink, mdf_text_word(&impl->word)) != 0) {
            impl->ansi_flushing_word = 0;
            return -1;
        }
    } else {
        size_t split;

        split = impl->word.numeric_colon;
        if (split > 0) {
            if (ansi_emit_text(impl, sink, mdf_text_slice(mdf_text_word(&impl->word), 0, split), NULL, 0) != 0) {
                impl->ansi_flushing_word = 0;
                return -1;
            }
            if (ansi_emit_text(impl, sink, mdf_text_slice(mdf_text_word(&impl->word), split, impl->word.len - split), NULL, 0) != 0) {
                impl->ansi_flushing_word = 0;
                return -1;
            }
        } else if (ansi_word_contains_url(&impl->word) &&
                   ansi_source_contains_byte(impl, mdf_text_word(&impl->word), '?')) {
            size_t q;

            for (q = 0; q < impl->word.len; q++) {
                if (((char)mdf_word_byte(impl, &impl->word, q)) == '?' && q + 1 < impl->word.len) {
                    if (ansi_emit_text(impl, sink, mdf_text_slice(mdf_text_word(&impl->word), 0, q + 1), NULL, 0) != 0) {
                        impl->ansi_flushing_word = 0;
                        return -1;
                    }
                    if (ansi_emit_text(impl, sink, mdf_text_slice(mdf_text_word(&impl->word), q + 1, impl->word.len - q - 1), NULL, 0) != 0) {
                        impl->ansi_flushing_word = 0;
                        return -1;
                    }
                    break;
                }
            }
            if (q == impl->word.len && ansi_emit_text(impl, sink, mdf_text_word(&impl->word), NULL, 0) != 0) {
                impl->ansi_flushing_word = 0;
                return -1;
            }
        } else if (ansi_emit_text(impl, sink, mdf_text_word(&impl->word), NULL, 0) != 0) {
            impl->ansi_flushing_word = 0;
            return -1;
        }
    }
    impl->ansi_flushing_word = 0;
    mdf_word_clear(&impl->word);
    if (impl->ansi_pending_style_reset_after_word) {
        impl->ansi_pending_style_reset_after_word = 0;
        impl->ansi_active_inline_style = NULL;
        impl->ansi_pending_inline_style = NULL;
        impl->ansi_pending_style_reset = 1;
    }
    if (final_emph_style != NULL) {
        impl->ansi_active_inline_style = NULL;
        impl->ansi_pending_inline_style = NULL;
        impl->ansi_pending_style_reset = 1;
    }
    return 0;
}

int ansi_flush_word(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->inline_emph_pending && !impl->inline_emph_after_word &&
        ansi_inline_emit_pending_emphasis(impl, sink, ansi_pending_word_columns(impl)) != 0) return -1;
    if (ansi_flush_link_tail(impl, sink) != 0) return -1;
    return ansi_flush_word_reserved(impl, sink, 0);
}

static int ansi_inline_boundary_ready(const mdf_impl *impl, int literal)
{
    return impl->inline_mode == 0 &&
           !impl->inline_outer_paren_candidate &&
           !impl->inline_outer_paren_pending &&
           !impl->inline_html_nbsp_pending &&
           !impl->pending_fallback_exact &&
           !impl->ansi_pending_emit_valid &&
           !impl->ansi_link_tail_pending &&
           !impl->ansi_escape_pending &&
           (ansi_punct_prefix(impl->ansi_punct_pending) == NULL ||
            (literal && impl->ansi_literal_punct_prefix)) &&
           !ansi_scheme_pending(impl);
}

int ansi_flush_ready(const mdf_impl *impl)
{
    return !impl->inline_emph_pending && ansi_inline_boundary_ready(impl, 0);
}

int ansi_space_boundary_ready(const mdf_impl *impl)
{
    char last;

    if (!ansi_flush_ready(impl)) return 0;
    if (impl->word.len == 0) return impl->word.emitted != 0;
    last = impl->word.file != NULL ? (char)impl->word.tail[3] : impl->word.data[impl->word.len - 1];
    return last != ' ' && last != '\t';
}

static int ansi_url_bracket_pending(const mdf_impl *impl)
{
    return impl->inline_url_bracket && (impl->inline_mode == 2 || impl->inline_mode == 11);
}

static int ansi_label_keeps_escape(char c)
{
    return c == '*' || c == '_' || c == '`';
}

/* A URL bracket starts as a possible link label. Keep escapes intact in the
 * label store until the byte following ']' decides which grammar owns it.
 * Only link labels need to retain escapes around emphasis and code. */
static void ansi_url_link_label(mdf_impl *impl)
{
    size_t i;
    size_t out;
    char c;

    impl->inline_url_bracket = 0;
    out = 0;
    for (i = 0; i < impl->inline_text_len; i++) {
        c = impl->inline_text[i];
        if (c == '\\' && i + 1 < impl->inline_text_len) {
            c = impl->inline_text[++i];
            if (ansi_label_keeps_escape(c)) impl->inline_text[out++] = '\\';
        }
        impl->inline_text[out++] = c;
    }
    impl->inline_text_len = out;
    if (impl->inline_text) impl->inline_text[out] = '\0';
}

/* Return the undecided bytes to the same URL word and emphasis state.
 * Treat inner brackets as literals so parsing a URL can never reopen
 * its own label store. */
static int ansi_restore_url_bracket(mdf_impl *impl, mdf_sink *sink)
{
    size_t len;
    int closed;

    len = impl->inline_text_len;
    closed = ansi_url_bracket_pending(impl);
    impl->inline_url_bracket = 0;
    impl->inline_text_len = 0;
    impl->inline_mode = impl->inline_mode >= 10 ? 5 : 0;
    if (ansi_resolve_url_delimiter(impl, sink, ANSI_URL_CONTINUES) != 0 ||
        ansi_process_escaped_char(impl, sink, '[') != 0) return -1;
    if (len && ansi_process_text(impl, sink, impl->inline_text, len, 1) != 0) return -1;
    return closed ? ansi_process_text(impl, sink, "]", 1, 0) : 0;
}

/* Only the first styled word needs separate storage for a potential
 * attachment. Subsequent words use the ordinary pending word. */
static mdf_word_storage *ansi_emphasis_payload(mdf_impl *impl)
{
    if (impl->inline_emph_nested_count > 0) return &impl->word;
    return impl->inline_emph_streaming < 2 ? &impl->emph_word : &impl->word;
}

/* A segment can consist entirely of discarded bytes when earlier styles
 * spent the word budget. Its delimiters still belong to the same span. */
static int ansi_emphasis_has_content(mdf_impl *impl)
{
    const mdf_word_storage *word;

    word = ansi_emphasis_payload(impl);
    return word->len || word->truncated;
}

static int ansi_emphasis_in_url(mdf_impl *impl)
{
    return impl->inline_emph_streaming && ansi_word_in_url(ansi_emphasis_payload(impl));
}

/* In See&nbsp;**_https://x/a_** the inner opener belongs to the
 * attached word. It counts for matching, but setting nested_count
 * would switch the payload from emph_word to the ordinary word. */
static int ansi_url_inner_count(const mdf_impl *impl)
{
    if (impl->inline_emph_nested_count) return impl->inline_emph_nested_count;
    return impl->inline_emph_nested_delim && impl->inline_emph_count == 2 &&
           impl->inline_emph_nested_close_count >= 0;
}

/* The open styles identify every possible closer. Store only the length
 * of the matching run, including when nested styles use different markers. */
static char ansi_url_delimiter_at(const mdf_impl *impl, int index)
{
    int inner;

    inner = ansi_url_inner_count(impl);
    if (index < inner) return impl->inline_emph_nested_delim;
    if (index < inner + impl->inline_emph_parent_count) return impl->inline_emph_parent_delim;
    return impl->inline_emph_delim;
}

/* A URL may end just the inner span, both nested spans, or all three. */
static int ansi_url_delimiter_count(const mdf_impl *impl)
{
    return ansi_url_inner_count(impl) + impl->inline_emph_parent_count + impl->inline_emph_count;
}

/* Bare address recognition uses only a prefix. Pathological
 * mixtures of URL text and Markdown delimiters have no supported styling
 * interpretation. Never search ahead or repair them. Only identical
 * markers are interchangeable, even if the first and last bytes match.
 * The run is bounded by the three active styles, independent of URL length. */
static int ansi_url_run_is_uniform(const mdf_impl *impl, int run, char marker)
{
    int i;

    for (i = 0; i < run; i++) {
        if (ansi_url_delimiter_at(impl, i) != marker) return 0;
    }
    return 1;
}

static int ansi_url_closes_enclosing_style(const mdf_impl *impl, int run)
{
    return run == ansi_url_delimiter_count(impl) ||
           (impl->inline_emph_parent_count && run == ansi_url_inner_count(impl) + impl->inline_emph_parent_count);
}

static int ansi_url_closer_count(const mdf_impl *impl)
{
    int inner;
    int run;

    run = impl->inline_emph_close_count;
    inner = ansi_url_inner_count(impl);
    /* A triple opener combines strong and italic. A shorter run can
     * end just one at a boundary, never inside the address. */
    if (!inner && impl->inline_emph_count == 3 && run < 3) return run;
    if (ansi_url_closes_enclosing_style(impl, run)) return run;
    if (inner && run == inner) return inner;
    /* Surplus copies may precede a closer, but a partial mixed run
     * cannot be stripped without changing the address. */
    if (inner && run > inner && !impl->inline_emph_parent_count &&
        impl->inline_emph_nested_delim == impl->inline_emph_delim) return inner;
    return 0;
}

static size_t ansi_word_limit(const mdf_impl *impl)
{
    return impl->disable_word_spooling ? impl->word_memory_limit : MDF_WORD_FILE_MAX;
}

static size_t ansi_word_charge(const mdf_impl *impl)
{
    /* A rejected code point can leave unused bytes at the cut. Later
     * portions of the same word cannot spend them out of source order. */
    if (impl->word.truncated || impl->emph_word.truncated) return ansi_word_limit(impl);
    return impl->word.emitted + impl->word.len + impl->emph_word.len;
}

static void ansi_carry_word_charge(mdf_impl *impl, size_t charged)
{
    size_t pending;

    pending = impl->word.len + impl->emph_word.len;
    impl->word.emitted = charged > pending ? charged - pending : 0;
}

static int ansi_close_url_styles(mdf_impl *impl, mdf_sink *sink, int count)
{
    int inner;

    /* Each close restores the enclosing delimiter. Only the first
     * close has address bytes to emit. */
    while (count > 0 && (inner = ansi_url_inner_count(impl)) != 0) {
        count -= inner;
        if (ansi_close_nested_emphasis(impl, sink, 0) != 0) return -1;
    }
    if (!count) return 0;
    if (count < impl->inline_emph_count) return ansi_close_triple_part(impl, sink, count);
    return ansi_inline_close_streamed_emphasis(impl, sink);
}

static int ansi_resolve_url_delimiter(mdf_impl *impl, mdf_sink *sink, enum ansi_url_boundary boundary)
{
    size_t charged;
    size_t punct_len;
    size_t punct_cols;
    int run;
    int count;
    int outer;
    int i;

    run = impl->inline_emph_close_count;
    if (impl->inline_mode != 5 || !run || !ansi_emphasis_in_url(impl)) return 0;
    /* Internal markers are URL bytes, even if they match the opener.
     * Partial URL styling is intentionally unsupported. Emit the literal
     * run in source order without searching ahead for a better match. */
    count = boundary == ANSI_URL_CONTINUES ? 0 : ansi_url_closer_count(impl);
    outer = impl->inline_url_outer_count;
    impl->inline_url_outer_count = 0;
    if (outer && !ansi_url_closes_enclosing_style(impl, run + outer)) count = 0;
    for (i = 0; i < run - count; i++) {
        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, ansi_url_delimiter_at(impl, i)) != 0)
            return -1;
    }
    impl->inline_emph_close_count = 0;
    /* In *https://x/a*.ext* the dot is URL data. At a confirmed closer
     * it follows the style reset but still shares the word budget.
     * Without styling, keep it in the same write even at a nested close. */
    if (impl->inline_url_punct_len && ansi_word_charge(impl) + impl->inline_url_punct_len > ansi_word_limit(impl)) {
        /* Discard the whole mark if only part fits. Later path bytes
         * cannot take the unused space in a truncated word. */
        ansi_emphasis_payload(impl)->truncated = 1;
        if (count) impl->inline_url_punct_len = 0;
    }
    if (impl->inline_url_punct_len && (!count || !MDF_ANSI_STYLED(impl))) {
        for (i = 0; i < impl->inline_url_punct_len; i++) {
            if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, impl->inline_url_punct[i]) != 0) return -1;
        }
        impl->inline_url_punct_len = 0;
    }
    if (!count) {
        for (i = 0; i < outer; i++) {
            if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, ansi_url_delimiter_at(impl, run + i)) != 0)
                return -1;
        }
        return 0;
    }
    charged = ansi_word_charge(impl);
    if (ansi_close_url_styles(impl, sink, count) != 0) return -1;
    punct_len = impl->inline_url_punct_len;
    impl->inline_url_punct_len = 0;
    punct_cols = punct_len ? visible_cols(impl->inline_url_punct, punct_len) : 0;
    if (punct_len || boundary == ANSI_URL_ATTACHED_SUFFIX) {
        if (impl->inline_emph_pending && impl->inline_emph_after_word &&
            ansi_inline_emit_pending_emphasis(impl, sink, ansi_terminal_link_wrap(impl) ? punct_cols : 0) != 0) return -1;
        ansi_carry_word_charge(impl, charged);
        /* A nested or partial triple closer commits the address now.
         * Its nonbreaking suffix still belongs to the same layout word. */
        if (boundary == ANSI_URL_ATTACHED_SUFFIX && impl->word.emitted == charged)
            impl->word.emitted_url = 1;
    }
    /* A nested closer can already have emitted the whole address. Its
     * reset preserves terminal autowrap for the final mark. An attached
     * suffix (e.g. comma followed by &nbsp;) still forms one decision. */
    if (punct_len && boundary == ANSI_URL_END && ansi_terminal_link_wrap(impl) && impl->word.emitted == charged) {
        if (ansi_emit_visible_source(impl, sink, mdf_text_memory(impl->inline_url_punct, punct_len), punct_cols) != 0)
            return -1;
        impl->word.emitted += punct_len;
    } else if (punct_len && ansi_write_visible(impl, sink, impl->inline_url_punct, punct_len) != 0) return -1;
    return outer ? ansi_close_url_styles(impl, sink, outer) : 0;
}

/* A rejected entity is a query continuation. Only the matching prefix
 * of an entity name was held, so the rejecting byte is still undecided. */
static int ansi_restore_url_entity(mdf_impl *impl, mdf_sink *sink)
{
    size_t i;

    impl->inline_mode = 5;
    if (ansi_resolve_url_delimiter(impl, sink, ANSI_URL_CONTINUES) != 0 ||
        ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, '&') != 0) return -1;
    for (i = 0; i < impl->inline_entity_len; i++) {
        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, impl->inline_entity[i]) != 0) return -1;
    }
    impl->inline_entity_len = 0;
    return 0;
}

static int ansi_flush_nested_markers(mdf_impl *impl, mdf_sink *sink)
{
    while (impl->inline_emph_nested_close_count > 0) {
        if (ansi_write_visible_char(impl, sink, impl->inline_emph_nested_delim) != 0) return -1;
        impl->inline_emph_nested_close_count--;
    }
    return 0;
}

/* The prefix has reached the sink, but the nested style has not.
 * Return only the undecided underscores to the current charged word. */
static int ansi_attached_identifier_pair(const mdf_impl *impl)
{
    return impl->inline_emph_delim == '_' && impl->inline_emph_count == 1 &&
           impl->inline_emph_nested_delim == '_' && impl->inline_emph_nested_count == 2 &&
           impl->ansi_emph_left == ANSI_EMPH_LEFT_ALNUM && !impl->inline_emph_nested_committed &&
           !impl->inline_emph_parent_count;
}

static int ansi_restore_identifier_pair(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
    if (MDF_ANSI_STYLED(impl)) {
        impl->ansi_pending_style_reset = 0;
        impl->ansi_pending_inline_style = NULL;
        impl->ansi_active_inline_style = ansi_inline_outer_emphasis_prefix(impl, 1, NULL, 0);
    }
    return 0;
}

/* A shorter closer can split the opening run between two adjacent
 * styles, as in *one**two* and **Note:***important*. The first style
 * may end in a link, so its storage charge cannot tell us whether the
 * runs touch. Only the current, still pending word can change style. */
static int ansi_resolve_nested_run(mdf_impl *impl, mdf_sink *sink, unsigned long next)
{
    int run;
    int boundary;

    run = impl->inline_emph_nested_close_count;
    if (!run && ansi_attached_identifier_pair(impl)) return ansi_restore_identifier_pair(impl, sink);
    if (run <= 0) return 0;
    boundary = inline_emphasis_boundary(next);
    if (impl->inline_emph_streaming == 2 && !impl->inline_emph_nested_count && impl->inline_emph_close_count > 0) {
        /* In **Use _**[docs](url) an exact closer takes precedence at
         * '['. Settle the literal marker before the label can emit, even
         * if the bracket later proves literal. A longer run can still
         * open a nested link, as in *see _**[docs](url)**_ here*. */
        if (mdf_unicode_is_opening_punctuation(next) &&
            !(next == '[' && impl->inline_emph_close_count == impl->inline_emph_count)) boundary = 0;
        return ansi_resolve_empty_nested_run(impl, sink, boundary);
    }
    if (run >= impl->inline_emph_nested_count) return 0;
    if (impl->inline_emph_nested_delim != impl->inline_emph_delim || impl->inline_emph_parent_count ||
        impl->inline_emph_nested_count != impl->inline_emph_count + run) {
        /* Pathological delimiter combinations are unsupported. Leave
         * unmatched markers visible here, before the separator, under
         * the current word's storage limit. Do not hunt for a closer. */
        return ansi_flush_nested_markers(impl, sink);
    }
    if (impl->inline_emph_nested_committed) {
        /* In *one**two words* the space after two committed the nested
         * style. Finish words in that style and consume the single
         * closer before the separator can reach the next word. */
        if (!boundary) return ansi_flush_nested_markers(impl, sink);
        impl->inline_emph_nested_close_count = 0;
        return ansi_inline_close_streamed_emphasis(impl, sink);
    }
    if (boundary && ansi_attached_identifier_pair(impl)) {
        impl->inline_emph_nested_close_count = 0;
        if (ansi_restore_identifier_pair(impl, sink) != 0) return -1;
        return ansi_inline_close_streamed_emphasis(impl, sink);
    }
    /* A separator before the first nested word rules out adjacency.
     * Only the paired stars in *one**two*s allow an intraword suffix. */
    if (impl->ansi_pending_space ||
        (!boundary && (impl->inline_emph_nested_delim == '_' || impl->inline_emph_nested_count != 2)))
        return ansi_flush_nested_markers(impl, sink);
    impl->inline_emph_count = run;
    impl->inline_emph_nested_count = 0;
    impl->inline_emph_nested_close_count = 0;
    impl->inline_emph_nested_delim = 0;
    if (MDF_ANSI_STYLED(impl)) impl->ansi_pending_inline_style = ansi_inline_emphasis_prefix(impl, 1, NULL, 0);
    return ansi_inline_close_streamed_emphasis(impl, sink);
}

static int ansi_resolve_inline_boundary(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->ansi_emph_utf8_len && ansi_finish_emph_utf8(impl, sink) != 0) return -1;
    if (impl->ansi_emph_marker_pending && ansi_resolve_emph_marker(impl, sink, ' ') != 0) return -1;
    if (impl->inline_mode == 5 && ansi_resolve_nested_run(impl, sink, ' ') != 0) return -1;
    /* Commit the first word of an attached nested span at its boundary.
     * Its opener cannot be put back after the word reaches the sink. */
    if (impl->inline_mode == 5 && impl->inline_emph_after_word &&
        impl->inline_emph_streaming == 1 && impl->inline_emph_nested_delim &&
        impl->inline_emph_nested_close_count > 0) impl->inline_emph_nested_close_count = 0;
    if (impl->inline_mode == ANSI_INLINE_URL_ENTITY && ansi_restore_url_entity(impl, sink) != 0) return -1;
    if (ansi_url_bracket_pending(impl) && ansi_restore_url_bracket(impl, sink) != 0) return -1;
    if (ansi_resolve_url_delimiter(impl, sink, ANSI_URL_END) != 0) return -1;
    /* A separator rules out an intraword underscore immediately, even
     * while the block parser still owns the separator itself. */
    if (impl->inline_mode == 5 && impl->inline_emph_nested_count > 0 &&
        impl->inline_emph_nested_close_count == impl->inline_emph_nested_count &&
        ansi_close_nested_emphasis(impl, sink, 0) != 0) return -1;
    return impl->inline_emph_close_count > 0 ? ansi_resolve_triple_run(impl, sink, ' ') : 0;
}

int ansi_resolve_before_block(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_resolve_inline_boundary(impl, sink) != 0) return -1;
    if (impl->inline_emph_pending && impl->inline_emph_after_word) {
        if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
        return ansi_flush_word(impl, sink);
    }
    return 0;
}

/* Storage stops growing at the word limit. Lexical decisions still
 * use the immediately preceding input, including a discarded suffix. */
static const unsigned char *ansi_word_lexical_tail(const mdf_word_storage *word)
{
    return word->truncated ? word->discarded_tail : word->tail;
}

static char ansi_word_previous(const mdf_word_storage *word)
{
    return (char)ansi_word_lexical_tail(word)[3];
}

static int ansi_word_ends_sentence(const mdf_word_storage *word)
{
    char last;

    last = ansi_word_previous(word);
    return last == '?' || last == '!';
}

enum { ANSI_EMPH_TEXT_SUFFIX = 1, ANSI_EMPH_ESCAPED_MARKER_SUFFIX };

/* Whitespace rejects an attached opener with no content. Preserve
 * both the marker and the separator, as for a dangling opener at EOF. */
static int ansi_empty_attached_emphasis(const mdf_impl *impl)
{
    return impl->inline_mode == 5 &&
           (impl->inline_emph_after_word || impl->ansi_emph_left == ANSI_EMPH_LEFT_PUNCT) &&
           !impl->ansi_escape_pending && !impl->inline_emph_streaming &&
           impl->ansi_pending_final_emph_suffix != ANSI_EMPH_ESCAPED_MARKER_SUFFIX;
}

/* Whitespace and block boundaries cannot be escaped. Commit the
 * backslash to its word before deciding whether that word can emit. */
static int ansi_resolve_trailing_escape(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->ansi_escape_pending) return 0;
    impl->ansi_escape_pending = 0;
    return ansi_process_escaped_char(impl, sink, '\\');
}

int ansi_emit_space_boundary_word(mdf_impl *impl, mdf_sink *sink)
{
    int consumed;

    if (ansi_resolve_trailing_escape(impl, sink) != 0) return -1;
    if (ansi_resolve_inline_boundary(impl, sink) != 0) return -1;
    /* A real space rules out punctuation attached to the closing angle. */
    if (impl->ansi_pending_emit_valid && impl->ansi_pending_link_kind)
        return ansi_flush_pending_emit(impl, sink) == 0 ? 1 : -1;
    /* The parser owns the separator, but a space already rules out ://. */
    if (ansi_scheme_pending(impl)) return ansi_flush_word(impl, sink) == 0 ? 1 : -1;
    /* A space after ] or inside <...> rejects the link. Restore the
     * label without closing the outer emphasis or waiting for more text. */
    if ((impl->inline_mode == 2 || impl->inline_mode == 11 || impl->inline_mode == 13) &&
        ansi_recover_inline_literal(impl, sink) != 0) return -1;
    /* A punctuated prefix or a pending final style resolves at the first
     * space. Other openers (hello* ) stay unresolved while parsing trailing
     * whitespace, including across mdf_flush(). */
    if ((impl->inline_mode == 6 || impl->inline_mode == 7 ||
         (ansi_empty_attached_emphasis(impl) &&
          (impl->ansi_emph_left == ANSI_EMPH_LEFT_PUNCT ||
           impl->ansi_pending_final_emph_style || ansi_word_ends_sentence(&impl->word)))) &&
        ansi_inline_flush_literal(impl, sink) != 0) return -1;
    /* The first space rules out a pending nested opener, even while the
     * parser is still deciding what kind of separator the space becomes. */
    if (impl->inline_mode == 5 && impl->inline_emph_streaming == 2 &&
        impl->inline_emph_nested_delim && !impl->inline_emph_nested_count &&
        impl->inline_emph_nested_close_count > 0 &&
        ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
    /* The space decides a styled word even while the parser still owns
     * the separator. An open span is not a reason to hold the word. */
    if (impl->inline_mode == 5 && !impl->ansi_escape_pending &&
        impl->inline_emph_streaming && !impl->inline_emph_close_count &&
        (!impl->inline_emph_nested_delim ||
         ((impl->inline_emph_nested_count > 0 || impl->inline_emph_after_word) &&
          !impl->inline_emph_nested_close_count)) &&
        ansi_emphasis_has_content(impl)) {
        /* An unmatched opener, including one before a partially marked
         * address, follows normal streamed emphasis. The space commits
         * this word now, even when the style continues to the block end. */
        return ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) == 0 ? 1 : -1;
    }
    /* A real space settles a closed span at the current width. Only the
     * separator can wait for more input, regardless of word storage. */
    if (impl->inline_emph_pending && ansi_inline_boundary_ready(impl, 0)) {
        if (ansi_inline_emit_pending_emphasis(impl, sink,
                impl->inline_emph_after_word ? 0 : ansi_pending_word_columns(impl)) != 0) return -1;
        return ansi_flush_word(impl, sink) == 0 ? 1 : -1;
    }
    if (!ansi_space_boundary_ready(impl)) {
        return 0;
    }
    if (impl->ansi_pending_final_emph_style != NULL) {
        consumed = 0;
        if (ansi_flush_pending_final_emph_word(impl, sink, ' ', &consumed) != 0) {
            return -1;
        }
        return consumed;
    }
    return ansi_flush_word(impl, sink) == 0 ? 1 : -1;
}

/* A confirmed adjacent construct ends the word without inserting a
 * separator. Finish its enclosing style before the new construct starts. */
static int ansi_end_word_before_inline(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_emit_space_boundary_word(impl, sink) < 0) return -1;
    return ansi_emit_pending_style_reset(impl, sink);
}

int ansi_emit_final_decision(mdf_impl *impl, mdf_sink *sink)
{
    if (!ansi_flush_ready(impl) || impl->word.len == 0) {
        return 0;
    }
    return ansi_flush_word(impl, sink);
}

static int ansi_flush_pending_space_for(mdf_impl *impl, mdf_sink *sink, size_t next_len)
{
    int plain_space;

    if (ansi_flush_word(impl, sink) != 0) {
        return -1;
    }
    if (!impl->ansi_pending_space) {
        return 0;
    }
    plain_space = impl->ansi_pending_space_plain;
    impl->ansi_pending_space = 0;
    impl->ansi_pending_space_no_split = 0;
    impl->ansi_pending_space_plain = 0;
    if (impl->in_pre) {
        impl->ansi_col++;
        impl->ansi_prev_char = ' ';
        return mdf_emit_cstr(impl, sink, " ");
    }
    if (impl->ansi_col > 0 && !ansi_word_fits_here(impl, next_len, 1)) {
        return ansi_emit_newline(impl, sink);
    }
    if (plain_space) {
        if (mdf_emit_all(impl, sink, " ", 1) != 0) return -1;
        impl->ansi_col++;
        impl->ansi_prev_char = ' ';
        impl->ansi_line_has_space = 1;
        return 0;
    }
    return ansi_emit_visible_chunk(impl, sink, " ", 1);
}

static int ansi_flush_pending_space_only_for(mdf_impl *impl, mdf_sink *sink, size_t next_len)
{
    int list_prefix_only_line;
    int plain_space;

    if (!impl->ansi_pending_space) {
        return 0;
    }
    plain_space = impl->ansi_pending_space_plain;
    list_prefix_only_line = impl->list_item_open &&
                            impl->ansi_wrap_indent > 0 &&
                            impl->ansi_col + 1 == impl->ansi_wrap_indent;
    impl->ansi_pending_space = 0;
    impl->ansi_pending_space_no_split = 0;
    impl->ansi_pending_space_plain = 0;
    if (impl->in_pre) {
        impl->ansi_col++;
        impl->ansi_prev_char = ' ';
        return mdf_emit_cstr(impl, sink, " ");
    }
    if (impl->ansi_col > 0 && !ansi_word_fits_here(impl, next_len, 1)) {
        if (list_prefix_only_line && ansi_word_fits_here(impl, 0, 1)) {
            impl->ansi_col++;
            impl->ansi_prev_char = ' ';
            if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
        }
        return ansi_emit_newline(impl, sink);
    }
    if (plain_space) {
        if (mdf_emit_all(impl, sink, " ", 1) != 0) return -1;
        impl->ansi_col++;
        impl->ansi_prev_char = ' ';
        impl->ansi_line_has_space = 1;
        return 0;
    }
    return ansi_emit_visible_chunk(impl, sink, " ", 1);
}

int ansi_flush_pending_space(mdf_impl *impl, mdf_sink *sink)
{
    return ansi_flush_pending_space_for(impl, sink, 1);
}

static int ansi_handle_visible_space(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_flush_word(impl, sink) != 0) {
        return -1;
    }
    if (!MDF_ANSI_STYLED(impl) && impl->ansi_pending_style_reset) {
        impl->ansi_pending_style_reset = 0;
        impl->ansi_pending_attached_style = NULL;
    }
    if (impl->ansi_pending_style_reset) {
        if (impl->heading_open && impl->heading_style_suspended && MDF_ANSI_STYLED(impl)) {
            impl->ansi_pending_space = 1;
            impl->ansi_pending_space_no_split = 0;
            impl->ansi_pending_space_plain = 0;
            return 0;
        }
        impl->ansi_pending_space = 1;
        impl->ansi_pending_space_no_split = 0;
        impl->ansi_pending_space_plain = 0;
        return 0;
    }
    if (impl->ansi_col == 0 || (impl->ansi_prev_char == ' ' && !impl->ansi_pending_space)) {
        return ansi_write_word_byte(impl, sink, ' ');
    }
    impl->ansi_pending_space = 1;
    impl->ansi_pending_space_no_split = 0;
    /* A truncated span can already have reserved a plain separator. */
    if (impl->inline_mode != 5) impl->ansi_pending_space_plain = 0;
    return 0;
}

static int ansi_flush_pending_final_emph_word(mdf_impl *impl, mdf_sink *sink, char next, int *consumed)
{
    const char *style;
    unsigned char u;
    size_t total_cols;
    size_t charged;

    *consumed = 0;
    if (impl->ansi_pending_final_emph_style == NULL) {
        return 0;
    }
    style = impl->ansi_pending_final_emph_style;
    /* Closing a style decides its bytes, not the end of the layout word.
     * Keep only the charge until a separator or punctuation resolves it. */
    charged = next && next != ' ' && next != '\n' ? ansi_word_charge(impl) : 0;
    if (impl->ansi_pending_final_emph_suffix &&
        next != '\0' && next != ' ' && next != '\n') {
        impl->ansi_pending_final_emph_suffix = ANSI_EMPH_TEXT_SUFFIX;
        if (ansi_inline_append(impl, &impl->word.data, &impl->word.len, &impl->word.cap, &next, 1) != 0) return -1;
        *consumed = 1;
        return 0;
    }
    if (next != '\0' && next != ' ' && next != '\n') {
        u = (unsigned char)next;
        /* A closing angle terminates the address. Fit it with the
         * preceding word as punctuation, outside the URL continuation. */
        if (next != '>' &&
            (((ansi_terminal_link_wrap(impl) || !isalnum(u)) && ansi_word_contains_url(&impl->word)) ||
             (!isalnum(u) &&
              ((next == ')' && impl->ansi_pending_final_emph_word_suffix) ||
               !ansi_emphasis_suffix_trailing_only(&next, 1))))) {
            /* Unescaped emphasis markers are handled by the inline parser.
             * Remember one escaped marker even if the word was truncated. */
            impl->ansi_pending_final_emph_suffix = next == '*' || next == '_' ?
                ANSI_EMPH_ESCAPED_MARKER_SUFFIX : ANSI_EMPH_TEXT_SUFFIX;
            impl->ansi_pending_final_emph_word_suffix = 0;
            impl->ansi_pending_final_emph_base_len = impl->word.len;
            if (ansi_inline_append(impl, &impl->word.data, &impl->word.len, &impl->word.cap, &next, 1) != 0) return -1;
            *consumed = 1;
            return 0;
        }
        if (!isalnum(u) && charged < ansi_word_limit(impl)) {
            const char *emit_style;

            total_cols = ansi_pending_word_columns(impl) + (utf8_continuation_byte(next) ? 0 : 1);
            if (impl->ansi_pending_space) {
                if (ansi_flush_pending_space_only_for(impl, sink, total_cols) != 0) return -1;
            } else if (impl->opts.width > 0 &&
                       impl->ansi_col > 0 &&
                       !ansi_word_fits_here(impl, total_cols, 0)) {
                if (ansi_emit_newline(impl, sink) != 0) return -1;
            }
            emit_style = (MDF_ANSI_STYLED(impl) &&
                          impl->ansi_active_inline_style == style &&
                          impl->ansi_pending_inline_style != style) ? "" : style;
            /* The closing angle is outside the URL. Its column still
             * counts when hard wrapping the styled word and suffix. */
            if (ansi_word_needs_split(impl, total_cols) &&
                !(ansi_terminal_link_wrap(impl) && ansi_word_contains_url(&impl->word))) {
                if (ansi_write_styled_split_source_reset_suffix(impl, sink, style,
                        mdf_text_word(&impl->word), mdf_text_memory(&next, 1)) != 0) return -1;
            } else if (ansi_emit_styled_source_reset_suffix(impl, sink, emit_style,
                    mdf_text_word(&impl->word), mdf_text_memory(&next, 1)) != 0) return -1;
            mdf_word_clear(&impl->word);
            ansi_carry_word_charge(impl, charged + 1);
            ansi_clear_final_emphasis(impl);
            impl->ansi_active_inline_style = NULL;
            impl->ansi_pending_inline_style = NULL;
            *consumed = 1;
            return 0;
        }
    }
    /* Use the same separator, cursor and suffix decisions as EOF. */
    if (impl->ansi_pending_final_emph_suffix) return ansi_flush_word(impl, sink);
    ansi_clear_final_emphasis(impl);
    if (MDF_ANSI_STYLED(impl) &&
        impl->ansi_active_inline_style != style &&
        impl->ansi_pending_inline_style != style) {
        impl->ansi_pending_attached_style = style;
    }
    if (ansi_flush_word(impl, sink) != 0) return -1;
    ansi_carry_word_charge(impl, charged);
    impl->ansi_active_inline_style = NULL;
    impl->ansi_pending_inline_style = NULL;
    impl->ansi_pending_style_reset = 1;
    return 0;
}

int ansi_write_visible_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    int consumed_final;

    if (ansi_flush_pending_final_emph_word(impl, sink, c, &consumed_final) != 0) return -1;
    if (consumed_final) {
        return 0;
    }
    if (impl->ansi_pending_style_reset_after_word &&
        c != ' ' &&
        c != '\n' &&
        !isalnum((unsigned char)c)) {
        if (ansi_flush_word(impl, sink) != 0) return -1;
    }
    if (impl->inline_emph_pending) {
        if (!impl->inline_emph_after_word && c != ' ' && c != '\n') {
            if (ansi_inline_append(impl, &impl->word.data, &impl->word.len, &impl->word.cap, &c, 1) != 0) return -1;
            impl->ansi_prev_char = c;
            return 0;
        }
        if (ansi_inline_emit_pending_emphasis(impl, sink, impl->inline_emph_after_word ? 0 : ansi_pending_word_columns(impl)) != 0) return -1;
        if (impl->inline_mode == 0 && c != ' ' && c != '\n') {
            impl->ansi_active_inline_style = NULL;
        }
    }
    if (impl->in_pre) {
        if (c == '\n') {
            return ansi_emit_newline(impl, sink);
        }
        return ansi_write_word_byte(impl, sink, c);
    }
    if (c == '\n') {
        return ansi_write_newline(impl, sink);
    }
    if (c == ' ') {
        return ansi_handle_visible_space(impl, sink);
    }
    if (ansi_inline_append(impl, &impl->word.data, &impl->word.len, &impl->word.cap, &c, 1) != 0) return -1;
    impl->ansi_prev_char = c;
    return 0;
}

int ansi_write_standalone_visible_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (ansi_flush_word(impl, sink) != 0) return -1;
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (mdf_emit_all(impl, sink, &c, 1) != 0) return -1;
    if (!utf8_continuation_byte(c)) {
        impl->ansi_col++;
    }
    impl->ansi_prev_char = c;
    return 0;
}

static int ansi_write_visible_nbsp(mdf_impl *impl, mdf_sink *sink)
{
    char c;

    (void)sink;
    c = ' ';
    if (ansi_inline_append(impl, &impl->word.data, &impl->word.len, &impl->word.cap, &c, 1) != 0) return -1;
    impl->ansi_prev_char = c;
    return 0;
}

static int ascii_is_alnum_char(char c)
{
    return isalnum((unsigned char)c) != 0;
}

int ascii_is_digit_char(char c)
{
    return c >= '0' && c <= '9';
}

int ansi_write_visible(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len);
static int ansi_write_visible_source(mdf_impl *impl, mdf_sink *sink, mdf_text_view text)
{
    size_t i;
    for (i = 0; i < text.len; i++) {
        if (ansi_write_visible_char(impl, sink, (char)ansi_source_byte(impl, text, i)) != 0) return -1;
    }
    return 0;
}

int ansi_write_visible_cstr(mdf_impl *impl, mdf_sink *sink, const char *src);

static int ansi_emit_pending_html_nbsp(mdf_impl *impl, mdf_sink *sink, char next_char)
{
    if (!impl->inline_html_nbsp_pending) {
        return 0;
    }
    if (impl->inline_html_nbsp_prev_digit && ascii_is_digit_char(next_char)) {
        if (ansi_write_visible_cstr(impl, sink, "&") != 0) return -1;
        if (impl->inline_entity_len > 0 && ansi_write_visible(impl, sink, impl->inline_entity, impl->inline_entity_len) != 0) return -1;
        if (ansi_write_visible_cstr(impl, sink, ";") != 0) return -1;
    } else {
        if (ansi_write_visible_char(impl, sink, ' ') != 0) return -1;
    }
    impl->inline_html_nbsp_pending = 0;
    impl->inline_html_nbsp_prev_digit = 0;
    impl->inline_entity_len = 0;
    return 0;
}

int ansi_write_visible(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        if (ansi_write_visible_char(impl, sink, src[i]) != 0) {
            return -1;
        }
    }
    return 0;
}

int ansi_write_visible_cstr(mdf_impl *impl, mdf_sink *sink, const char *src)
{
    return ansi_write_visible(impl, sink, src, strlen(src));
}

static int ansi_write_backticks(mdf_impl *impl, mdf_sink *sink, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (ansi_write_visible_cstr(impl, sink, "`") != 0) {
            return -1;
        }
    }
    return 0;
}

static int ansi_pre_prefix_width(mdf_impl *impl)
{
    int width;
    int quote_depth;

    width = 0;
    quote_depth = impl->quote_depth > 0 ? impl->quote_depth : (impl->quote_wrap_active ? 1 : 0);
    if (quote_depth > 0) {
        width += impl->quote_prefix_indent;
        width += quote_depth * 2;
    } else if (impl->list_item_open && impl->ansi_wrap_indent > 0) {
        width += impl->ansi_wrap_indent;
    }
    return width;
}

static int ansi_current_prefix_width(mdf_impl *impl)
{
    int width;

    width = ansi_pre_prefix_width(impl);
    if (!impl->in_pre && impl->heading_open) {
        if (!impl->quote_wrap_active) {
            width += impl->heading_level + 1;
        }
    }
    return width;
}

static int ansi_continuation_prefix_width(mdf_impl *impl)
{
    ansi_wrap_prefix prefix;

    if (impl->in_pre) return ansi_current_prefix_width(impl);
    return ansi_plan_wrap_prefix(impl, &prefix);
}

static int ansi_current_rendered_prefix_width(mdf_impl *impl)
{
    if (impl->ansi_soft_wrap_line) return 0;
    return ansi_continuation_prefix_width(impl) +
           (impl->ansi_pending_left_margin ? 0 : impl->opts.margin_left);
}

static void ansi_pre_code_reset_line_state(mdf_impl *impl)
{
    impl->pre_code_prefix_state = 0;
    impl->pre_code_quote_emitted = 0;
    impl->pre_code_quote_remaining = 0;
    impl->pre_code_scanned = 0;
    impl->pre_code_columns = 0;
    impl->pre_code_overlong = 0;
    impl->pre_code_can_wrap = 0;
    impl->pre_code_elided = 0;
    impl->pre_code_leading_cols = 0;
    impl->pre_code_marker_len = 0;
    impl->pre_code_wrap_indent = 0;
}

static int ansi_pre_code_prefix_all_hashes(mdf_impl *impl)
{
    size_t i;

    if (impl->pre_code_marker_len == 0) {
        return 0;
    }
    for (i = 0; i < impl->pre_code_marker_len; i++) {
        if (impl->pre_code_marker[i] != '#') {
            return 0;
        }
    }
    return 1;
}

static int ansi_pre_code_prefix_is_ordered(mdf_impl *impl)
{
    size_t i;

    if (impl->pre_code_marker_len < 2) {
        return 0;
    }
    for (i = 0; i + 1 < impl->pre_code_marker_len; i++) {
        if (impl->pre_code_marker[i] < '0' || impl->pre_code_marker[i] > '9') {
            return 0;
        }
    }
    return impl->pre_code_marker[impl->pre_code_marker_len - 1] == '.' ||
           impl->pre_code_marker[impl->pre_code_marker_len - 1] == ')';
}

static int ansi_pre_code_wrap_prefix_len(mdf_impl *impl)
{
    int prefix_width;

    prefix_width = ansi_pre_prefix_width(impl);
    if (impl->pre_code_marker_len == 1) {
        if (impl->pre_code_marker[0] == '>' ||
            impl->pre_code_marker[0] == '-' ||
            impl->pre_code_marker[0] == '*' ||
            impl->pre_code_marker[0] == '+') {
            return prefix_width + impl->pre_code_leading_cols + 2;
        }
    }
    if (ansi_pre_code_prefix_all_hashes(impl) || ansi_pre_code_prefix_is_ordered(impl)) {
        return prefix_width + impl->pre_code_leading_cols + (int)impl->pre_code_marker_len + 1;
    }
    return 0;
}

static int ansi_pre_code_space_starts_wrap_prefix(mdf_impl *impl)
{
    return impl->pre_code_prefix_state == 1 && ansi_pre_code_wrap_prefix_len(impl) > 0;
}

static const char ansi_pre_code_reopen_prefix_marker[] = "";

static void ansi_pre_code_note_segment(mdf_impl *impl, const char *segment, size_t len)
{
    size_t i;

    /* The outer quote is repeated by the wrap planner. Only markers
     * within the code can add a hanging indent or a wrap opportunity. */
    if (impl->pre_code_quote_remaining) {
        size_t skip;

        skip = impl->pre_code_quote_remaining;
        if (skip > len) skip = len;
        impl->pre_code_quote_remaining -= skip;
        if (skip == len) return;
        segment += skip;
        len -= skip;
    }
    impl->pre_code_can_wrap = 1;
    for (i = 0; i < len; i++) {
        char c;

        c = segment[i];
        if (impl->pre_code_prefix_state == 2) {
            continue;
        }
        if (impl->pre_code_prefix_state == 0) {
            if (c == ' ' || c == '\t') {
                impl->pre_code_leading_cols++;
                continue;
            }
            impl->pre_code_prefix_state = 1;
            impl->pre_code_marker_len = 0;
        }
        if (impl->pre_code_prefix_state == 1) {
            if (c == ' ' || c == '\t') {
                impl->pre_code_wrap_indent = ansi_pre_code_wrap_prefix_len(impl);
                impl->pre_code_prefix_state = 2;
                continue;
            }
            if (impl->pre_code_marker_len + 1 < sizeof(impl->pre_code_marker)) {
                impl->pre_code_marker[impl->pre_code_marker_len++] = c;
            }
        }
    }
}

static int ansi_pre_code_prepare_segment(mdf_impl *impl, mdf_sink *sink, const char *segment, size_t len, const char **prefix)
{
    (void)sink;
    *prefix = NULL;
    if (len > 0 && segment[0] == ' ' &&
        (impl->pre_code_quote_remaining || ansi_pre_code_space_starts_wrap_prefix(impl) ||
         impl->ansi_prev_char == '-' ||
         impl->ansi_prev_char == '#')) {
        if (impl->code_style_open && MDF_ANSI_STYLED(impl)) {
            *prefix = ansi_pre_code_reopen_prefix_marker;
            return 0;
        }
    }
    if (MDF_ANSI_STYLED(impl) && !impl->code_style_open) {
        *prefix = mdf_theme_code_block(impl);
        impl->code_style_open = 1;
    }
    return 0;
}

/* Only the first physical line gets the enclosing list indent. A hanging
 * indent is optional if it would leave no room even for an ellipsis. */
static int ansi_pre_code_list_indent(const mdf_impl *impl)
{
    int indent;

    if (impl->ansi_col || impl->ansi_pending_space || impl->pre_code_prefix_state) return 0;
    /* A list can end its item token before opening a quoted fence.
     * Reuse the visual indent of that quote on each subsequent line. */
    if (impl->pre_code_quote_remaining) indent = ansi_line_start_quote_prefix_indent(impl);
    else indent = impl->list_item_open ? impl->ansi_wrap_indent : 0;
    if (impl->opts.width > 0 && indent >= impl->opts.width - ansi_left_margin_due(impl)) return 0;
    return indent;
}

static int ansi_pre_code_content_limit(const mdf_impl *impl)
{
    int used;

    used = impl->ansi_col + ansi_left_margin_due(impl) + impl->ansi_pending_space + ansi_pre_code_list_indent(impl);
    return used < impl->opts.width ? impl->opts.width - used : 0;
}

/* The opening quote may itself occupy several rows. Its last physical
 * column alone cannot decide whether to put code beside the markers. */
static int ansi_pre_code_quote_fills_line(const mdf_impl *impl)
{
    int depth;

    depth = impl->quote_depth > 0 ? impl->quote_depth : (impl->quote_wrap_active ? 1 : 0);
    return depth && impl->opts.width > 0 &&
           ansi_line_start_quote_prefix_indent(impl) + depth * 2 >= impl->opts.width - impl->opts.margin_left;
}

/* Wrap once per segment. A marker may keep its following space on the
 * same line only if that line has room for the elision decision. */
static int ansi_wrap_pre_code_segment(mdf_impl *impl, mdf_sink *sink, char first)
{
    ansi_pre_wrap_state state;

    /* A resize can exhaust even a freshly emitted prefix. Never pass
     * zero remaining columns to the segment writer as unlimited width. */
    if (!impl->pre_code_can_wrap && ansi_pre_code_content_limit(impl)) return 0;
    if (first == ' ' && ansi_pre_code_space_starts_wrap_prefix(impl) && ansi_pre_code_content_limit(impl))
        return 0;
    if (impl->code_style_open && MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        impl->code_style_open = 0;
    }
    if (ansi_pre_code_quote_fills_line(impl)) {
        /* Repeating these markers would leave no column for code. */
        if (ansi_emit_plain_newline(impl, sink) != 0) return -1;
    } else {
        int rc;

        ansi_pre_wrap_state_capture(&state, impl);
        ansi_pre_wrap_state_suspend(impl);
        rc = ansi_emit_newline(impl, sink);
        ansi_pre_wrap_state_restore(impl, &state);
        if (rc != 0) return -1;
    }
    /* ansi_emit_newline already counted the quote prefix and its margin.
     * Use that cursor for both the hanging indent and the segment. */
    impl->pre_code_can_wrap = 0;
    impl->pre_code_prefix_state = 2;
    if (impl->pre_code_wrap_indent > 0 && impl->pre_code_wrap_indent < ansi_pre_code_content_limit(impl)) {
        if (ansi_write_spaces(impl, sink, (size_t)impl->pre_code_wrap_indent) != 0) return -1;
    }
    impl->code_style_open = 0;
    return 0;
}

static int ansi_emit_inline_code_wrap_newline(mdf_impl *impl, mdf_sink *sink)
{
    if (MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
    }
    if (ansi_emit_newline(impl, sink) != 0) {
        return -1;
    }
    return 0;
}

enum { ANSI_EMPH_AFTER_ITEM = 3, ANSI_EMPH_IN_CODE };

/* During resize the closer has already restored the delimiter context,
 * but an undecided code span still inherits the enclosing style. */
static int ansi_code_in_emphasis(const mdf_impl *impl)
{
    return impl->inline_emph_streaming == ANSI_EMPH_IN_CODE ||
           impl->inline_emph_streaming == ANSI_EMPH_AFTER_ITEM;
}

static const char *ansi_inline_code_style(mdf_impl *impl, char *buf, size_t cap)
{
    const char *code;
    const char *outer;

    code = mdf_theme_code_inline(impl);
    if (!ansi_code_in_emphasis(impl)) return code;
    /* Code supplies the color. Reapply the enclosing attributes at a
     * span start or after a wrap reset, in the same write as the code. */
    outer = ansi_inline_emphasis_prefix(impl, 1, NULL, 0);
    if (!impl->ansi_pending_emit_leading_space &&
        impl->ansi_active_inline_style == outer && !impl->ansi_pending_inline_style &&
        !impl->ansi_pending_style_reset && !impl->quote_text_open) return code;
    return ansi_join_styles(outer, code, buf, cap);
}

static const char *ansi_inline_code_style_prefix(mdf_impl *impl, int *style_open, char *buf, size_t cap)
{
    if (!*style_open && MDF_ANSI_STYLED(impl)) {
        *style_open = 1;
        return ansi_inline_code_style(impl, buf, cap);
    }
    return NULL;
}

static int ansi_inline_code_delim(unsigned long cp)
{
    return cp == '(' || cp == ')' || cp == '{' || cp == '}' ||
           cp == '[' || cp == ']' || cp == '<' || cp == '>' ||
           cp == '.' || cp == ',' || cp == ';' || cp == ':' ||
           cp == '/' || cp == '\\';
}

static int ansi_active_inline_style_is_code(mdf_impl *impl)
{
    return impl->ansi_active_inline_style != NULL &&
           strcmp(impl->ansi_active_inline_style, mdf_theme_code_inline(impl)) == 0;
}

static int ansi_line_has_only_list_prefix(mdf_impl *impl)
{
    return impl->list_item_open &&
           impl->ansi_wrap_indent > 0 &&
           impl->ansi_col + (impl->ansi_pending_space ? 1 : 0) == ansi_current_rendered_prefix_width(impl);
}

static int ansi_write_inline_code_wrapped(mdf_impl *impl, mdf_sink *sink, const char *text, size_t len)
{
    char style[160];
    size_t seg_start;
    size_t i;
    int limit;
    int prefix_width;
    int allow_prefix_overflow;
    int preserve_prefix_line;
    int style_open;

    limit = impl->opts.width > 0 ? impl->opts.width : 0;
    /* A hanging indent that fills the line is omitted on continuation.
     * Only the prefix actually emitted can rule out gaining room by wrapping. */
    prefix_width = ansi_current_rendered_prefix_width(impl);
    allow_prefix_overflow = limit > 0 && impl->ansi_col > 0 && impl->ansi_col == prefix_width;
    /* Margins occupy columns but do not turn a simple bullet into a
     * longer structural prefix. Keep delimiter wrapping for either inset. */
    preserve_prefix_line = allow_prefix_overflow && len > 0 &&
                           (text[0] == '(' || text[0] == '[' || text[0] == '{') &&
                           ansi_continuation_prefix_width(impl) > 2;
    style_open = 0;
    if (limit <= 0 || impl->ansi_col == 0 || preserve_prefix_line ||
        impl->ansi_col + (int)visible_cols(text, len) <= limit) {
        if (ansi_write_code_segment_with_prefix(impl,
                                                sink,
                                                ansi_inline_code_style_prefix(impl, &style_open, style, sizeof(style)),
                                                text,
                                                len,
                                                limit) != 0) return -1;
        if (style_open && MDF_ANSI_STYLED(impl)) {
            impl->ansi_pending_style_reset = 1;
        }
        return 0;
    }
    seg_start = 0;
    for (i = 0; i < len; ) {
        unsigned long cp;
        size_t adv;
        size_t end;
        size_t seg_cols;

        adv = utf8_decode_codepoint(text + i, len - i, &cp);
        if (adv == 0) break;
        if (!ansi_inline_code_delim(cp)) {
            i += adv;
            continue;
        }
        end = i + adv;
        seg_cols = visible_cols(text + seg_start, end - seg_start);
        if (limit > 0 && impl->ansi_col > 0 && impl->ansi_col + (int)seg_cols > limit && !allow_prefix_overflow && !preserve_prefix_line) {
            if (style_open) {
                if (ansi_emit_inline_code_wrap_newline(impl, sink) != 0) return -1;
                style_open = 0;
            } else if (ansi_emit_newline(impl, sink) != 0) {
                return -1;
            }
        }
        if (ansi_write_inline_code_segment_with_prefix(impl,
                                                       sink,
                                                       ansi_inline_code_style_prefix(impl, &style_open, style, sizeof(style)),
                                                       text + seg_start,
                                                       end - seg_start,
                                                       limit) != 0) return -1;
        allow_prefix_overflow = 0;
        seg_start = end;
        i = end;
    }
    if (seg_start < len) {
        size_t seg_cols;

        seg_cols = visible_cols(text + seg_start, len - seg_start);
        if (limit > 0 && impl->ansi_col > 0 && impl->ansi_col + (int)seg_cols > limit && !allow_prefix_overflow && !preserve_prefix_line) {
            if (style_open) {
                if (ansi_emit_inline_code_wrap_newline(impl, sink) != 0) return -1;
                style_open = 0;
            } else if (ansi_emit_newline(impl, sink) != 0) {
                return -1;
            }
        }
        if (ansi_write_inline_code_segment_with_prefix(impl,
                                                       sink,
                                                       ansi_inline_code_style_prefix(impl, &style_open, style, sizeof(style)),
                                                       text + seg_start,
                                                       len - seg_start,
                                                       limit) != 0) return -1;
    }
    if (style_open && MDF_ANSI_STYLED(impl)) {
        impl->ansi_pending_style_reset = 1;
    }
    return 0;
}

static int ansi_write_plain_source_code_wrapped(mdf_impl *impl, mdf_sink *sink, mdf_text_view source)
{
    size_t seg_start;
    size_t i;
    int limit;

    limit = impl->opts.width > 0 ? impl->opts.width : 0;
    if (limit > 0 && impl->ansi_col > 0 && impl->ansi_col + (int)ansi_source_columns(impl, source) > limit) {
        for (i = 0; i < source.len; ) {
            unsigned long cp;
            size_t adv;
            size_t cols;

            adv = ansi_source_decode(impl, source, i, &cp);
            if (adv == 0) break;
            cols = utf8_display_width(cp);
            if (cp == ' ' && i + adv < source.len && ascii_is_alnum_char(((char)ansi_source_byte(impl, source, i + adv)))) {
                size_t j;
                size_t tail_cols;

                j = i + adv;
                while (j < source.len && ascii_is_alnum_char(((char)ansi_source_byte(impl, source, j)))) {
                    j++;
                }
                tail_cols = ansi_source_columns(impl, mdf_text_slice(source, i + adv, j - (i + adv)));
                if (impl->ansi_col > 0 && impl->ansi_col + 1 + (int)tail_cols > limit) {
                    if (ansi_emit_newline(impl, sink) != 0) return -1;
                }
            }
            if (impl->ansi_col > limit ||
                (impl->ansi_col + (int)cols >= limit && isalnum((unsigned char)((char)ansi_source_byte(impl, source, i))))) {
                if (ansi_emit_newline(impl, sink) != 0) return -1;
            }
            if (ansi_emit_text(impl, sink, mdf_text_slice(source, i, adv), NULL, 0) != 0) return -1;
            i += adv;
        }
        return 0;
    }
    seg_start = 0;
    for (i = 0; i < source.len; ) {
        unsigned long cp;
        size_t adv;
        size_t end;
        size_t seg_cols;

        adv = ansi_source_decode(impl, source, i, &cp);
        if (adv == 0) break;
        if (!ansi_inline_code_delim(cp)) {
            i += adv;
            continue;
        }
        end = i + adv;
        seg_cols = ansi_source_columns(impl, mdf_text_slice(source, seg_start, end - seg_start));
        if (limit > 0 && impl->ansi_col > 0 && impl->ansi_col + (int)seg_cols > limit) {
            if (ansi_emit_newline(impl, sink) != 0) return -1;
        }
        if (ansi_write_source_code_segment_with_prefix(impl, sink, NULL, mdf_text_slice(source, seg_start, end - seg_start), limit) != 0) return -1;
        seg_start = end;
        i = end;
    }
    if (seg_start < source.len) {
        size_t seg_cols;

        seg_cols = ansi_source_columns(impl, mdf_text_slice(source, seg_start, source.len - seg_start));
        if (limit > 0 && impl->ansi_col > 0 && impl->ansi_col + (int)seg_cols > limit) {
            if (ansi_emit_newline(impl, sink) != 0) return -1;
        }
        if (ansi_write_source_code_segment_with_prefix(impl, sink, NULL, mdf_text_slice(source, seg_start, source.len - seg_start), limit) != 0) return -1;
    }
    return 0;
}


static int ansi_write_code_rune_utf8(mdf_impl *impl, mdf_sink *sink, unsigned long cp)
{
    char buf[4];
    size_t n;

    if (cp < 0x80UL) {
        buf[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800UL) {
        buf[0] = (char)(0xc0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3f));
        n = 2;
    } else if (cp < 0x10000UL) {
        buf[0] = (char)(0xe0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        buf[2] = (char)(0x80 | (cp & 0x3f));
        n = 3;
    } else {
        buf[0] = (char)(0xf0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
        buf[3] = (char)(0x80 | (cp & 0x3f));
        n = 4;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (mdf_emit_all(impl, sink, buf, n) != 0) return -1;
    impl->ansi_col += (int)utf8_display_width(cp);
    impl->ansi_prev_char = buf[n - 1];
    return 0;
}


static int ansi_code_prefix_pending(const char *prefix)
{
    return prefix != NULL && (prefix[0] != '\0' || prefix == ansi_pre_code_reopen_prefix_marker);
}

static int ansi_emit_buffer_append_code_prefix(mdf_impl *impl, const char *prefix)
{
    if (prefix == NULL) {
        return 0;
    }
    /* An adjacent code span has no separator to consume the reset
     * from the preceding emphasis. Include it in the first code write. */
    if (impl->quote_text_open || impl->ansi_pending_style_reset) {
        if (mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) {
            return -1;
        }
        impl->quote_text_open = 0;
        impl->ansi_pending_style_reset = 0;
    }
    if (prefix == ansi_pre_code_reopen_prefix_marker) {
        return mdf_emit_buffer_append(impl, "\033[0m", 4) == 0 &&
               mdf_emit_buffer_append_cstr(impl, mdf_theme_code_block(impl)) == 0 ? 0 : -1;
    }
    return mdf_emit_buffer_append_cstr(impl, prefix);
}

static int ansi_emit_code_prefix(mdf_impl *impl, mdf_sink *sink, const char *prefix)
{
    if (!ansi_code_prefix_pending(prefix)) {
        return 0;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (mdf_emit_buffer_reset(impl) != 0 ||
        ansi_emit_buffer_append_code_prefix(impl, prefix) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    return mdf_emit_buffer_commit(impl, sink);
}

static int ansi_code_effective_segment_limit(mdf_impl *impl, int limit)
{
    int effective_limit;

    if (impl->in_pre && limit > 0) return ansi_pre_code_content_limit(impl);
    effective_limit = limit;
    if (limit > 0 && (impl->opts.margin_left > 0 || impl->opts.margin_right > 0)) {
        if (impl->ansi_col > 0 && impl->ansi_col < effective_limit) {
            effective_limit -= impl->ansi_col;
        } else if (impl->ansi_col == 0 && impl->opts.margin_left > 0) {
            effective_limit -= impl->opts.margin_left;
        }
        if (effective_limit < 1) {
            effective_limit = 1;
        }
    }
    return effective_limit;
}

static int ansi_write_inline_code_segment_with_prefix(mdf_impl *impl, mdf_sink *sink, const char *prefix, const char *segment, size_t len, int limit)
{
    size_t width;
    size_t off;
    int emitted;
    int prefix_pending;
    int effective_limit;

    width = visible_cols(segment, len);
    effective_limit = ansi_code_effective_segment_limit(impl, limit);
    prefix_pending = ansi_code_prefix_pending(prefix);
    if (effective_limit == 1 && width > (size_t)effective_limit) {
        if (ansi_emit_code_prefix(impl, sink, prefix) != 0) return -1;
        return ansi_write_code_rune_utf8(impl, sink, 0x2026UL);
    }
    off = 0;
    emitted = 0;
    while (off < len) {
        unsigned long cp;
        size_t adv;
        int cols;

        adv = utf8_decode_codepoint(segment + off, len - off, &cp);
        if (adv == 0) break;
        cols = (int)utf8_display_width(cp);
        /* Reserve the ellipsis before accepting a two-column rune. */
        if (effective_limit > 0 && width > (size_t)effective_limit && emitted + cols >= effective_limit) {
            if (prefix_pending && ansi_emit_code_prefix(impl, sink, prefix) != 0) return -1;
            return ansi_write_code_rune_utf8(impl, sink, 0x2026UL);
        }
        if (prefix_pending) {
            if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
            if (mdf_emit_buffer_reset(impl) != 0 ||
                ansi_emit_buffer_append_code_prefix(impl, prefix) != 0 ||
                mdf_emit_buffer_append(impl, segment + off, adv) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
            ansi_update_visible_output_state(impl, segment + off, adv);
            prefix_pending = 0;
        } else if (ansi_write_code_rune_utf8(impl, sink, cp) != 0) {
            return -1;
        }
        emitted += cols;
        off += adv;
    }
    return 0;
}

static int ansi_write_source_code_segment_with_prefix(mdf_impl *impl, mdf_sink *sink, const char *prefix, mdf_text_view source, int limit)
{
    size_t width;
    size_t off;
    int emitted;
    int effective_limit;

    width = ansi_source_columns(impl, source);
    effective_limit = ansi_code_effective_segment_limit(impl, limit);
    if (effective_limit <= 0 || width <= (size_t)effective_limit) {
        int has_prefix;

        has_prefix = ansi_code_prefix_pending(prefix);
        if (has_prefix || source.len > 0) {
            if (source.len > 0 && ansi_ensure_left_margin(impl, sink) != 0) return -1;
            if (source.len > 4096 && source.parts[0].word != NULL && source.parts[0].word->file != NULL && prefix == NULL) {
                if (ansi_emit_raw_source(impl, sink, 0, NULL, source) != 0) return -1;
                ansi_update_visible_source_state(impl, source);
                return 0;
            }
            if (mdf_emit_buffer_reset(impl) != 0 ||
                ansi_emit_buffer_append_code_prefix(impl, prefix) != 0 ||
                ansi_append_text(impl, source) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
            ansi_update_visible_source_state(impl, source);
        }
        return 0;
    }
    if (ansi_code_prefix_pending(prefix)) {
        if (ansi_emit_code_prefix(impl, sink, prefix) != 0) return -1;
    }
    if (effective_limit == 1) {
        return ansi_write_code_rune_utf8(impl, sink, 0x2026UL);
    }
    off = 0;
    emitted = 0;
    while (off < source.len) {
        unsigned long cp;
        size_t adv;

        adv = ansi_source_decode(impl, source, off, &cp);
        if (adv == 0) break;
        emitted += (int)utf8_display_width(cp);
        if (emitted >= effective_limit) break;
        if (ansi_write_code_rune_utf8(impl, sink, cp) != 0) return -1;
        off += adv;
    }
    return ansi_write_code_rune_utf8(impl, sink, 0x2026UL);
}

static int ansi_write_code_segment_with_prefix(mdf_impl *impl, mdf_sink *sink, const char *prefix, const char *segment, size_t len, int limit)
{
    return ansi_write_source_code_segment_with_prefix(impl, sink, prefix, mdf_text_memory(segment, len), limit);
}

static int ansi_pre_code_delimiter(unsigned long cp)
{
    return cp == '(' || cp == ')' || cp == '{' || cp == '}' ||
           cp == '[' || cp == ']' || cp == '<' || cp == '>' ||
           cp == '.' || cp == ',' || cp == ';' || cp == ':' ||
           cp == '-' || cp == '#' ||
           cp == '/' || cp == '\\';
}

static int ansi_write_preformatted_code(mdf_impl *impl, mdf_sink *sink, const char *text, size_t len)
{
    size_t seg_start;
    size_t i;
    int limit;

    limit = impl->opts.width > 0 ? impl->opts.width : 0;
    if (!impl->pre_code_overlong && len && ansi_word_fits_here(impl, visible_cols(text, len), 0)) {
        const char *prefix;
        size_t marker;

        if (ansi_pre_code_prepare_segment(impl, sink, text, len, &prefix) != 0) return -1;
        marker = 0;
        while (marker < len && text[marker] == ' ') {
            marker++;
        }
        if (MDF_ANSI_STYLED(impl) &&
            marker + 1 < len &&
            (text[marker] == '-' || text[marker] == '#') &&
            text[marker + 1] == ' ') {
            size_t prefix_len;

            prefix_len = prefix == NULL ? 0 : strlen(prefix);
            if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
            if (mdf_emit_buffer_reset(impl) != 0 ||
                mdf_emit_buffer_append(impl, prefix, prefix_len) != 0 ||
                mdf_emit_buffer_append(impl, text, marker + 1) != 0 ||
                mdf_emit_buffer_append(impl, "\033[0m", 4) != 0 ||
                mdf_emit_buffer_append_cstr(impl, mdf_theme_code_block(impl)) != 0 ||
                mdf_emit_buffer_append(impl, text + marker + 1, len - marker - 1) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
            ansi_update_visible_output_state(impl, text, len);
            ansi_pre_code_note_segment(impl, text, len);
            return 0;
        }
        if (ansi_write_code_segment_with_prefix(impl, sink, prefix, text, len, limit) != 0) return -1;
        ansi_pre_code_note_segment(impl, text, len);
        return 0;
    }
    seg_start = 0;
    for (i = 0; i < len; ) {
        unsigned long cp;
        size_t adv;
        const char *prefix;
        size_t segment_len;

        adv = utf8_decode_codepoint(text + i, len - i, &cp);
        if (adv == 0) break;
        i += adv;
        if (i < len && !ansi_pre_code_delimiter(cp)) continue;
        segment_len = i - seg_start;
        if (!ansi_word_fits_here(impl, visible_cols(text + seg_start, segment_len), 0) &&
            ansi_wrap_pre_code_segment(impl, sink, text[seg_start]) != 0) return -1;
        if (ansi_pre_code_prepare_segment(impl, sink, text + seg_start, segment_len, &prefix) != 0) return -1;
        if (ansi_write_inline_code_segment_with_prefix(impl, sink, prefix, text + seg_start, segment_len, limit) != 0)
            return -1;
        ansi_pre_code_note_segment(impl, text + seg_start, segment_len);
        seg_start = i;
    }
    return 0;
}

static int ansi_emit_pre_code_indent(mdf_impl *impl, mdf_sink *sink)
{
    int i;
    int indent;

    indent = ansi_pre_code_list_indent(impl);
    for (i = 0; i < indent; i++) {
        if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
        impl->ansi_col++;
    }
    return 0;
}

static int ansi_emit_pre_code_prefix(mdf_impl *impl, mdf_sink *sink, size_t len)
{
    if (len == 0) return 0;
    if (ansi_flush_pending_space(impl, sink) != 0 || ansi_emit_pre_code_indent(impl, sink) != 0) return -1;
    if (ansi_write_preformatted_code(impl, sink, impl->pre_code_buf, len) != 0) {
        return -1;
    }
    impl->pre_code_len -= len;
    if (impl->pre_code_len != 0) memmove(impl->pre_code_buf, impl->pre_code_buf + len, impl->pre_code_len);
    impl->pre_code_columns = 0;
    impl->pre_code_scanned = 0;
    return 0;
}

int ansi_flush_pre_code_buffer(mdf_impl *impl, mdf_sink *sink)
{
    return ansi_emit_pre_code_prefix(impl, sink, impl->pre_code_len);
}

/* When the quote leaves no room for code, its markers occupy their
 * own row just as they do on the opening line. Never move a separator
 * to the next row or elide code to keep it beside the last marker. */
static int ansi_pre_code_quote_line(mdf_impl *impl, mdf_sink *sink)
{
    size_t depth;
    size_t i;

    if (ansi_emit_pre_code_indent(impl, sink) != 0) return -1;
    depth = impl->pre_code_quote_remaining / 2;
    impl->pre_code_quote_remaining = 0;
    impl->pre_code_quote_emitted = 1;
    for (i = 0; i < depth; i++) {
        if (i > 0) {
            if (impl->ansi_col >= impl->opts.width - 1) {
                if (ansi_write_newline(impl, sink) != 0) return -1;
            } else if (ansi_write_spaces(impl, sink, 1) != 0) return -1;
        }
        if (ansi_emit_quote_marker(impl, sink, 0) != 0) return -1;
        impl->ansi_col++;
    }
    return ansi_write_newline(impl, sink);
}

/* A fitting code line is one emission. Once it overflows, each delimiter
 * decides a segment. A segment wider than the line already has a final
 * ellipsis, so consume its hidden tail without retaining it. */
static int ansi_feed_pre_code(mdf_impl *impl, mdf_sink *sink, const char *text, size_t len)
{
    size_t i;
    size_t limit;

    limit = (size_t)ansi_pre_code_content_limit(impl);
    for (i = 0; i < len; i++) {
        if (impl->pre_code_elided) {
            if (ansi_pre_code_delimiter((unsigned char)text[i])) impl->pre_code_elided = 0;
            continue;
        }
        if (ansi_inline_append(impl, &impl->pre_code_buf, &impl->pre_code_len,
                               &impl->pre_code_cap, text + i, 1) != 0) return -1;
        while (impl->pre_code_scanned < impl->pre_code_len) {
            const char *unit;
            size_t left;
            size_t need;
            unsigned long cp;

            unit = impl->pre_code_buf + impl->pre_code_scanned;
            left = impl->pre_code_len - impl->pre_code_scanned;
            need = utf8_expected_len((unsigned char)*unit);
            if (left < need && (left == 1 || utf8_continuation_byte(unit[left - 1]))) break;
            impl->pre_code_scanned += utf8_decode_codepoint(unit, left, &cp);
            impl->pre_code_columns += utf8_display_width(cp);
            if (!impl->pre_code_overlong) {
                size_t end;

                if (impl->pre_code_columns <= limit) continue;
                impl->pre_code_overlong = 1;
                end = impl->pre_code_scanned;
                while (end && !ansi_pre_code_delimiter((unsigned char)impl->pre_code_buf[end - 1])) end--;
                if (end) {
                    if (ansi_emit_pre_code_prefix(impl, sink, end) != 0) return -1;
                    limit = (size_t)ansi_pre_code_content_limit(impl);
                    continue;
                }
            }
            /* The first rune that no longer fits decides the wrap. Only
             * then is the actual room on the continuation known. */
            if (impl->pre_code_columns > limit) {
                if (ansi_wrap_pre_code_segment(impl, sink, impl->pre_code_buf[0]) != 0) return -1;
                limit = (size_t)ansi_pre_code_content_limit(impl);
            }
            if (ansi_pre_code_delimiter(cp) || impl->pre_code_columns > limit) {
                impl->pre_code_elided = !ansi_pre_code_delimiter(cp);
                if (ansi_emit_pre_code_prefix(impl, sink, impl->pre_code_scanned) != 0) return -1;
                limit = (size_t)ansi_pre_code_content_limit(impl);
            }
        }
    }
    return 0;
}

static void ansi_clear_nested_emphasis(mdf_impl *impl)
{
    impl->inline_emph_nested_delim = 0;
    impl->inline_emph_nested_count = 0;
    impl->inline_emph_nested_close_count = 0;
    impl->inline_emph_nested_committed = 0;
    impl->inline_emph_parent_delim = 0;
    impl->inline_emph_parent_count = 0;
    impl->inline_emph_parent_committed = 0;
}

static int ansi_finish_streamed_emphasis(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->inline_emph_streaming) {
        if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
        if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 1) != 0) return -1;
        /* An unmatched opener ends with its block. Keep the reset for
         * the sink, but never resume this style in the next block. */
        if (MDF_ANSI_STYLED(impl)) impl->ansi_pending_style_reset = 1;
        impl->ansi_active_inline_style = NULL;
        impl->ansi_pending_inline_style = NULL;
    }
    ansi_inline_clear_emphasis_state(impl);
    return 0;
}

/* Rejecting an entity need not resolve the surrounding styled word. */
static int ansi_append_literal_entity(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE &&
        ansi_flush_word(impl, sink) != 0) return -1;
    if (ansi_write_visible_cstr(impl, sink, "&") != 0) return -1;
    if (impl->inline_entity_len > 0 && ansi_write_visible(impl, sink, impl->inline_entity, impl->inline_entity_len) != 0) return -1;
    impl->inline_mode = 0;
    impl->inline_entity_len = 0;
    return 0;
}

/* A rejected parenthesized link or code span owns the undecided '(' too. */
static int ansi_restore_outer_paren(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->inline_outer_paren_pending) return 0;
    impl->inline_outer_paren_pending = 0;
    return ansi_write_visible_char(impl, sink, '(');
}

/* A rejected label can be a bracketed query parameter. Put its bytes
 * back into the pending word before resolving any surrounding style. */
static int ansi_restore_literal_link(mdf_impl *impl, mdf_sink *sink)
{
    int mode;

    mode = impl->inline_mode;
    impl->inline_mode = 0;
    if (ansi_restore_outer_paren(impl, sink) != 0) return -1;
    if (ansi_write_visible_cstr(impl, sink, "[") != 0) return -1;
    if (impl->inline_text_len > 0 && ansi_write_visible(impl, sink, impl->inline_text, impl->inline_text_len) != 0) return -1;
    if (mode >= 2) {
        if (ansi_write_visible_cstr(impl, sink, "]") != 0) return -1;
    }
    if (mode >= 3) {
        if (ansi_write_visible_cstr(impl, sink, "(") != 0) return -1;
        if (impl->inline_url_len > 0 && ansi_write_visible(impl, sink, impl->inline_url, impl->inline_url_len) != 0) return -1;
    }
    impl->inline_text_len = 0;
    impl->inline_url_len = 0;
    return 0;
}

/* Restore rejected syntax to the enclosing style's current word. Its
 * first word may still be separate from the ordinary word after punctuation. */
static int ansi_restore_emphasis_text(mdf_impl *impl, mdf_sink *sink, const char *text, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        if (text[i] == ' ') {
            if (ansi_inline_emit_streamed_emphasis_char(impl, sink, ' ') != 0) return -1;
        } else if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, text[i]) != 0) return -1;
    }
    return 0;
}

/* A rejected code span can contain the enclosing emphasis closer.
 * Reclassify its undecided bytes in order, including any pending escapes
 * or entities before a literal tick. Ticks cannot reopen their own storage. */
static int ansi_restore_emphasis_code(mdf_impl *impl, mdf_sink *sink)
{
    size_t len;
    size_t ticks;
    int rc;

    len = impl->inline_code_len;
    ticks = impl->inline_code_pending_ticks;
    impl->inline_mode = 5;
    impl->inline_emph_streaming = 2;
    if (!impl->ansi_active_inline_style && !impl->ansi_pending_inline_style &&
        ansi_resume_outer_style(impl, NULL) != 0) return -1;
    if (ansi_write_backticks(impl, sink, impl->inline_code_delim_len) != 0) return -1;
    impl->inline_code_len = 0;
    impl->inline_code_delim_len = 0;
    impl->inline_code_pending_ticks = 0;
    /* A rejected URL bracket can itself reenter the inline parser.
     * Keep the code store read-only throughout that nested recovery. */
    impl->inline_code_recovering = 1;
    rc = ansi_process_text(impl, sink, impl->inline_code, len, 0);
    while (!rc && ticks--) rc = ansi_process_text(impl, sink, "`", 1, 0);
    impl->inline_code_recovering = 0;
    return rc;
}

static int ansi_recover_inline_literal(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->inline_emph_streaming == ANSI_EMPH_IN_CODE &&
        ansi_restore_emphasis_code(impl, sink) != 0) return -1;
    /* At a block boundary even an unclosed label belongs to the URL.
     * Return its undecided bytes (including a trailing escape) first.
     * They can end in an entity, punctuation or a closing style run. */
    if (ansi_resolve_trailing_escape(impl, sink) != 0) return -1;
    if (impl->inline_url_bracket && ansi_restore_url_bracket(impl, sink) != 0) return -1;
    if (ansi_resolve_inline_boundary(impl, sink) != 0) return -1;
    if (ansi_flush_link_tail(impl, sink) != 0) return -1;
    if (ansi_flush_pending_exact_fallback(impl, sink, '\0') != 0) return -1;
    if (ansi_emit_pending_html_nbsp(impl, sink, '\0') != 0) return -1;
    if (impl->inline_emph_pending && impl->inline_mode >= 1 && impl->inline_mode <= 3 &&
        ansi_restore_literal_link(impl, sink) != 0) return -1;
    if (impl->inline_mode == 6 && ansi_append_literal_entity(impl, sink) != 0) return -1;
    if (impl->inline_outer_paren_candidate) {
        if (ansi_write_visible_cstr(impl, sink, "(") != 0) return -1;
        impl->inline_outer_paren_candidate = 0;
    }
    if (impl->inline_emph_pending) {
        if (ansi_inline_emit_pending_emphasis(impl, sink, impl->inline_emph_after_word ? 0 : ansi_pending_word_columns(impl)) != 0) return -1;
    }
    if (impl->inline_mode == 0) {
        return 0;
    }
    if (impl->inline_mode == 4 || impl->inline_mode == 8 || impl->inline_mode == 9) {
        if (ansi_restore_outer_paren(impl, sink) != 0) return -1;
        if (ansi_write_backticks(impl, sink, impl->inline_code_delim_len) != 0) return -1;
        if (impl->inline_code_len > 0 && ansi_write_visible(impl, sink, impl->inline_code, impl->inline_code_len) != 0) return -1;
        if (ansi_write_backticks(impl, sink, impl->inline_code_pending_ticks) != 0) return -1;
        impl->inline_mode = 0;
        impl->inline_code_len = 0;
        impl->inline_code_delim_len = 0;
        impl->inline_code_pending_ticks = 0;
        return 0;
    }
    if (impl->inline_mode == 5) {
        int i;

        /* Plain text ends the closer. In *hello world*-test* the final
         * star is literal. Malformed mixed runs have no supported parse.
         * Keep the local escape recovery (_*(_\*__ ] renders as *(*])
         * even if it leaves stray markers. Never revisit prior writes. */
        if (!impl->inline_emph_streaming && impl->ansi_pending_final_emph_style &&
            impl->ansi_pending_final_emph_suffix != ANSI_EMPH_TEXT_SUFFIX) {
            if (ansi_flush_word(impl, sink) != 0) return -1;
            ansi_inline_clear_emphasis_state(impl);
            return 0;
        }
        if (impl->inline_emph_streaming)
            return ansi_finish_streamed_emphasis(impl, sink);
        for (i = 0; i < impl->inline_emph_count; i++) {
            if (ansi_write_visible_char(impl, sink, impl->inline_emph_delim) != 0) return -1;
        }
        if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
        if (impl->emph_word.len > 0 && ansi_write_visible_source(impl, sink, mdf_text_word(&impl->emph_word)) != 0) return -1;
        for (i = 0; i < impl->inline_emph_close_count; i++) {
            if (ansi_write_visible_char(impl, sink, impl->inline_emph_delim) != 0) return -1;
        }
        impl->inline_mode = 0;
        mdf_word_clear(&impl->emph_word);
        impl->inline_emph_count = 0;
        impl->inline_emph_close_count = 0;
        impl->inline_emph_pending = 0;
        impl->inline_emph_streaming = 0;
        ansi_clear_nested_emphasis(impl);
        return 0;
    }
    if (impl->inline_mode >= 10 && impl->inline_mode <= 13) {
        int mode;

        mode = impl->inline_mode;
        impl->inline_mode = 5;
        if (mode != 13) {
            if (ansi_restore_emphasis_text(impl, sink, "[", 1) != 0 ||
                ansi_restore_emphasis_text(impl, sink, impl->inline_text, impl->inline_text_len) != 0) return -1;
            if (mode >= 11 && ansi_restore_emphasis_text(impl, sink, "]", 1) != 0) return -1;
        }
        if (mode >= 12) {
            if (ansi_restore_emphasis_text(impl, sink, mode == 12 ? "(" : "<", 1) != 0 ||
                ansi_restore_emphasis_text(impl, sink, impl->inline_url, impl->inline_url_len) != 0) return -1;
        }
        impl->inline_text_len = 0;
        impl->inline_url_len = 0;
        return 0;
    }
    if (impl->inline_mode == 7) {
        if (ansi_write_visible_cstr(impl, sink, "<") != 0) return -1;
        if (impl->inline_url_len > 0 && ansi_write_visible(impl, sink, impl->inline_url, impl->inline_url_len) != 0) return -1;
        impl->inline_mode = 0;
        impl->inline_url_len = 0;
        return 0;
    }
    if (ansi_restore_literal_link(impl, sink) != 0) return -1;
    impl->inline_code_len = 0;
    impl->inline_code_delim_len = 0;
    impl->inline_code_pending_ticks = 0;
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_count = 0;
    impl->inline_emph_close_count = 0;
    impl->inline_emph_pending = 0;
    impl->inline_emph_after_word = 0;
    impl->inline_emph_parenthesized = 0;
    impl->inline_emph_streaming = 0;
    ansi_clear_nested_emphasis(impl);
    impl->inline_entity_len = 0;
    return 0;
}

int ansi_inline_flush_literal(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_recover_inline_literal(impl, sink) != 0) return -1;
    /* A rejected link or code span resumes its enclosing emphasis. At a structural
     * boundary finish that span now, including any nested delimiters. */
    if (impl->inline_mode == 5) return ansi_finish_streamed_emphasis(impl, sink);
    return 0;
}

static size_t ansi_source_first_word_cols(mdf_impl *impl, mdf_text_view text)
{
    size_t i;
    size_t cols;
    size_t adv;
    unsigned long cp;

    cols = 0;
    i = 0;
    while (i < text.len) {
        char c;

        c = (char)ansi_source_byte(impl, text, i);
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            break;
        }
        adv = ansi_source_decode(impl, text, i, &cp);
        if (adv == 0) {
            break;
        }
        cols += utf8_display_width(cp);
        i += adv;
    }
    return cols;
}

static size_t visible_first_word_cols(const char *s, size_t len)
{
    return ansi_source_first_word_cols(NULL, mdf_text_memory(s, len));
}

static size_t visible_cols(const char *s, size_t len)
{
    size_t i;
    size_t cols;
    size_t adv;
    unsigned long cp;

    cols = 0;
    i = 0;
    while (i < len) {
        adv = utf8_decode_codepoint(s + i, len - i, &cp);
        if (adv == 0) {
            break;
        }
        cols += utf8_display_width(cp);
        i += adv;
    }
    return cols;
}

static int ansi_write_direct_text(mdf_impl *impl, mdf_sink *sink, mdf_text_view text)
{
    size_t i;

    i = 0;
    while (i < text.len) {
        unsigned long cp;
        size_t adv;

        adv = ansi_source_marked_rune(impl, text, i, &cp);
        if (adv == 0) {
            break;
        }
        if (adv == 1 && cp < 0x80UL) {
            if (ansi_write_word_byte(impl, sink, ((char)ansi_source_byte(impl, text, i))) != 0) return -1;
        } else {
            if (ansi_emit_text(impl, sink, mdf_text_slice(text, i, adv), NULL, 0) != 0) return -1;
        }
        i += adv;
    }
    return 0;
}


static size_t url_visible_fit_start(const char *s, size_t len, int limit)
{
    size_t i;

    if (limit <= 0) {
        return 0;
    }
    for (i = 0; i + 2 < len; i++) {
        if (s[i] == ':' && s[i + 1] == '/' && s[i + 2] == '/') {
            if ((int)visible_cols(s + i + 3, len - i - 3) <= limit) {
                return i + 3;
            }
            break;
        }
    }
    return 0;
}

/* Placement, initial output and deferred reflow must use the same
 * complete UTF-8 prefix. Only the label is shortened, never the OSC8 URI. */
typedef struct ansi_url_fit {
    size_t start;
    size_t len;
    size_t cols;
    int elide;
} ansi_url_fit;

static ansi_url_fit ansi_fit_autolink(const char *s, size_t len, int limit)
{
    ansi_url_fit fit;

    fit.start = 0;
    fit.len = len;
    fit.cols = visible_cols(s, len);
    fit.elide = 0;
    if (limit <= 0 || fit.cols <= (size_t)limit) return fit;
    fit.start = url_visible_fit_start(s, len, limit);
    if (fit.start) {
        fit.len -= fit.start;
        fit.cols = visible_cols(s + fit.start, fit.len);
        return fit;
    }
    fit.elide = 1;
    fit.cols = 1; /* ellipsis */
    fit.len = 0;
    while (fit.len < len) {
        unsigned long cp;
        size_t adv;
        size_t width;

        adv = utf8_decode_codepoint(s + fit.len, len - fit.len, &cp);
        if (!adv) break;
        width = utf8_display_width(cp);
        if (width > (size_t)limit - fit.cols) break;
        fit.cols += width;
        fit.len += adv;
    }
    return fit;
}

/* Fit to the prefix the continuation will actually emit. A narrow
 * task list can drop the entire hanging indent, including on resize. */
static int ansi_autolink_limit(mdf_impl *impl)
{
    return ansi_terminal_link_wrap(impl) ? 0 : ansi_word_content_limit(impl);
}

static int ansi_autolink_needs_wrap(mdf_impl *impl, size_t cols)
{
    /* A separator can already have been emitted before a resize. With
     * no separator, keep terminal autowrap for zero-right-margin links. */
    return (!ansi_terminal_link_wrap(impl) || impl->ansi_prev_char == ' ') &&
           impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
           !ansi_word_fits_here(impl, cols, 0);
}

/* Retain the reset with the link it precedes. Punctuation or a resize
 * can still change this emission before it reaches the sink. */
static int ansi_capture_autolink(mdf_impl *impl, const char *text, ansi_url_fit fit)
{
    int styled;

    styled = MDF_ANSI_STYLED(impl);
    if (mdf_emit_buffer_reset(impl) != 0 ||
        (styled && impl->ansi_pending_style_reset && mdf_emit_buffer_append_cstr(impl, "\033[0m") != 0) ||
        (styled && mdf_emit_buffer_append_cstr(impl, mdf_theme_link_text(impl)) != 0) ||
        mdf_emit_buffer_append(impl, text + fit.start, fit.len) != 0 ||
        (fit.elide && mdf_emit_buffer_append_cstr(impl, "…") != 0) ||
        ansi_pending_emit_append(impl, impl->emit_buf, impl->emit_len) != 0 ||
        mdf_emit_buffer_reset(impl) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (impl->ansi_pending_style_reset) impl->quote_text_open = 0;
    impl->ansi_pending_style_reset = styled;
    if (fit.start || fit.elide) {
        ansi_update_visible_output_state(impl, text + fit.start, fit.len);
        if (fit.elide) ansi_update_visible_output_state(impl, "…", 3);
    } else ansi_update_url_output_state(impl, text, fit.len);
    return 0;
}

static int ansi_write_styled_source_words(mdf_impl *impl, mdf_sink *sink, mdf_text_view text, const char *style, int open_style, size_t trailing_reserve)
{
    size_t i;
    size_t start;
    size_t cols;
    size_t reserved_cols;
    int wrote_word;
    const char *pending_style;

    wrote_word = 0;
    pending_style = open_style ? style : "";
    i = 0;
    while (i < text.len) {
        while (i < text.len && ((char)ansi_source_byte(impl, text, i)) == ' ') {
            i++;
        }
        if (i >= text.len) {
            break;
        }
        start = i;
        while (i < text.len && ((char)ansi_source_byte(impl, text, i)) != ' ') {
            i++;
        }
        cols = ansi_source_columns(impl, mdf_text_slice(text, start, i - start));
        reserved_cols = cols;
        if (i >= text.len) {
            reserved_cols += trailing_reserve;
        }
        if (wrote_word && impl->opts.width > 0 && impl->ansi_col > 0 && impl->ansi_col + 1 + (int)reserved_cols > impl->opts.width) {
            if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            pending_style = style;
        } else if (wrote_word) {
            if (ansi_write_word_byte(impl, sink, ' ') != 0) return -1;
        }
        if (i >= text.len &&
            trailing_reserve > 0 &&
            impl->word.len > 0 &&
            ansi_source_suffix_trailing_only(impl, mdf_text_word(&impl->word)) &&
            MDF_ANSI_STYLED(impl) &&
            !ansi_word_needs_split(impl, cols + trailing_reserve)) {
            if (ansi_emit_styled_source_reset_suffix(impl, sink, pending_style,
                    mdf_text_slice(text, start, i - start), mdf_text_word(&impl->word)) != 0) return -1;
            mdf_word_clear(&impl->word);
        } else if (ansi_word_needs_split(impl, cols)) {
            if (ansi_write_styled_split_source_full_width(impl, sink, pending_style, mdf_text_slice(text, start, i - start)) != 0) return -1;
        } else {
            size_t split;

            split = 0;
            if (i - start >= 3) {
                size_t k;

                for (k = start + 1; k + 1 < i; k++) {
                    if (((char)ansi_source_byte(impl, text, k)) == ':' &&
                        ascii_is_digit_char(((char)ansi_source_byte(impl, text, k - 1))) &&
                        ascii_is_digit_char(((char)ansi_source_byte(impl, text, k + 1)))) {
                        split = k + 1 - start;
                        break;
                    }
                }
            }
            if (split > 0) {
                if (ansi_emit_text(impl, sink, mdf_text_slice(text, start, split), pending_style, 0) != 0) {
                    return -1;
                }
                if (ansi_emit_text(impl, sink, mdf_text_slice(text, start + split, i - start - split), NULL, 0) != 0) {
                    return -1;
                }
            } else if (ansi_emit_text(impl, sink, mdf_text_slice(text, start, i - start), pending_style, 0) != 0) {
                return -1;
            }
        }
        pending_style = "";
        wrote_word = 1;
    }
    return 0;
}

int ansi_write_styled_words_inner(mdf_impl *impl, mdf_sink *sink, const char *s, size_t len, const char *style, int open_style, size_t trailing_reserve)
{
    return ansi_write_styled_source_words(impl, sink, mdf_text_memory(s, len), style, open_style, trailing_reserve);
}


static int ansi_write_styled_source_span_reserved(mdf_impl *impl, mdf_sink *sink, mdf_text_view source, const char *style, size_t trailing_reserve)
{
    size_t start;
    size_t end;

    if (source.len == 0) {
        return 0;
    }
    start = 0;
    while (start < source.len && ((char)ansi_source_byte(impl, source, start)) == ' ') {
        if (ansi_flush_word(impl, sink) != 0) return -1;
        if (ansi_write_word_byte(impl, sink, ' ') != 0) return -1;
        start++;
    }
    end = source.len;
    while (end > start && ((char)ansi_source_byte(impl, source, end - 1)) == ' ') {
        end--;
    }
    if (end > start && ansi_write_styled_source_words(impl, sink, mdf_text_slice(source, start, end - start), style, 1, trailing_reserve) != 0) return -1;
    while (end < source.len) {
        if (ansi_flush_word(impl, sink) != 0) return -1;
        if (ansi_write_word_byte(impl, sink, ' ') != 0) return -1;
        end++;
    }
    return 0;
}


static size_t inline_backtick_run_len(const char *text, size_t text_len)
{
    size_t len;

    len = 0;
    while (len < text_len && text[len] == '`') len++;
    return len;
}

static int inline_code_span_prefix(const char *text, size_t text_len, const char **inner, size_t *inner_len,
                                   const char **rest, size_t *rest_len)
{
    size_t delim_len;
    size_t i;

    if (text_len < 3 || text[0] != '`') return 0;
    delim_len = inline_backtick_run_len(text, text_len);
    if (delim_len * 2 >= text_len) return 0;
    i = delim_len;
    while (i < text_len) {
        size_t run_len;

        if (text[i] != '`') {
            i++;
            continue;
        }
        run_len = inline_backtick_run_len(text + i, text_len - i);
        if (run_len == delim_len) {
            const char *code_inner;
            size_t code_len;
            size_t j;

            code_inner = text + delim_len;
            code_len = i - delim_len;
            if (code_len >= 2 && code_inner[0] == ' ' && code_inner[code_len - 1] == ' ') {
                for (j = 0; j < code_len; j++) {
                    if (code_inner[j] != ' ') break;
                }
                if (j < code_len) {
                    code_inner++;
                    code_len -= 2;
                }
            }
            *inner = code_inner;
            *inner_len = code_len;
            *rest = text + i + run_len;
            *rest_len = text_len - (i + run_len);
            return *inner_len > 0;
        }
        i += run_len;
    }
    return 0;
}

static const char *ansi_join_styles(const char *prefix, const char *suffix, char *buf, size_t buf_cap)
{
    size_t prefix_len;
    size_t suffix_len;

    if (prefix == NULL || prefix[0] == '\0') {
        return suffix;
    }
    prefix_len = strlen(prefix);
    suffix_len = strlen(suffix);
    if (prefix_len + suffix_len + 1 > buf_cap) {
        return suffix;
    }
    memcpy(buf, prefix, prefix_len);
    memcpy(buf + prefix_len, suffix, suffix_len + 1);
    return buf;
}

static int ansi_emit_buffer_append_osc8_start(mdf_impl *impl, const char *prefix,
                                               const char *url, size_t url_len)
{
    size_t prefix_len;

    prefix_len = prefix == NULL ? 0 : strlen(prefix);
    if (mdf_emit_buffer_append(impl, "\033]8;;", 5) != 0 ||
        mdf_emit_buffer_append(impl, prefix, prefix_len) != 0 ||
        mdf_emit_buffer_append(impl, url, url_len) != 0 ||
        mdf_emit_buffer_append(impl, "\033\\", 2) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    return 0;
}

static int ansi_write_osc8_start(mdf_impl *impl, mdf_sink *sink, const char *prefix, const char *url, size_t url_len)
{
    if (mdf_emit_buffer_reset(impl) != 0 ||
        ansi_emit_buffer_append_osc8_start(impl, prefix, url, url_len) != 0) return -1;
    return mdf_emit_buffer_commit(impl, sink);
}

static int ansi_begin_osc8_link(mdf_impl *impl, mdf_sink *sink, const char *prefix, const char *url, size_t url_len)
{
    if (ansi_write_osc8_start(impl, sink, prefix, url, url_len) != 0) {
        return -1;
    }
    impl->ansi_osc8_active = 1;
    impl->ansi_osc8_pending_reopen = 0;
    impl->ansi_osc8_prefix = prefix == NULL ? "" : prefix;
    impl->ansi_osc8_url = url;
    impl->ansi_osc8_url_len = url_len;
    return 0;
}

static int ansi_close_osc8_link(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->ansi_osc8_active) {
        impl->ansi_osc8_pending_reopen = 0;
        impl->ansi_osc8_prefix = NULL;
        impl->ansi_osc8_url = NULL;
        impl->ansi_osc8_url_len = 0;
        return 0;
    }
    if (mdf_emit_cstr(impl, sink, "\033]8;;\033\\") != 0) {
        return -1;
    }
    impl->ansi_osc8_active = 0;
    impl->ansi_osc8_pending_reopen = 0;
    impl->ansi_osc8_prefix = NULL;
    impl->ansi_osc8_url = NULL;
    impl->ansi_osc8_url_len = 0;
    return 0;
}

static int ansi_suspend_osc8_link_for_newline(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->ansi_osc8_active) {
        return 0;
    }
    if (mdf_emit_cstr(impl, sink, "\033]8;;\033\\") != 0) {
        return -1;
    }
    impl->ansi_osc8_active = 0;
    impl->ansi_osc8_pending_reopen = 1;
    return 0;
}

static int ansi_reopen_osc8_link_if_needed(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->ansi_osc8_pending_reopen) {
        return 0;
    }
    if (impl->ansi_osc8_url == NULL) {
        impl->ansi_osc8_pending_reopen = 0;
        return 0;
    }
    if (ansi_write_osc8_start(impl, sink, impl->ansi_osc8_prefix, impl->ansi_osc8_url, impl->ansi_osc8_url_len) != 0) {
        return -1;
    }
    impl->ansi_osc8_active = 1;
    impl->ansi_osc8_pending_reopen = 0;
    return 0;
}

static size_t ansi_link_tail_escape_end(const char *text, size_t len, size_t off)
{
    size_t end;

    if (off + 1 >= len || text[off] != '\033') return off;
    end = off + 2;
    if (text[off + 1] == '[') {
        while (end < len && text[end] != 'm') end++;
        return end < len ? end + 1 : off;
    }
    while (end + 1 < len && !(text[end] == '\033' && text[end + 1] == '\\')) end++;
    return end + 1 < len ? end + 2 : off;
}

static size_t ansi_link_tail_uri_separator_end(const char *text, size_t len, size_t off)
{
    size_t end;
    size_t escape_end;
    int slash;

    if (off >= len || text[off] != ':') return off;
    end = off + 1;
    for (slash = 0; slash < 2; slash++) {
        while ((escape_end = ansi_link_tail_escape_end(text, len, end)) > end) {
            end = escape_end;
        }
        if (end >= len || text[end] != '/') return off;
        end++;
    }
    return end;
}

static int ansi_emit_split_link_tail(mdf_impl *impl, mdf_sink *sink)
{
    size_t off;
    size_t style_off;
    size_t style_len;

    off = 0;
    style_off = 0;
    style_len = 0;
    while (off < impl->ansi_pending_emit_len) {
        size_t start;
        size_t cols;
        size_t last_rune_start;
        size_t last_rune_width;
        size_t last_rune_style_off;
        size_t last_rune_style_len;
        size_t uri_separator_end;
        unsigned long last_rune_cp;
        char last_rune_previous_char;
        int style_run;
        char last;

        start = off;
        cols = 0;
        last_rune_start = off;
        last_rune_width = 0;
        last_rune_style_off = style_off;
        last_rune_style_len = style_len;
        last_rune_cp = 0;
        uri_separator_end = 0;
        last_rune_previous_char = impl->ansi_prev_char;
        style_run = 0;
        last = impl->ansi_prev_char;
        if (mdf_emit_buffer_reset(impl) != 0 ||
            (start > 0 && mdf_emit_buffer_append(impl, impl->ansi_pending_emit + style_off,
                                                style_len) != 0)) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        while (off < impl->ansi_pending_emit_len) {
            unsigned long cp;
            size_t adv;
            size_t width;

            if (impl->ansi_pending_emit[off] == '\033') {
                size_t end;

                end = ansi_link_tail_escape_end(impl->ansi_pending_emit, impl->ansi_pending_emit_len, off);
                if (end > off) {
                    if (impl->ansi_pending_emit[off + 1] == '[') {
                        if (!style_run) {
                            style_off = off;
                            style_len = 0;
                        }
                        style_len += end - off;
                        style_run = 1;
                    }
                    off = end;
                    continue;
                }
            }
            adv = utf8_decode_codepoint(impl->ansi_pending_emit + off,
                                        impl->ansi_pending_emit_len - off, &cp);
            if (adv == 0) break;
            width = utf8_display_width(cp);
            if (cp == ':') {
                uri_separator_end = ansi_link_tail_uri_separator_end(impl->ansi_pending_emit,
                                                                     impl->ansi_pending_emit_len, off);
                /* A separator is one visible unit even across style spans.
                 * Move it to the next row before consuming any of its bytes. */
                if (uri_separator_end > off && cols > 0 &&
                    impl->ansi_col + (int)cols + 3 > impl->opts.width) break;
            }
            if (off >= uri_separator_end &&
                impl->ansi_col + (int)(cols + width) > impl->opts.width &&
                (cols > 0 || impl->ansi_col > ansi_current_rendered_prefix_width(impl))) {
                size_t remainder;
                size_t escape_end;

                remainder = off + adv;
                while ((escape_end = ansi_link_tail_escape_end(impl->ansi_pending_emit,
                                                               impl->ansi_pending_emit_len,
                                                               remainder)) > remainder) {
                    remainder = escape_end;
                }
                /* Reserve the preceding rune for an otherwise orphaned
                 * quotation mark, ignoring SGR and OSC8 framing bytes. */
                if (cols > last_rune_width &&
                    (ansi_is_quote_codepoint(last_rune_cp) ||
                     (ansi_is_quote_codepoint(cp) && remainder == impl->ansi_pending_emit_len))) {
                    off = last_rune_start;
                    cols -= last_rune_width;
                    last = last_rune_previous_char;
                    style_off = last_rune_style_off;
                    style_len = last_rune_style_len;
                }
                break;
            }
            if (off >= uri_separator_end || cp == ':') {
                /* Quote-aware wrapping must reserve a complete separator,
                 * rather than moving only its final slash to the next row. */
                last_rune_start = off;
                last_rune_width = off < uri_separator_end ? 3 : width;
                last_rune_cp = off < uri_separator_end ? '/' : cp;
                last_rune_previous_char = last;
                last_rune_style_off = style_off;
                last_rune_style_len = style_len;
            }
            cols += width;
            last = impl->ansi_pending_emit[off + adv - 1];
            off += adv;
            style_run = 0;
        }
        if (mdf_emit_buffer_append(impl, impl->ansi_pending_emit + start, off - start) != 0 ||
            (off < impl->ansi_pending_emit_len &&
             (mdf_emit_buffer_append(impl, "\033]8;;\033\\", 7) != 0 ||
              (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0)))) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
        impl->ansi_col += (int)cols;
        impl->ansi_prev_char = last;
        if (off < impl->ansi_pending_emit_len) {
            impl->ansi_osc8_active = 0;
            impl->ansi_osc8_pending_reopen = 1;
            if (ansi_emit_newline(impl, sink) != 0 ||
                ansi_ensure_left_margin(impl, sink) != 0 ||
                ansi_reopen_osc8_link_if_needed(impl, sink) != 0) return -1;
        }
    }
    return 0;
}

static int ansi_flush_link_word(mdf_impl *impl, mdf_sink *sink, int final)
{
    size_t cols;
    size_t suffix_cols;
    size_t start;
    const char *resume_style;
    const char *suffix_style;
    size_t suffix_len;
    size_t suffix_off;
    size_t quote_off;
    int content_limit;
    int rendered_prefix;
    int suffix_fits;
    int split_tail;
    int wrapped;
    int reopen;
    int suffix_quote_style;
    int quoted_suffix;

    if (!impl->ansi_link_tail_pending) return 0;
    suffix_cols = ansi_source_columns(impl, mdf_text_word(&impl->word));
    cols = impl->ansi_link_tail_cols + suffix_cols;
    suffix_len = impl->word.len;
    if (impl->ansi_link_tail_leading_space_len > 0) {
        size_t leading_len;

        leading_len = impl->ansi_link_tail_leading_space_len;
        /* Label whitespace is a separate pending decision from the separator
         * before the link. Drop it on a word wrap. */
        if (impl->opts.width > 0 && impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
            impl->ansi_col + (int)cols > impl->opts.width) {
            if (ansi_emit_newline(impl, sink) != 0) return -1;
        } else {
            if (ansi_reopen_osc8_link_if_needed(impl, sink) != 0 ||
                mdf_emit_all(impl, sink, impl->ansi_pending_emit, leading_len) != 0) return -1;
            impl->ansi_col += (int)impl->ansi_link_tail_leading_space_cols;
            impl->ansi_prev_char = ' ';
            impl->ansi_line_has_space = 1;
        }
        memmove(impl->ansi_pending_emit, impl->ansi_pending_emit + leading_len,
                impl->ansi_pending_emit_len - leading_len);
        impl->ansi_pending_emit_len -= leading_len;
        impl->ansi_link_tail_cols -= impl->ansi_link_tail_leading_space_cols;
        cols -= impl->ansi_link_tail_leading_space_cols;
        impl->ansi_link_tail_leading_space_len = 0;
        impl->ansi_link_tail_leading_space_cols = 0;
    }
    content_limit = ansi_content_limit(impl);
    if (impl->opts.width > 0) {
        rendered_prefix = ansi_current_rendered_prefix_width(impl);
        if (rendered_prefix >= impl->opts.width) {
            content_limit = 1;
        } else if (content_limit <= 0 || content_limit > impl->opts.width - rendered_prefix) {
            content_limit = impl->opts.width - rendered_prefix;
        }
    }
    suffix_fits = content_limit <= 0 || cols <= (size_t)content_limit;
    quoted_suffix = 0;
    if (!suffix_fits) {
        for (quote_off = 0; quote_off < suffix_len; ) {
            unsigned long cp;
            size_t adv;

            adv = ansi_source_decode(impl, mdf_text_word(&impl->word), quote_off, &cp);
            if (adv == 0) return -1;
            if (ansi_is_quote_codepoint(cp)) quoted_suffix = 1;
            quote_off += adv;
        }
        /* An overflowing quoted suffix is a separate word decision. Reserve
         * only the label here, so its structural prefix is not wrapped away. */
        if (quoted_suffix) cols = impl->ansi_link_tail_cols;
    }
    split_tail = content_limit > 0 && impl->ansi_link_tail_cols > (size_t)content_limit;
    impl->ansi_link_tail_pending = 0;
    wrapped = impl->opts.width > 0 && impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
              impl->ansi_col + (impl->ansi_pending_space ? 1 : 0) + (int)cols > impl->opts.width;
    if (wrapped && impl->ansi_osc8_active && MDF_ANSI_STYLED(impl) &&
        mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
    resume_style = impl->ansi_pending_inline_style;
    suffix_quote_style = final && MDF_ANSI_STYLED(impl) && ansi_quote_text_active(impl) &&
                         (resume_style == NULL || resume_style[0] == '\0');
    suffix_style = suffix_quote_style ? mdf_theme_quote_text(impl) : resume_style;
    impl->ansi_pending_inline_style = NULL;
    impl->ansi_active_inline_style = NULL;
    impl->ansi_pending_style_reset = 0;
    reopen = impl->ansi_osc8_pending_reopen;
    if (!impl->ansi_osc8_active) impl->ansi_osc8_pending_reopen = 0;
    if (ansi_flush_pending_space_only_for(impl, sink, cols) != 0) return -1;
    if (impl->opts.width > 0 && impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
        impl->ansi_col + (int)cols > impl->opts.width &&
        ansi_emit_newline(impl, sink) != 0) return -1;
    if (reopen) impl->ansi_osc8_pending_reopen = 1;
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (split_tail && impl->ansi_link_tail_literal_prefix_len > 0) {
        size_t prefix_len;

        prefix_len = impl->ansi_link_tail_literal_prefix_len;
        if (mdf_emit_all(impl, sink, impl->ansi_pending_emit, prefix_len) != 0) return -1;
        ansi_update_visible_output_state(impl, impl->ansi_pending_emit, prefix_len);
        memmove(impl->ansi_pending_emit, impl->ansi_pending_emit + prefix_len,
                impl->ansi_pending_emit_len - prefix_len);
        impl->ansi_pending_emit_len -= prefix_len;
        impl->ansi_link_tail_cols -= prefix_len;
        impl->ansi_link_tail_literal_prefix_len = 0;
        cols = impl->ansi_link_tail_cols + suffix_cols;
        suffix_fits = cols <= (size_t)content_limit;
        split_tail = impl->ansi_link_tail_cols > (size_t)content_limit;
        if (impl->ansi_col + (int)impl->ansi_link_tail_cols > impl->opts.width &&
            ansi_emit_newline(impl, sink) != 0) return -1;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (impl->ansi_link_tail_literal_prefix_len == 0 &&
        ansi_reopen_osc8_link_if_needed(impl, sink) != 0) return -1;
    start = !wrapped && !split_tail ? impl->ansi_link_tail_redundant_style_len : 0;
    if (split_tail) {
        if (ansi_emit_split_link_tail(impl, sink) != 0) return -1;
    } else {
        if (mdf_emit_buffer_reset(impl) != 0 ||
            mdf_emit_buffer_append(impl, impl->ansi_pending_emit,
                                   impl->ansi_link_tail_literal_prefix_len) != 0 ||
            (impl->ansi_link_tail_literal_prefix_len > 0 && impl->ansi_osc8_pending_reopen &&
             ansi_emit_buffer_append_osc8_start(impl, impl->ansi_osc8_prefix,
                                               impl->ansi_osc8_url, impl->ansi_osc8_url_len) != 0) ||
            mdf_emit_buffer_append(impl, impl->ansi_pending_emit + impl->ansi_link_tail_literal_prefix_len + start,
                                   impl->ansi_pending_emit_len - impl->ansi_link_tail_literal_prefix_len - start) != 0 ||
            (suffix_fits && suffix_len > 0 && suffix_style != NULL && suffix_style[0] != '\0' &&
             MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append_cstr(impl, suffix_style) != 0) ||
            (suffix_fits && ansi_append_text(impl, mdf_text_slice(mdf_text_word(&impl->word), 0, suffix_len)) != 0)) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
        if (impl->ansi_link_tail_literal_prefix_len > 0) {
            impl->ansi_osc8_active = 1;
            impl->ansi_osc8_pending_reopen = 0;
        }
        impl->ansi_col += (int)impl->ansi_link_tail_cols;
    }
    impl->ansi_prev_char = impl->ansi_link_tail_last_char;
    impl->ansi_line_has_space = 1;
    if (suffix_fits && suffix_len > 0) {
        ansi_update_visible_source_state(impl, mdf_text_word(&impl->word));
    }
    impl->ansi_pending_style_reset = 0;
    if (final && MDF_ANSI_STYLED(impl)) {
        impl->quote_text_open = suffix_fits && suffix_len > 0 && suffix_quote_style;
    }
    impl->ansi_pending_inline_style = resume_style;
    /* Keep the enclosing style pending if a heading prefix will overwrite
     * the style already restored for the attached suffix. */
    if (suffix_fits && suffix_len > 0 && resume_style != NULL &&
        resume_style[0] != '\0' && MDF_ANSI_STYLED(impl) &&
        !impl->heading_style_pending_prefix) {
        impl->ansi_pending_inline_style = NULL;
        impl->ansi_active_inline_style = resume_style;
    }
    if (final) {
        impl->ansi_osc8_active = 0;
        impl->ansi_osc8_pending_reopen = 0;
        impl->ansi_osc8_prefix = NULL;
        impl->ansi_osc8_url = NULL;
        impl->ansi_osc8_url_len = 0;
    }
    ansi_pending_emit_clear(impl);
    if (!suffix_fits) {
        if (quoted_suffix && impl->opts.width > 0 &&
            impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
            impl->ansi_col + (int)suffix_cols > impl->opts.width &&
            ansi_emit_newline(impl, sink) != 0) return -1;
        /* A word plus its suffix may exceed even an empty line. Preserve the
         * renderer's hard wrapping in that case instead of overflowing it. */
        for (suffix_off = 0; suffix_off < suffix_len; ) {
            size_t chunk_len;

            /* Each fitting portion is one styled emission. Preserve complete
             * runes and keep a closing quote with the preceding punctuation. */
            chunk_len = suffix_len - suffix_off;
            if (impl->opts.width > 0) {
                int remaining;

                if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
                if (impl->ansi_col >= impl->opts.width) {
                    if (ansi_emit_newline(impl, sink) != 0 ||
                        ansi_ensure_left_margin(impl, sink) != 0) return -1;
                }
                remaining = impl->opts.width - impl->ansi_col;
                if (content_limit > 0 && remaining > content_limit) remaining = content_limit;
                if (remaining < 1) remaining = 1;
                if (suffix_cols > (size_t)remaining) {
                    chunk_len = ansi_source_rune_split(impl, mdf_text_slice(mdf_text_word(&impl->word), suffix_off, chunk_len), remaining);
                    if (chunk_len == 0) {
                        unsigned long cp;

                        chunk_len = ansi_source_decode(impl, mdf_text_word(&impl->word), suffix_off, &cp);
                    }
                }
            }
            if (ansi_emit_text(impl, sink, mdf_text_slice(mdf_text_word(&impl->word), suffix_off, chunk_len), NULL, 0) != 0) return -1;
            suffix_cols -= ansi_source_columns(impl, mdf_text_slice(mdf_text_word(&impl->word), suffix_off, chunk_len));
            suffix_off += chunk_len;
            if (quoted_suffix && suffix_off < suffix_len && ansi_emit_newline(impl, sink) != 0) return -1;
        }
    }
    mdf_word_clear(&impl->word);
    return 0;
}

static int ansi_flush_link_tail(mdf_impl *impl, mdf_sink *sink)
{
    return ansi_flush_link_word(impl, sink, 1);
}

typedef struct ansi_link_label_word {
    int punctuation_pending;
    int leading;
    int uri_scheme_pending;
    size_t uri_slash_start;
} ansi_link_label_word;

static int ansi_link_label_finish_word(mdf_impl *impl, int final)
{
    if (impl->ansi_pending_emit_len == 0) return 0;
    if (final && (mdf_emit_buffer_reset(impl) != 0 ||
                  mdf_emit_buffer_append(impl, "\033]8;;\033\\", 7) != 0 ||
                  (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
                  ansi_pending_emit_append_attached(impl, impl->emit_buf, impl->emit_len) != 0)) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    impl->ansi_pending_emit_valid = 0;
    impl->ansi_link_tail_pending = 1;
    return 0;
}

static int ansi_link_label_flush_word(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->ansi_pending_emit_len == 0) return 0;
    if (ansi_link_label_finish_word(impl, 0) != 0 || ansi_flush_link_word(impl, sink, 0) != 0) return -1;
    impl->ansi_link_tail_cols = 0;
    impl->ansi_link_tail_literal_prefix_len = 0;
    impl->ansi_link_tail_redundant_style_len = 0;
    return 0;
}

static int ansi_link_label_flush_unconfirmed_uri(mdf_impl *impl, mdf_sink *sink,
                                                 ansi_link_label_word *word)
{
    size_t slash_len;

    /* The second slash did not arrive. Commit the colon boundary and retain
     * the first slash, including its style, in the same decision buffer. */
    slash_len = impl->ansi_pending_emit_len - word->uri_slash_start;
    impl->ansi_pending_emit_len = word->uri_slash_start;
    impl->ansi_link_tail_cols--;
    impl->ansi_link_tail_last_char = ':';
    if (ansi_link_label_flush_word(impl, sink) != 0) return -1;
    memmove(impl->ansi_pending_emit, impl->ansi_pending_emit + word->uri_slash_start, slash_len);
    impl->ansi_pending_emit_len = slash_len;
    impl->ansi_link_tail_cols = 1;
    impl->ansi_link_tail_last_char = '/';
    word->punctuation_pending = 0;
    word->uri_scheme_pending = 0;
    return 0;
}

static int ansi_link_label_feed_word(mdf_impl *impl, mdf_sink *sink,
                                     ansi_link_label_word *word, const ansi_sim_input *input)
{
    size_t off;
    int append_style;
    int same_style;

    off = 0;
    append_style = 1;
    same_style = 0;
    while (off < input->len) {
        unsigned long cp;
        unsigned long next_cp;
        size_t adv;
        ansi_sim_boundary boundary;

        adv = utf8_decode_codepoint(input->text + off, input->len - off, &cp);
        if (adv == 0) break;
        next_cp = 0;
        if (off + adv < input->len) {
            (void)utf8_decode_codepoint(input->text + off + adv, input->len - off - adv, &next_cp);
        }
        boundary = ansi_sim_classify_boundary(cp, next_cp);
        if (input->kind == ANSI_SIM_CODE && boundary != ANSI_SIM_BOUNDARY_NEWLINE) {
            boundary = ANSI_SIM_BOUNDARY_NONE;
        }
        if (word->leading && boundary == ANSI_SIM_BOUNDARY_SPACE) {
            if (impl->ansi_link_tail_leading_space_len == 0) {
                int reopen;
                int rc;

                reopen = impl->ansi_osc8_pending_reopen;
                impl->ansi_osc8_pending_reopen = 0;
                rc = ansi_flush_pending_space_only_for(impl, sink, 0);
                impl->ansi_osc8_pending_reopen = reopen;
                if (rc != 0) return -1;
                if (impl->ansi_link_tail_literal_prefix_len > 0) {
                    if (mdf_emit_all(impl, sink, impl->ansi_pending_emit,
                                     impl->ansi_link_tail_literal_prefix_len) != 0) return -1;
                    ansi_update_visible_output_state(impl, impl->ansi_pending_emit,
                                                      impl->ansi_link_tail_literal_prefix_len);
                    ansi_pending_emit_clear_output(impl);
                    impl->ansi_link_tail_cols = 0;
                    impl->ansi_link_tail_literal_prefix_len = 0;
                }
            }
            if (append_style) {
                if (mdf_emit_buffer_reset(impl) != 0 ||
                    ansi_sim_style_append(impl, &input->style) != 0 ||
                    ansi_pending_emit_append_attached(impl, impl->emit_buf, impl->emit_len) != 0) {
                    mdf_impl_mark_oom(impl);
                    return -1;
                }
                append_style = 0;
            }
            if (ansi_pending_emit_append_attached(impl, " ", 1) != 0) return -1;
            impl->ansi_link_tail_leading_space_len = impl->ansi_pending_emit_len;
            impl->ansi_link_tail_leading_space_cols++;
            impl->ansi_link_tail_cols++;
            impl->ansi_link_tail_last_char = ' ';
            off += adv;
            continue;
        }
        if (word->leading) {
            append_style = 1;
            word->leading = 0;
        }
        if (word->punctuation_pending) {
            if (word->uri_scheme_pending == ANSI_PUNCT_SCHEME_COLON &&
                cp == '/' && (next_cp == '/' || next_cp == 0)) {
                word->punctuation_pending = next_cp == 0;
                word->uri_scheme_pending = next_cp == 0 ? ANSI_PUNCT_SCHEME_SLASH : 0;
                word->uri_slash_start = impl->ansi_pending_emit_len;
                append_style = 1;
            } else if (word->uri_scheme_pending == ANSI_PUNCT_SCHEME_SLASH) {
                if (cp != '/' && ansi_link_label_flush_unconfirmed_uri(impl, sink, word) != 0) return -1;
                word->punctuation_pending = 0;
                word->uri_scheme_pending = 0;
            } else {
                if (!ansi_is_quote_codepoint(cp)) {
                    if (ansi_link_label_flush_word(impl, sink) != 0) return -1;
                    append_style = 1;
                }
                word->punctuation_pending = 0;
                word->uri_scheme_pending = 0;
            }
        }
        if (boundary == ANSI_SIM_BOUNDARY_SPACE || boundary == ANSI_SIM_BOUNDARY_NEWLINE) {
            if (ansi_link_label_flush_word(impl, sink) != 0) return -1;
            if (boundary == ANSI_SIM_BOUNDARY_NEWLINE) {
                if (ansi_emit_newline(impl, sink) != 0) return -1;
            } else if (impl->ansi_col == 0 ||
                       (impl->ansi_prev_char == ' ' && !impl->ansi_pending_space)) {
                if (ansi_write_word_byte(impl, sink, ' ') != 0) return -1;
            } else {
                impl->ansi_pending_space = 1;
                impl->ansi_pending_space_no_split = 0;
                /* A label separator keeps the active link style. Enclosing
                 * heading and quote styles resume only after the link ends. */
                impl->ansi_pending_space_plain = 1;
            }
            append_style = 1;
            if (boundary == ANSI_SIM_BOUNDARY_NEWLINE) same_style = 0;
        } else {
            /* Style spans serialize into the same undecided word. Their
             * stack-owned style chains need not outlive this parser call. */
            if (append_style) {
                if (mdf_emit_buffer_reset(impl) != 0 ||
                    ansi_sim_style_append(impl, &input->style) != 0) {
                    mdf_impl_mark_oom(impl);
                    return -1;
                }
                if (impl->ansi_pending_emit_len == 0 && same_style) {
                    impl->ansi_link_tail_redundant_style_len = impl->emit_len;
                }
                if (ansi_pending_emit_append_attached(impl, impl->emit_buf, impl->emit_len) != 0) return -1;
                append_style = 0;
            }
            if (ansi_pending_emit_append_attached(impl, input->text + off, adv) != 0) return -1;
            same_style = 1;
            impl->ansi_link_tail_cols += utf8_display_width(cp);
            impl->ansi_link_tail_last_char = input->text[off + adv - 1];
            if (boundary == ANSI_SIM_BOUNDARY_PUNCT || boundary == ANSI_SIM_BOUNDARY_PUNCT_END) {
                if (cp == ':' && (next_cp == '/' || next_cp == 0)) {
                    word->punctuation_pending = 1;
                    word->uri_scheme_pending = ANSI_PUNCT_SCHEME_COLON;
                } else if (next_cp == 0 || boundary == ANSI_SIM_BOUNDARY_PUNCT_END) {
                    word->punctuation_pending = 1;
                } else {
                    if (ansi_link_label_flush_word(impl, sink) != 0) return -1;
                    append_style = 1;
                }
            }
        }
        off += adv;
    }
    impl->ansi_pending_emit_valid = 0;
    return 0;
}

static int ansi_emit_link_label_input_kind(mdf_impl *impl, mdf_sink *sink,
                                           const char *text, size_t text_len,
                                           const ansi_sim_style *style, ansi_sim_kind kind,
                                           ansi_link_label_word *word)
{
    ansi_sim_input input;

    input.text = text;
    input.len = text_len;
    input.style = style == NULL ? ansi_sim_empty_style : *style;
    input.kind = kind;
    if (word != NULL) {
        if (impl->inline_outer_paren_pending && input.len > 0) {
            impl->inline_outer_paren_pending = 0;
            if (ansi_pending_emit_append_attached(impl, "(", 1) != 0) return -1;
            impl->ansi_link_tail_cols = 1;
            impl->ansi_link_tail_literal_prefix_len = 1;
        }
        return ansi_link_label_feed_word(impl, sink, word, &input);
    }
    if (impl->inline_outer_paren_pending && input.len > 0) {
        ansi_sim_input inputs[2];

        if ((impl->ansi_pending_style_reset || impl->quote_text_open) && MDF_ANSI_STYLED(impl)) {
            if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        }
        impl->ansi_pending_style_reset = 0;
        impl->quote_text_open = 0;
        impl->inline_outer_paren_pending = 0;
        if (impl->opts.width <= 0 ||
            visible_first_word_cols(text, text_len) + 1 <= (size_t)impl->opts.width) {
            inputs[0].text = "(";
            inputs[0].len = 1;
            inputs[0].style = ansi_sim_empty_style;
            inputs[0].kind = ANSI_SIM_PREFIX;
            inputs[1] = input;
            return ansi_sim_emit_inputs(impl, sink, inputs, 2);
        }
        if (ansi_emit_visible_chunk(impl, sink, "(", 1) != 0) return -1;
    }
    return ansi_sim_emit_inputs(impl, sink, &input, 1);
}

static unsigned long ansi_source_previous_codepoint(mdf_impl *impl, mdf_text_view text, size_t offset)
{
    size_t start;
    unsigned long codepoint;

    if (offset == 0) return ' ';
    start = offset - 1;
    while (start > 0 && utf8_continuation_byte(((char)ansi_source_byte(impl, text, start)))) start--;
    (void)ansi_source_decode(impl, mdf_text_slice(text, 0, offset), start, &codepoint);
    return codepoint;
}

static unsigned long inline_emphasis_previous_codepoint(const char *text, size_t offset)
{
    return ansi_source_previous_codepoint(NULL, mdf_text_memory(text, offset), offset);
}

static unsigned long inline_emphasis_next_codepoint(const char *text, size_t text_len, size_t offset)
{
    unsigned long codepoint;

    if (offset >= text_len) return ' ';
    (void)utf8_decode_codepoint(text + offset, text_len - offset, &codepoint);
    return codepoint;
}

/* Markdown counts ASCII symbols too. In *foo.* followed by a backtick
 * or '<', the marker closes before the next inline construct starts. */
static int inline_emphasis_punctuation(unsigned long cp)
{
    return cp < 128 ? mdf_markdown_escapable_char((char)cp) : mdf_unicode_is_punctuation_or_symbol(cp);
}

/* Classify the character after the whole run, whether it arrived as
 * one ASCII byte or as the last byte of a fragmented UTF-8 character. */
static int inline_emphasis_boundary(unsigned long cp)
{
    return mdf_unicode_is_whitespace(cp) || inline_emphasis_punctuation(cp);
}

static int inline_identifier_char(unsigned long cp)
{
    return cp < 128 ? ascii_is_alnum_char((char)cp) : !inline_emphasis_boundary(cp);
}

static int inline_emphasis_can_open(const char *text, size_t text_len, size_t offset, size_t delim_len)
{
    unsigned long previous;
    unsigned long next;
    int previous_space;
    int next_space;
    int previous_punctuation;
    int next_punctuation;
    int left_flanking;
    int right_flanking;

    previous = inline_emphasis_previous_codepoint(text, offset);
    next = inline_emphasis_next_codepoint(text, text_len, offset + delim_len);
    previous_space = mdf_unicode_is_whitespace(previous);
    next_space = mdf_unicode_is_whitespace(next);
    previous_punctuation = inline_emphasis_punctuation(previous);
    next_punctuation = inline_emphasis_punctuation(next);
    left_flanking = !next_space && (!next_punctuation || previous_space || previous_punctuation);
    right_flanking = !previous_space && (!previous_punctuation || next_space || next_punctuation);
    if (text[offset] == '_') return left_flanking && (!right_flanking || previous_punctuation);
    return left_flanking;
}

static int inline_emphasis_can_close(const char *text, size_t text_len, size_t offset, size_t delim_len)
{
    unsigned long previous;
    unsigned long next;
    int previous_space;
    int next_space;
    int previous_punctuation;
    int next_punctuation;
    int left_flanking;
    int right_flanking;

    previous = inline_emphasis_previous_codepoint(text, offset);
    next = inline_emphasis_next_codepoint(text, text_len, offset + delim_len);
    previous_space = mdf_unicode_is_whitespace(previous);
    next_space = mdf_unicode_is_whitespace(next);
    previous_punctuation = inline_emphasis_punctuation(previous);
    next_punctuation = inline_emphasis_punctuation(next);
    left_flanking = !next_space && (!next_punctuation || previous_space || previous_punctuation);
    right_flanking = !previous_space && (!previous_punctuation || next_space || next_punctuation);
    if (text[offset] == '_') return right_flanking && (!left_flanking || next_punctuation);
    return right_flanking;
}

static int inline_delimiter_is_escaped(const char *text, size_t offset)
{
    size_t slash_count;

    slash_count = 0;
    while (offset > slash_count && text[offset - slash_count - 1] == '\\') slash_count++;
    return (slash_count & 1) != 0;
}

static int inline_emphasis_span_at(mdf_impl *impl, const char *text, size_t text_len, size_t offset,
                                   const char **inner, size_t *inner_len,
                                   const char **rest, size_t *rest_len, const char **style,
                                   size_t *literal_prefix_len, int *no_closer, size_t nesting)
{
    char delim;
    size_t delim_len;
    size_t i;

    *no_closer = 0;
    *literal_prefix_len = 0;
    if (offset >= text_len || (text[offset] != '*' && text[offset] != '_')) return 0;
    delim = text[offset];
    delim_len = 1;
    while (offset + delim_len < text_len && text[offset + delim_len] == delim) {
        delim_len++;
    }
    if (offset + delim_len * 2 >= text_len ||
        !inline_emphasis_can_open(text, text_len, offset, delim_len)) return 0;
    i = offset + delim_len;
    while (i < text_len) {
        const char *code_inner;
        const char *code_rest;
        size_t code_inner_len;
        size_t code_rest_len;
        size_t run_len;
        int can_open;
        int can_close;

        if (text[i] == '`' && !inline_delimiter_is_escaped(text, i)) {
            if (inline_code_span_prefix(text + i, text_len - i, &code_inner, &code_inner_len,
                                        &code_rest, &code_rest_len)) {
                i = (size_t)(code_rest - text);
                continue;
            }
            i += inline_backtick_run_len(text + i, text_len - i);
            continue;
        }

        if (text[i] != delim) {
            i++;
            continue;
        }
        run_len = 0;
        while (i + run_len < text_len && text[i + run_len] == delim) run_len++;
        can_open = !inline_delimiter_is_escaped(text, i) &&
                   inline_emphasis_can_open(text, text_len, i, run_len);
        can_close = !inline_delimiter_is_escaped(text, i) &&
                    inline_emphasis_can_close(text, text_len, i, run_len);
        if (run_len > delim_len && can_open && !can_close &&
            nesting < ANSI_LINK_LABEL_MAX_NESTING) {
            const char *nested_inner;
            const char *nested_rest;
            const char *nested_style;
            size_t nested_inner_len;
            size_t nested_rest_len;
            size_t nested_literal_prefix_len;
            int nested_no_closer;

            if (inline_emphasis_span_at(impl, text, text_len, i,
                                        &nested_inner, &nested_inner_len,
                                        &nested_rest, &nested_rest_len,
                                        &nested_style, &nested_literal_prefix_len,
                                        &nested_no_closer,
                                        nesting + 1)) {
                i = (size_t)(nested_rest - text);
                continue;
            }
        }
        if (can_close) {
            size_t span_len;

            /* A shorter closer consumes a suffix of the opening delimiter
             * run.  CommonMark therefore renders ***foo** as a literal *
             * followed by strong foo, not as a wholly literal label. */
            span_len = run_len < delim_len ? run_len : delim_len;
            *literal_prefix_len = delim_len - span_len;
            if (span_len == 3) {
                *inner = text + offset + 2;
                *inner_len = i - offset - 1;
            } else {
                *inner = text + offset + delim_len;
                *inner_len = i - offset - delim_len;
            }
            *rest = text + i + run_len;
            *rest_len = text_len - (i + run_len);
            *style = span_len >= 2 ? mdf_theme_strong(impl) : mdf_theme_emphasis(impl);
            return *inner_len > 0;
        }
        i += run_len;
    }
    *no_closer = 1;
    return 0;
}

typedef struct ansi_link_label_scan {
    mdf_sink *sink;
    ansi_link_label_word *word;
    size_t *first_word_cols;
    int emitted_segment;
} ansi_link_label_scan;

static int ansi_link_label_segment(mdf_impl *impl, ansi_link_label_scan *scan,
                                   const char *text, size_t text_len,
                                   const ansi_link_label_style *style, ansi_sim_kind kind)
{
    ansi_sim_style sim_style;

    if (!text_len) return 0;
    if (scan->first_word_cols) {
        *scan->first_word_cols += visible_cols(text, text_len);
        return 0;
    }
    sim_style = ansi_sim_empty_style;
    if (MDF_ANSI_STYLED(impl) && style != NULL) {
        sim_style.link_label = style;
        sim_style.reset_styles = scan->emitted_segment;
    }
    scan->emitted_segment = 1;
    return ansi_emit_link_label_input_kind(impl, scan->sink, text, text_len, &sim_style, kind, scan->word);
}

static int ansi_link_label_plain_url(const char *text, size_t text_len)
{
    size_t i;
    int has_scheme;

    has_scheme = 0;
    for (i = 0; i < text_len; i++) {
        unsigned char c;

        c = (unsigned char)text[i];
        if (c <= ' ' || c == '*' || c == '_' || c == '`' || c == '\\') {
            return 0;
        }
        if (i + 2 < text_len && text[i] == ':' && text[i + 1] == '/' && text[i + 2] == '/') {
            has_scheme = 1;
        }
    }
    return has_scheme;
}

static size_t ansi_link_label_scheme_prefix_len(const char *text, size_t text_len)
{
    size_t i;

    for (i = 0; i + 2 < text_len; i++) {
        if (text[i] == ':' && text[i + 1] == '/' && text[i + 2] == '/') {
            return i + 1;
        }
    }
    return 0;
}

static int ansi_emit_plain_url_link_label(mdf_impl *impl, mdf_sink *sink,
                                          const char *text, size_t text_len,
                                          const ansi_link_label_style *style)
{
    ansi_sim_style sim_style;
    size_t remaining_cols;
    size_t off;
    int emitted_style;

    sim_style = ansi_sim_empty_style;
    if (MDF_ANSI_STYLED(impl) && style != NULL) sim_style.link_label = style;
    if (impl->inline_outer_paren_pending) {
        if ((impl->ansi_pending_style_reset || impl->quote_text_open) && MDF_ANSI_STYLED(impl)) {
            if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        }
        impl->ansi_pending_style_reset = 0;
        impl->quote_text_open = 0;
        if (ansi_ensure_left_margin(impl, sink) != 0 ||
            mdf_emit_all(impl, sink, "(", 1) != 0) return -1;
        ansi_update_visible_output_state(impl, "(", 1);
        impl->inline_outer_paren_pending = 0;
    }
    /* OSC8 URI labels emit eagerly, so reserve their first word even when
     * ordinary labels defer their final word for an attached suffix. */
    if (impl->opts.osc8 && impl->opts.width > 0 &&
        impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
        impl->ansi_col + (int)visible_first_word_cols(text, text_len) > impl->opts.width &&
        ansi_emit_newline(impl, sink) != 0) return -1;
    if (text_len > 0 && ansi_ensure_left_margin(impl, sink) != 0) {
        return -1;
    }
    if (ansi_terminal_link_wrap(impl)) {
        ansi_sim_input input;

        input.text = text;
        input.len = text_len;
        input.style = sim_style;
        input.kind = ANSI_SIM_URL;
        return ansi_sim_emit_inputs(impl, sink, &input, 1);
    }
    off = 0;
    remaining_cols = visible_cols(text, text_len);
    emitted_style = 0;
    while (off < text_len) {
        size_t rem_len;
        size_t split;
        int avail;
        int wrapped;

        rem_len = text_len - off;
        wrapped = 0;
        if (impl->opts.width <= 0) {
            split = rem_len;
        } else {
            avail = impl->opts.width - impl->ansi_col - ansi_left_margin_due(impl);
            if (avail <= 0 && impl->ansi_col > ansi_current_rendered_prefix_width(impl)) {
                if (ansi_emit_newline(impl, sink) != 0) return -1;
                emitted_style = 0;
                avail = impl->opts.width - impl->ansi_col - ansi_left_margin_due(impl);
            }
            /* Mandatory quote markers may fill even a fresh row. Repeating
             * them cannot gain space. Advance at least one base plus its
             * marks, as for an oversized ordinary word. */
            if (avail < 1) avail = 1;
            if (remaining_cols <= (size_t)avail) {
                split = off == 0 ? ansi_link_label_scheme_prefix_len(text, text_len) : 0;
                if (split == 0) {
                    split = rem_len;
                }
            } else {
                wrapped = 1;
                split = ansi_word_split_offset(text + off, rem_len, avail);
                if (split == 0) {
                    split = ansi_rune_split_offset(text + off, rem_len, avail);
                }
                if (split == 0) {
                    unsigned long cp;

                    split = utf8_decode_codepoint(text + off, rem_len, &cp);
                    if (split == 0) split = rem_len;
                }
            }
        }
        if (!emitted_style && !ansi_sim_style_is_empty(&sim_style)) {
            if (ansi_sim_emit_styled_visible_chunk(impl, sink, &sim_style, text + off, split) != 0) {
                return -1;
            }
            emitted_style = 1;
        } else if (ansi_emit_visible_chunk(impl, sink, text + off, split) != 0) {
            return -1;
        }
        if (split == rem_len) break;
        remaining_cols -= visible_cols(text + off, split);
        off += split;
        if (wrapped) {
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            /* The line break resets SGR, including the link label style. */
            emitted_style = 0;
        }
    }
    return 0;
}

/* Measure and emit from the same spans. During measurement a positive
 * return stops all enclosing spans at the first separator. Inline code
 * owns its interior spaces, just as it does during emission. */
static int ansi_walk_link_label(mdf_impl *impl, ansi_link_label_scan *scan,
                                const char *text, size_t text_len,
                                const ansi_link_label_style *link_style, size_t nesting)
{
    size_t offset;
    size_t plain_start;
    int no_more_star_closers;
    int no_more_underscore_closers;
    size_t failed_code_spans;

    offset = 0;
    plain_start = 0;
    no_more_star_closers = 0;
    no_more_underscore_closers = 0;
    failed_code_spans = 0;
    while (offset < text_len) {
        const char *inner;
        const char *rest;
        const char *inline_style;
        size_t inner_len;
        size_t rest_len;
        size_t literal_prefix_len;
        ansi_link_label_style span_style;
        int code_span;
        int found;
        int no_closer;
        int rc;

        if (scan->first_word_cols && (text[offset] == ' ' || text[offset] == '\t' ||
                                     text[offset] == '\n' || text[offset] == '\r')) {
            *scan->first_word_cols += visible_cols(text + plain_start, offset - plain_start);
            return 1;
        }
        if (nesting >= ANSI_LINK_LABEL_MAX_NESTING ||
            (text[offset] != '*' && text[offset] != '_' && text[offset] != '`' && text[offset] != '\\')) {
            offset++;
            continue;
        }
        if (text[offset] == '\\' && offset + 1 < text_len && mdf_markdown_escapable_char(text[offset + 1])) {
            offset += 2;
            continue;
        }
        if (text[offset] == '`' &&
            failed_code_spans < ANSI_LINK_LABEL_MAX_FAILED_CODE_SPANS) {
            found = inline_code_span_prefix(text + offset, text_len - offset,
                                            &inner, &inner_len, &rest, &rest_len);
            if (!found) failed_code_spans++;
        } else {
            found = 0;
        }
        code_span = found;
        inline_style = mdf_theme_code_inline(impl);
        no_closer = 0;
        if (!found &&
            !((text[offset] == '*' && no_more_star_closers) ||
              (text[offset] == '_' && no_more_underscore_closers))) {
            found = inline_emphasis_span_at(impl, text, text_len, offset,
                                             &inner, &inner_len, &rest, &rest_len, &inline_style,
                                             &literal_prefix_len, &no_closer, nesting);
            if (!found && no_closer) {
                if (text[offset] == '*') {
                    no_more_star_closers = 1;
                } else {
                    no_more_underscore_closers = 1;
                }
            }
        }
        if (!found) {
            if (text[offset] == '`') {
                offset += inline_backtick_run_len(text + offset, text_len - offset);
                continue;
            }
            offset++;
            continue;
        }
        if (ansi_link_label_segment(impl, scan, text + plain_start, offset - plain_start,
                                    link_style, ANSI_SIM_TEXT) != 0) return -1;
        if (!code_span && literal_prefix_len > 0 &&
            ansi_link_label_segment(impl, scan, text + offset, literal_prefix_len,
                                    link_style, ANSI_SIM_TEXT) != 0) return -1;
        span_style.parent = link_style;
        span_style.style = inline_style;
        if (code_span) {
            /* Inline code owns its foreground, while the surrounding link
             * remains active through OSC8. Keep the link style as a parent. */
            rc = ansi_link_label_segment(impl, scan, inner, inner_len, &span_style, ANSI_SIM_CODE);
        } else {
            rc = ansi_walk_link_label(impl, scan, inner, inner_len, &span_style, nesting + 1);
        }
        if (rc != 0) return rc;
        offset = (size_t)(rest - text);
        plain_start = offset;
        (void)rest_len;
    }
    if (plain_start == text_len) return 0;
    return ansi_link_label_segment(impl, scan, text + plain_start, text_len - plain_start,
                                   link_style, ANSI_SIM_TEXT);
}

static size_t inline_link_label_first_word_cols(mdf_impl *impl, const char *text, size_t text_len)
{
    ansi_link_label_scan scan;
    size_t cols;

    cols = 0;
    memset(&scan, 0, sizeof(scan));
    scan.first_word_cols = &cols;
    (void)ansi_walk_link_label(impl, &scan, text, text_len, NULL, 0);
    return cols;
}

static int ansi_emit_link_label(mdf_impl *impl, mdf_sink *sink, const char *text, size_t text_len,
                                const char *prefix_style, int defer_tail)
{
    ansi_link_label_style prefix;
    ansi_link_label_style link;
    ansi_link_label_word word;
    ansi_link_label_scan scan;
    int rc;

    prefix.parent = NULL;
    prefix.style = prefix_style;
    link.parent = &prefix;
    link.style = mdf_theme_link_text(impl);
    if (ansi_link_label_plain_url(text, text_len)) {
        return ansi_emit_plain_url_link_label(impl, sink, text, text_len,
                                              !MDF_ANSI_STYLED(impl) ? NULL : &link);
    }
    scan.sink = sink;
    scan.word = defer_tail ? &word : NULL;
    scan.first_word_cols = NULL;
    scan.emitted_segment = 0;
    word.punctuation_pending = 0;
    word.leading = 1;
    word.uri_scheme_pending = 0;
    word.uri_slash_start = 0;
    if (defer_tail) {
        impl->ansi_link_tail_cols = 0;
        impl->ansi_link_tail_literal_prefix_len = 0;
        impl->ansi_link_tail_redundant_style_len = 0;
    }
    rc = ansi_walk_link_label(impl, &scan, text, text_len, MDF_ANSI_STYLED(impl) ? &link : NULL, 0);
    if (rc != 0) return rc;
    if (defer_tail && word.uri_scheme_pending == ANSI_PUNCT_SCHEME_SLASH &&
        ansi_link_label_flush_unconfirmed_uri(impl, sink, &word) != 0) return -1;
    return defer_tail ? ansi_link_label_finish_word(impl, 1) : 0;
}

/* Only the destination's own parentheses are known at link close.
 * A following ')' or period joins the pending write when it arrives. */
static int ansi_queue_link_fallback(mdf_impl *impl, mdf_sink *sink, const char *url, size_t url_len)
{
    if (ansi_flush_pending_fallback_emit(impl, sink) != 0) return -1;
    if (mdf_emit_buffer_reset(impl) != 0 ||
        mdf_emit_buffer_append(impl, "(", 1) != 0 ||
        (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append_cstr(impl, mdf_theme_link_url(impl)) != 0) ||
        mdf_emit_buffer_append(impl, url, url_len) != 0 ||
        (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
        mdf_emit_buffer_append(impl, ")", 1) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (ansi_pending_emit_append(impl, impl->emit_buf, impl->emit_len) != 0 ||
        mdf_emit_buffer_reset(impl) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (ansi_pending_link_store(impl, url, url_len, ANSI_LINK_FALLBACK) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    ansi_update_visible_output_state(impl, "(", 1);
    ansi_update_url_output_state(impl, url, url_len);
    ansi_update_visible_output_state(impl, ")", 1);
    return 0;
}

static int ansi_emit_link_parts_ex(mdf_impl *impl, mdf_sink *sink,
                                   const char *text, size_t text_len,
                                   const char *url, size_t url_len,
                                   const char *prefix_style,
                                   const char *resume_style)
{
    size_t first_word_cols;
    size_t label_wrap_cols;
    size_t wrapped_fallback_cols;
    int outer_paren_context;
    int defer_tail;
    int measure_label;
    const char *after_link_style;

    after_link_style = resume_style != NULL ? resume_style : prefix_style;
    defer_tail = impl->opts.osc8 && impl->format == MDF_FORMAT_ANSI && !impl->table_cell_mode && text_len > 0;
    /* Deferred OSC8 labels already measure each word as it is built. */
    measure_label = !defer_tail || ansi_link_label_plain_url(text, text_len);
    first_word_cols = measure_label ? inline_link_label_first_word_cols(impl, text, text_len) : 0;
    outer_paren_context = impl->inline_outer_paren_pending;
    label_wrap_cols = first_word_cols + (outer_paren_context ? 1 : 0);
    wrapped_fallback_cols = visible_cols(url, url_len) + 2;
    if (impl->opts.osc8) {
        if (ansi_flush_word(impl, sink) != 0) return -1;
        if (ansi_emit_pending_style_reset(impl, sink) != 0) return -1;
        if (measure_label && ansi_flush_pending_space_for(impl, sink, label_wrap_cols) != 0) return -1;
        if (!defer_tail) {
            if (impl->inline_outer_paren_pending) {
                if (ansi_write_visible_cstr(impl, sink, "(") != 0) return -1;
                if (ansi_flush_word(impl, sink) != 0) return -1;
                impl->inline_outer_paren_pending = 0;
            }
            if (impl->opts.width > 0 &&
                impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
                impl->ansi_col + (int)first_word_cols > impl->opts.width &&
                ansi_emit_newline(impl, sink) != 0) return -1;
        }
        if (text_len > 0 && ansi_ensure_left_margin(impl, sink) != 0) return -1;
        if (defer_tail) {
            impl->ansi_osc8_pending_reopen = 1;
            impl->ansi_osc8_prefix = "";
            impl->ansi_osc8_url = url;
            impl->ansi_osc8_url_len = url_len;
        } else if (ansi_begin_osc8_link(impl, sink, "", url, url_len) != 0) return -1;
        if (((prefix_style != NULL && prefix_style[0] != '\0') ||
             (after_link_style != NULL && after_link_style[0] != '\0')) &&
            MDF_ANSI_STYLED(impl)) {
            impl->ansi_pending_style_reset = 1;
        }
        if (ansi_emit_link_label(impl, sink, text, text_len, prefix_style, defer_tail) != 0) return -1;
        if (!impl->ansi_link_tail_pending && ansi_close_osc8_link(impl, sink) != 0) return -1;
        if (after_link_style != NULL &&
            after_link_style[0] != '\0' &&
            MDF_ANSI_STYLED(impl)) {
            impl->ansi_pending_style_reset = 1;
            impl->ansi_pending_inline_style = after_link_style;
            impl->ansi_active_inline_style = NULL;
        } else if (MDF_ANSI_STYLED(impl)) {
            impl->ansi_pending_style_reset = 1;
        }
    } else {
        ansi_sim_input inputs[3];
        size_t fallback_cols;
        int wrapped_fallback;
        const char *saved_pending_inline_style;
        const char *saved_active_inline_style;
        const char *label_pending_inline_style;
        const char *label_active_inline_style;
        int label_reset_pending;

        wrapped_fallback = 0;
        label_reset_pending = 0;
        if (ansi_flush_pending_space_for(impl, sink, label_wrap_cols) != 0) return -1;
        /* An adjacent label has no separator to trigger a fit check.
         * Its preceding word may just have filled a fresh line. */
        if (impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
            !ansi_word_fits_here(impl, label_wrap_cols, 0) &&
            ansi_emit_newline(impl, sink) != 0) return -1;
        label_pending_inline_style = impl->ansi_pending_inline_style;
        label_active_inline_style = impl->ansi_active_inline_style;
        if (((prefix_style != NULL && prefix_style[0] != '\0') ||
             (after_link_style != NULL && after_link_style[0] != '\0')) &&
            MDF_ANSI_STYLED(impl)) {
            impl->ansi_pending_style_reset = 1;
        }
        impl->ansi_pending_inline_style = NULL;
        impl->ansi_active_inline_style = NULL;
        if (ansi_emit_link_label(impl, sink, text, text_len, prefix_style, 0) != 0) return -1;
        if (after_link_style != NULL && after_link_style[0] != '\0') {
            impl->ansi_pending_inline_style = after_link_style;
        } else {
            impl->ansi_pending_inline_style = label_pending_inline_style != NULL ? label_pending_inline_style : label_active_inline_style;
        }
        impl->ansi_active_inline_style = NULL;
        label_reset_pending = MDF_ANSI_STYLED(impl);
        fallback_cols = wrapped_fallback_cols + 1;
        if (outer_paren_context &&
            impl->opts.width > 0 &&
            impl->ansi_col > 0 &&
            impl->ansi_col + (int)fallback_cols + 1 > impl->opts.width) {
            if (label_reset_pending && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            label_reset_pending = 0;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            wrapped_fallback = 1;
        }
        if (!outer_paren_context &&
            impl->opts.width > 0 &&
            impl->ansi_col > 0 &&
            impl->ansi_col + 1 + (int)wrapped_fallback_cols > impl->opts.width &&
            wrapped_fallback_cols <= (size_t)impl->opts.width) {
            if (label_reset_pending && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            label_reset_pending = 0;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            if (!ansi_terminal_link_wrap(impl) && !ansi_word_fits_here(impl, wrapped_fallback_cols, 0)) {
                /* The destination already needs a split. No following
                 * punctuation can change that decision. */
                wrapped_fallback = 1;
            } else if (impl->inline_emph_count > 0 ||
                       (prefix_style != NULL && prefix_style[0] != '\0')) {
                /* Resolve this fallback before resuming emphasized text,
                 * even when its theme string is suppressed. */
                if (ansi_emit_link_fallback_only(impl, sink, url, url_len, 0) != 0) return -1;
                if (ansi_flush_pending_fallback_emit(impl, sink) != 0) return -1;
                if (impl->pending_fallback_exact &&
                    ansi_flush_pending_exact_fallback(impl, sink, '\0') != 0) return -1;
                return 0;
            } else {
                return ansi_set_pending_exact_fallback(impl, url, url_len);
            }
        }
        if (!wrapped_fallback && !outer_paren_context && impl->opts.width > 0 && url_len > 0 && url[0] == '#') {
            if (impl->ansi_col > 0 &&
                impl->ansi_col + 1 + (int)wrapped_fallback_cols > impl->opts.width) {
                if (label_reset_pending && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
                label_reset_pending = 0;
                if (ansi_emit_newline(impl, sink) != 0) return -1;
            } else if (label_reset_pending) {
                if (mdf_emit_cstr(impl, sink, "\033[0m ") != 0) return -1;
                impl->ansi_col++;
                impl->ansi_prev_char = ' ';
                impl->ansi_line_has_space = 1;
                label_reset_pending = 0;
            } else {
                if (mdf_emit_all(impl, sink, " ", 1) != 0) return -1;
                impl->ansi_col++;
                impl->ansi_prev_char = ' ';
                impl->ansi_line_has_space = 1;
            }
            return ansi_queue_link_fallback(impl, sink, url, url_len);
        }
        if (!wrapped_fallback && impl->opts.width > 0 &&
            impl->ansi_col > 0 &&
            ansi_word_fits_here(impl, wrapped_fallback_cols, 1)) {
            if (label_reset_pending) {
                if (mdf_emit_buffer_reset(impl) != 0 ||
                    mdf_emit_buffer_append(impl, "\033[0m ", 5) != 0) {
                    mdf_impl_mark_oom(impl);
                    return -1;
                }
                if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
                label_reset_pending = 0;
            } else if (mdf_emit_all(impl, sink, " ", 1) != 0) {
                return -1;
            }
            impl->ansi_col++;
            impl->ansi_prev_char = ' ';
            impl->ansi_line_has_space = 1;
            return ansi_queue_link_fallback(impl, sink, url, url_len);
        }
        if (label_reset_pending) {
            if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            label_reset_pending = 0;
        }
        if (impl->ansi_col <= ansi_current_rendered_prefix_width(impl) &&
            impl->opts.width > 0 && ansi_word_fits_here(impl, wrapped_fallback_cols, 0))
            return ansi_queue_link_fallback(impl, sink, url, url_len);
        inputs[0].text = wrapped_fallback ? "(" : " (";
        inputs[0].len = wrapped_fallback ? 1 : 2;
        inputs[0].style = ansi_sim_style_flat("");
        inputs[0].kind = ANSI_SIM_STRUCT;
        inputs[1].text = url;
        inputs[1].len = url_len;
        inputs[1].style = ansi_sim_style_flat(!MDF_ANSI_STYLED(impl) ? "" : mdf_theme_link_url(impl));
        inputs[1].kind = ANSI_SIM_URL;
        inputs[2].text = ")";
        inputs[2].len = 1;
        inputs[2].style = ansi_sim_style_flat("");
        inputs[2].kind = ANSI_SIM_STRUCT;
        saved_pending_inline_style = impl->ansi_pending_inline_style;
        saved_active_inline_style = impl->ansi_active_inline_style;
        impl->ansi_pending_inline_style = NULL;
        impl->ansi_active_inline_style = NULL;
        if (ansi_sim_emit_inputs(impl, sink, inputs, 3) != 0) {
            impl->ansi_pending_inline_style = saved_pending_inline_style;
            impl->ansi_active_inline_style = saved_active_inline_style;
            return -1;
        }
        if (after_link_style != NULL && after_link_style[0] != '\0') {
            impl->ansi_pending_inline_style = after_link_style;
        } else {
            impl->ansi_pending_inline_style = saved_pending_inline_style != NULL ? saved_pending_inline_style : saved_active_inline_style;
        }
        impl->ansi_active_inline_style = NULL;
    }
    return 0;
}

static int ansi_emit_link_parts(mdf_impl *impl, mdf_sink *sink, const char *text, size_t text_len, const char *url, size_t url_len, const char *prefix_style)
{
    return ansi_emit_link_parts_ex(impl, sink, text, text_len, url, url_len, prefix_style, NULL);
}

int ansi_emit_link_fallback_only(mdf_impl *impl, mdf_sink *sink, const char *url, size_t url_len, int outer_paren_context)
{
    ansi_sim_input inputs[3];
    size_t fallback_cols;
    size_t wrapped_fallback_cols;
    int wrapped_fallback;

    if (MDF_ANSI_STYLED(impl)) {
        impl->ansi_pending_style_reset = 1;
    }
    wrapped_fallback = 0;
    wrapped_fallback_cols = visible_cols(url, url_len) + 2;
    fallback_cols = wrapped_fallback_cols + 1;
    if (outer_paren_context &&
        impl->opts.width > 0 &&
        impl->ansi_col > 0 &&
        impl->ansi_col + (int)fallback_cols + 1 > impl->opts.width) {
        if (ansi_emit_newline(impl, sink) != 0) return -1;
        wrapped_fallback = 1;
    }
    if (!outer_paren_context &&
        impl->opts.width > 0 &&
        impl->ansi_col > 0 &&
        impl->ansi_col + 1 + (int)wrapped_fallback_cols > impl->opts.width &&
        wrapped_fallback_cols <= (size_t)impl->opts.width) {
        if (ansi_emit_newline(impl, sink) != 0) return -1;
        return ansi_set_pending_exact_fallback(impl, url, url_len);
    }
    if (impl->ansi_col <= ansi_current_rendered_prefix_width(impl) &&
        impl->opts.width > 0 && ansi_word_fits_here(impl, wrapped_fallback_cols, 0)) {
        impl->ansi_pending_style_reset = 0;
        return ansi_queue_link_fallback(impl, sink, url, url_len);
    }
    inputs[0].text = wrapped_fallback ? "(" : " (";
    inputs[0].len = wrapped_fallback ? 1 : 2;
    inputs[0].style = ansi_sim_style_flat("");
    inputs[0].kind = ANSI_SIM_STRUCT;
    inputs[1].text = url;
    inputs[1].len = url_len;
    inputs[1].style = ansi_sim_style_flat(!MDF_ANSI_STYLED(impl) ? "" : mdf_theme_link_url(impl));
    inputs[1].kind = ANSI_SIM_URL;
    inputs[2].text = ")";
    inputs[2].len = 1;
    inputs[2].style = ansi_sim_style_flat("");
    inputs[2].kind = ANSI_SIM_STRUCT;
    return ansi_sim_emit_inputs(impl, sink, inputs, 3);
}

static int ansi_autolink_can_attach_trailing_punct(const char *text, size_t text_len, int is_email)
{
    size_t i;

    if (is_email || text_len < 3) {
        return 0;
    }
    for (i = 0; i + 2 < text_len; i++) {
        if (text[i] == ':' && text[i + 1] == '/' && text[i + 2] == '/') {
            return 1;
        }
    }
    return 0;
}

static int ansi_emit_autolink_text(mdf_impl *impl, mdf_sink *sink, const char *text, size_t text_len,
                                   int inside_emphasis)
{
    ansi_url_fit fit;
    int is_email;
    const char *resume_style;
    const char *saved_pending_inline_style;
    const char *saved_active_inline_style;

    fit = ansi_fit_autolink(text, text_len, ansi_autolink_limit(impl));
    is_email = autolink_is_email(text, text_len);
    /* Closed emphasis can leave an occupied line without a pending
     * space. Decide placement at '>' before emitting any link style. */
    if (ansi_flush_pending_space_for(impl, sink, fit.cols) != 0) return -1;
    if (ansi_autolink_needs_wrap(impl, fit.cols) && ansi_emit_newline(impl, sink) != 0) return -1;
    if (text_len > 0 && ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if (impl->opts.osc8 &&
        ansi_begin_osc8_link(impl, sink, is_email ? "mailto:" : "", text, text_len) != 0) return -1;
    /* A link can be the first content of an open span. Only a style
     * already sent to the terminal needs a reset before the link. */
    if (inside_emphasis && impl->ansi_active_inline_style &&
        MDF_ANSI_STYLED(impl) &&
        impl->ansi_col > ansi_current_prefix_width(impl)) {
        impl->ansi_pending_style_reset = 1;
    }
    saved_pending_inline_style = impl->ansi_pending_inline_style;
    saved_active_inline_style = impl->ansi_active_inline_style;
    resume_style = saved_pending_inline_style != NULL ? saved_pending_inline_style : saved_active_inline_style;
    /* A link can open the span before its first ordinary word has
     * established the style that applies to following punctuation. */
    if (inside_emphasis && MDF_ANSI_STYLED(impl) && resume_style == NULL)
        resume_style = ansi_inline_emphasis_prefix(impl, 1, NULL, 0);
    impl->ansi_pending_inline_style = !MDF_ANSI_STYLED(impl) ? NULL : mdf_theme_link_text(impl);
    impl->ansi_active_inline_style = NULL;
    if (!impl->opts.osc8 && !fit.start && !fit.elide &&
        ansi_autolink_can_attach_trailing_punct(text, text_len, is_email)) {
        if (ansi_flush_pending_code_emit(impl, sink) != 0) {
            impl->ansi_pending_inline_style = saved_pending_inline_style;
            impl->ansi_active_inline_style = saved_active_inline_style;
            return -1;
        }
        ansi_pending_emit_clear(impl);
        if (ansi_pending_link_store(impl, text, text_len, ANSI_LINK_AUTOLINK) != 0 ||
            ansi_capture_autolink(impl, text, fit) != 0) {
            impl->ansi_pending_inline_style = saved_pending_inline_style;
            impl->ansi_active_inline_style = saved_active_inline_style;
            mdf_impl_mark_oom(impl);
            return -1;
        }
        /* The active link style is part of the deferred decision, not the
         * surrounding state that must be restored after a later reflow. */
        impl->ansi_pending_link_state.inline_style = resume_style;
    } else {
        mdf_text_view label;

        /* Fitting already selected complete characters. The label is one
         * decision at '>', independent of the ordinary word byte limit. */
        label = mdf_text_memory(text + fit.start, fit.len);
        if ((fit.elide && mdf_text_join(&label, label, mdf_text_memory("…", 3)) != 0) ||
            ansi_emit_visible_source(impl, sink, label, 1) != 0) {
            impl->ansi_pending_inline_style = saved_pending_inline_style;
            impl->ansi_active_inline_style = saved_active_inline_style;
            return -1;
        }
    }
    impl->ansi_pending_inline_style = resume_style;
    impl->ansi_active_inline_style = NULL;
    if (impl->opts.osc8) {
        if (ansi_close_osc8_link(impl, sink) != 0) return -1;
    }
    if (MDF_ANSI_STYLED(impl)) {
        impl->ansi_pending_style_reset = 1;
    }
    return 0;
}

/* A style transition can commit a word just as a space can. Record
 * this before saving or restoring a parent so recovery never moves a
 * marker past content that has already reached the sink. */
static void ansi_commit_nested_content(mdf_impl *impl)
{
    if (impl->inline_emph_nested_count > 0) impl->inline_emph_nested_committed = 1;
    if (impl->inline_emph_parent_count > 0) impl->inline_emph_parent_committed = 1;
}

/* Links and code leave no word behind. Keep their delimiter context
 * for one character. */
static void ansi_note_emphasis_item(mdf_impl *impl, unsigned char left)
{
    ansi_commit_nested_content(impl);
    impl->inline_emph_streaming = ANSI_EMPH_AFTER_ITEM;
    impl->ansi_emph_left = left;
}

static int ansi_inline_emit_link(mdf_impl *impl, mdf_sink *sink)
{
    const char *prefix;
    char heading_style_buf[160];

    prefix = impl->inline_emph_count > 0 ?
             ansi_inline_emphasis_prefix(impl, 0, heading_style_buf, sizeof(heading_style_buf)) :
             "";
    if (impl->heading_open && prefix != NULL && prefix[0] != '\0') {
        prefix = ansi_store_owned_inline_style(impl, prefix);
        if (prefix == NULL) return -1;
    }
    if (ansi_emit_link_parts(impl, sink, impl->inline_text, impl->inline_text_len, impl->inline_url, impl->inline_url_len, prefix) != 0) return -1;
    if (impl->inline_emph_count > 0) {
        impl->inline_mode = 5;
        ansi_note_emphasis_item(impl, ANSI_EMPH_LEFT_TEXT);
    } else {
        impl->inline_mode = 0;
    }
    impl->inline_text_len = 0;
    impl->inline_url_len = 0;
    return 0;
}

static void ansi_capture_pending_state(mdf_impl *impl, mdf_ansi_pending_state *state)
{
    state->col = impl->ansi_col;
    state->soft_wrap_line = impl->ansi_soft_wrap_line;
    state->writing_left_margin = impl->ansi_writing_left_margin;
    state->left_margin = impl->ansi_pending_left_margin;
    state->suppress_left_margin = impl->ansi_suppress_left_margin;
    state->space = impl->ansi_pending_space;
    state->space_no_split = impl->ansi_pending_space_no_split;
    state->space_plain = impl->ansi_pending_space_plain;
    state->style_reset = impl->ansi_pending_style_reset;
    state->inline_style = impl->ansi_pending_inline_style;
    state->quote_text_open = impl->quote_text_open;
    state->osc8_active = impl->ansi_osc8_active;
    state->osc8_pending_reopen = impl->ansi_osc8_pending_reopen;
    state->line_has_space = impl->ansi_line_has_space;
    state->prev_char = impl->ansi_prev_char;
    state->outer_paren_pending = impl->inline_outer_paren_pending;
    state->heading_style_suspended = impl->heading_style_suspended;
    state->heading_style_pending_prefix = impl->heading_style_pending_prefix;
}

static void ansi_restore_pending_state(mdf_impl *impl, const mdf_ansi_pending_state *state)
{
    impl->ansi_col = state->col;
    impl->ansi_soft_wrap_line = state->soft_wrap_line;
    impl->ansi_writing_left_margin = state->writing_left_margin;
    impl->ansi_pending_left_margin = state->left_margin;
    impl->ansi_suppress_left_margin = state->suppress_left_margin;
    impl->ansi_pending_space = state->space;
    impl->ansi_pending_space_no_split = state->space_no_split;
    impl->ansi_pending_space_plain = state->space_plain;
    impl->ansi_pending_style_reset = state->style_reset;
    impl->ansi_pending_inline_style = state->inline_style;
    impl->quote_text_open = state->quote_text_open;
    impl->ansi_osc8_active = state->osc8_active;
    impl->ansi_osc8_pending_reopen = state->osc8_pending_reopen;
    impl->ansi_line_has_space = state->line_has_space;
    impl->ansi_prev_char = state->prev_char;
    impl->inline_outer_paren_pending = state->outer_paren_pending;
    impl->heading_style_suspended = state->heading_style_suspended;
    impl->heading_style_pending_prefix = state->heading_style_pending_prefix;
}

static int ansi_store_pending_inline_code(mdf_impl *impl,
                                          const char *code,
                                          size_t code_len,
                                          const mdf_ansi_pending_state *state)
{
    if (ansi_pending_code_store(impl, code, code_len) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    impl->ansi_pending_code_valid = 1;
    impl->ansi_pending_code_col = state->col;
    impl->ansi_pending_code_soft_wrap_line = state->soft_wrap_line;
    impl->ansi_pending_code_writing_left_margin = state->writing_left_margin;
    impl->ansi_pending_code_left_margin = state->left_margin;
    impl->ansi_pending_code_suppress_left_margin = state->suppress_left_margin;
    impl->ansi_pending_code_space = state->space;
    impl->ansi_pending_code_space_no_split = state->space_no_split;
    impl->ansi_pending_code_space_plain = state->space_plain;
    impl->ansi_pending_code_style_reset = state->style_reset;
    impl->ansi_pending_code_inline_style = state->inline_style;
    impl->ansi_pending_code_quote_text_open = state->quote_text_open;
    impl->ansi_pending_code_osc8_active = state->osc8_active;
    impl->ansi_pending_code_osc8_pending_reopen = state->osc8_pending_reopen;
    impl->ansi_pending_code_line_has_space = state->line_has_space;
    impl->ansi_pending_code_prev_char = state->prev_char;
    impl->ansi_pending_code_outer_paren_pending = state->outer_paren_pending;
    impl->ansi_pending_code_heading_style_suspended = state->heading_style_suspended;
    impl->ansi_pending_code_heading_style_pending_prefix = state->heading_style_pending_prefix;
    return 0;
}

static size_t ansi_first_code_columns(const char *code, size_t len)
{
    size_t off;
    size_t columns;

    off = columns = 0;
    while (off < len) {
        unsigned long cp;
        size_t adv;

        adv = utf8_decode_codepoint(code + off, len - off, &cp);
        if (!adv) break;
        columns += utf8_display_width(cp);
        off += adv;
        if (ansi_inline_code_delim(cp)) break;
    }
    return columns;
}

/* A separator is decided against the same visible prefix on the
 * initial layout and on a resize while code is still pending. */
static int ansi_prepare_code_space(mdf_impl *impl, mdf_sink *sink, const char *code, size_t len, int *leading)
{
    size_t paren;

    paren = impl->inline_outer_paren_pending ? 1 : 0;
    if (ansi_line_has_only_list_prefix(impl))
        return ansi_flush_pending_space_only_for(impl, sink, paren + ansi_first_code_columns(code, len));
    if (impl->ansi_pending_space && impl->opts.width > 0 && impl->ansi_col > 0 &&
        (impl->ansi_active_inline_style == NULL || ansi_active_inline_style_is_code(impl) ||
         ansi_code_in_emphasis(impl)) &&
        !ansi_word_contains_byte(code, len, ' ')) {
        size_t cols;

        cols = visible_cols(code, len);
        if (cols >= 8 && ansi_word_fits_here(impl, paren + cols, 1) &&
            (!ansi_code_in_emphasis(impl) ||
             (MDF_ANSI_STYLED(impl) && !ansi_word_fits_here(impl, paren + cols + 1, 1) &&
              cols + 1 <= (size_t)ansi_word_content_limit(impl)))) {
            *leading = 1;
            impl->ansi_pending_space = 0;
            impl->ansi_pending_space_no_split = 0;
            impl->ansi_pending_space_plain = 0;
            return 0;
        }
    }
    return ansi_flush_pending_space_for(impl, sink, paren ? 1 + ansi_first_code_columns(code, len) : len);
}

static int ansi_capture_inline_code_wrapped(mdf_impl *impl,
                                            const char *code,
                                            size_t code_len,
                                            int leading_space,
                                            int recompute_placement)
{
    ansi_pending_emit_sink pending;
    mdf_sink capture_sink;
    mdf_write_trace saved_trace;
    int rc;

    ansi_pending_emit_clear_output(impl);
    /* Count only committed columns here. The captured bytes include any
     * margin or continuation prefix still due, including after a resize. */
    impl->ansi_pending_emit_start_col = impl->ansi_col;
    pending.impl = impl;
    pending.oom = 0;
    capture_sink.userdata = &pending;
    capture_sink.write = ansi_pending_emit_write;
    saved_trace = impl->opts.write_trace;
    impl->opts.write_trace.userdata = NULL;
    impl->opts.write_trace.emit = NULL;
    if (recompute_placement && impl->ansi_pending_space) {
        leading_space = 0;
        if (ansi_prepare_code_space(impl, &capture_sink, code, code_len, &leading_space) != 0) {
            impl->opts.write_trace = saved_trace;
            if (pending.oom) {
                mdf_impl_mark_oom(impl);
            }
            ansi_pending_emit_clear(impl);
            return -1;
        }
    }
    if (leading_space) {
        if (ansi_pending_emit_append(impl, " ", 1) != 0) {
            impl->opts.write_trace = saved_trace;
            mdf_impl_mark_oom(impl);
            ansi_pending_emit_clear(impl);
            return -1;
        }
        impl->ansi_pending_emit_leading_space = 1;
        ansi_update_visible_output_state(impl, " ", 1);
    }
    if (impl->inline_outer_paren_pending) {
        /* The opening parenthesis belongs with the first code segment.
         * Use the same placement on a resize before the sink write. */
        if ((impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
             !ansi_word_fits_here(impl, 1 + ansi_first_code_columns(code, code_len), 0) &&
             ansi_emit_newline(impl, &capture_sink) != 0) ||
            ansi_ensure_left_margin(impl, &capture_sink) != 0 ||
            ansi_pending_emit_append(impl, "(", 1) != 0) {
            impl->opts.write_trace = saved_trace;
            mdf_impl_mark_oom(impl);
            ansi_pending_emit_clear(impl);
            return -1;
        }
        /* Join only the parenthesis to the code, retaining any wrap. */
        if (!leading_space) impl->ansi_pending_emit_offsets_len--;
        ansi_update_visible_output_state(impl, "(", 1);
        impl->inline_outer_paren_pending = 0;
    }
    rc = ansi_write_inline_code_wrapped(impl, &capture_sink, code, code_len);
    impl->opts.write_trace = saved_trace;
    if (rc != 0) {
        if (pending.oom) {
            mdf_impl_mark_oom(impl);
        }
        ansi_pending_emit_clear(impl);
        return -1;
    }
    return 0;
}

int ansi_reflow_pending_code(mdf_impl *impl)
{
    mdf_ansi_pending_state state;
    const char *code;
    size_t code_len;
    int rc;

    if (!impl->ansi_pending_code_valid || !impl->ansi_pending_emit_valid) {
        return 0;
    }

    state.col = impl->ansi_pending_code_col;
    state.soft_wrap_line = impl->ansi_pending_code_soft_wrap_line;
    state.writing_left_margin = impl->ansi_pending_code_writing_left_margin;
    state.left_margin = impl->ansi_pending_code_left_margin;
    state.suppress_left_margin = impl->ansi_pending_code_suppress_left_margin;
    state.space = impl->ansi_pending_code_space;
    state.space_no_split = impl->ansi_pending_code_space_no_split;
    state.space_plain = impl->ansi_pending_code_space_plain;
    state.style_reset = impl->ansi_pending_code_style_reset;
    state.inline_style = impl->ansi_pending_code_inline_style;
    state.quote_text_open = impl->ansi_pending_code_quote_text_open;
    state.osc8_active = impl->ansi_pending_code_osc8_active;
    state.osc8_pending_reopen = impl->ansi_pending_code_osc8_pending_reopen;
    state.line_has_space = impl->ansi_pending_code_line_has_space;
    state.prev_char = impl->ansi_pending_code_prev_char;
    state.outer_paren_pending = impl->ansi_pending_code_outer_paren_pending;
    state.heading_style_suspended = impl->ansi_pending_code_heading_style_suspended;
    state.heading_style_pending_prefix = impl->ansi_pending_code_heading_style_pending_prefix;
    code = impl->ansi_pending_code;
    code_len = impl->ansi_pending_code_len;
    ansi_restore_pending_state(impl, &state);
    rc = ansi_capture_inline_code_wrapped(impl, code, code_len, 0, 1);
    if (rc != 0) {
        return rc;
    }
    return ansi_store_pending_inline_code(impl, code, code_len, &state);
}

int ansi_reflow_pending_link(mdf_impl *impl, size_t trailing_cols)
{
    ansi_pending_emit_sink pending;
    mdf_sink capture_sink;
    mdf_write_trace saved_trace;
    mdf_ansi_pending_state link_state;
    size_t link_len;
    int start_col;
    int kind;
    int rc;
    int wrapped;

    if (impl->ansi_pending_link_kind == 0 ||
        !impl->ansi_pending_emit_valid ||
        impl->ansi_pending_link == NULL) {
        return 0;
    }
    /* Fragment destinations are an indivisible, unwrapped fallback decision.
     * Their retained bytes have no width-dependent layout to recompute. */
    if (impl->ansi_pending_link_kind == ANSI_LINK_FALLBACK &&
        impl->ansi_pending_link_len > 0 && impl->ansi_pending_link[0] == '#') {
        return 0;
    }
    kind = impl->ansi_pending_link_kind;
    link_len = impl->ansi_pending_link_len;
    link_state = impl->ansi_pending_link_state;
    start_col = link_state.col;
    ansi_restore_pending_state(impl, &link_state);
    ansi_pending_emit_clear_output(impl);
    pending.impl = impl;
    pending.oom = 0;
    capture_sink.userdata = &pending;
    capture_sink.write = ansi_pending_emit_write;
    saved_trace = impl->opts.write_trace;
    impl->opts.write_trace.userdata = NULL;
    impl->opts.write_trace.emit = NULL;
    if (kind == ANSI_LINK_AUTOLINK) {
        ansi_url_fit fit;

        fit = ansi_fit_autolink(impl->ansi_pending_link, link_len, ansi_autolink_limit(impl));
        wrapped = ansi_autolink_needs_wrap(impl, fit.cols + trailing_cols);
        if ((wrapped && ansi_emit_newline(impl, &capture_sink) != 0) ||
            ansi_ensure_left_margin(impl, &capture_sink) != 0) {
            rc = -1;
        } else {
            rc = ansi_capture_autolink(impl, impl->ansi_pending_link, fit);
        }
    } else {
        ansi_sim_input inputs[3];

        /* Reflow the retained fallback payload itself.  Its leading
         * separator, if any, was committed before this decision buffer and
         * must neither be replayed nor moved by a later width change. */
        inputs[0].text = "(";
        inputs[0].len = 1;
        inputs[0].style = ansi_sim_style_flat("");
        inputs[0].kind = ANSI_SIM_STRUCT;
        inputs[1].text = impl->ansi_pending_link;
        inputs[1].len = link_len;
        inputs[1].style = ansi_sim_style_flat(!MDF_ANSI_STYLED(impl) ? "" : mdf_theme_link_url(impl));
        inputs[1].kind = ANSI_SIM_URL;
        inputs[2].text = ")";
        inputs[2].len = 1;
        inputs[2].style = ansi_sim_style_flat("");
        inputs[2].kind = ANSI_SIM_STRUCT;
        rc = ansi_sim_emit_inputs(impl, &capture_sink, inputs, 3);
    }
    impl->opts.write_trace = saved_trace;
    if (rc != 0 || pending.oom) {
        if (pending.oom) {
            mdf_impl_mark_oom(impl);
        }
        return -1;
    }
    /* Rebuilding may clear the retained-link fields.  Keep the original
     * decision context so any further width change reflows from the same
     * committed cursor. */
    impl->ansi_pending_link_len = link_len;
    impl->ansi_pending_link_kind = kind;
    impl->ansi_pending_link_state = link_state;
    impl->ansi_pending_emit_start_col = start_col;
    return 0;
}

static int ansi_inline_emit_code(mdf_impl *impl, mdf_sink *sink)
{
    char style[160];
    const char *prefix;
    const char *code;
    size_t code_len;
    size_t i;
    mdf_text_view merged;
    int trim_padding;
    int use_wrapped_code;
    int capture_leading_space;
    int had_word;
    mdf_ansi_pending_state pending_code_state;

    code = impl->inline_code;
    code_len = impl->inline_code_len;
    memset(&pending_code_state, 0, sizeof(pending_code_state));
    trim_padding = 0;
    if (code_len >= 3 && code[0] == ' ' && code[code_len - 1] == ' ') {
        for (i = 1; i + 1 < code_len; i++) {
            if (code[i] != ' ') {
                trim_padding = 1;
                break;
            }
        }
    }
    if (trim_padding) {
        code++;
        code_len -= 2;
    }
    use_wrapped_code = impl->opts.width > 0;
    capture_leading_space = 0;
    if (impl->format == MDF_FORMAT_HTML && impl->inline_outer_paren_pending) {
        if (ansi_write_visible_cstr(impl, sink, "(") != 0) return -1;
        if (ansi_flush_word(impl, sink) != 0) return -1;
        impl->inline_outer_paren_pending = 0;
    }
    if (impl->inline_outer_paren_pending &&
        code_len != 1 &&
        (!use_wrapped_code ||
         (impl->opts.width > 0 &&
          ansi_word_contains_byte(code, code_len, ' ') &&
          1 + (int)visible_cols(code, code_len) > impl->opts.width - ansi_current_prefix_width(impl)))) {
        if (ansi_write_visible_cstr(impl, sink, "(") != 0) return -1;
        impl->inline_outer_paren_pending = 0;
    }
    if (impl->word.len > 0 &&
        ansi_source_ends_with_open_bracket(impl, mdf_text_word(&impl->word)) &&
        ansi_word_contains_byte(code, code_len, ' ') &&
        ansi_word_needs_split(impl, ansi_pending_word_columns(impl) + visible_cols(code, code_len))) {
        if (mdf_text_join(&merged, mdf_text_word(&impl->word), mdf_text_memory(code, code_len)) != 0) return -1;
        if (impl->ansi_pending_space &&
            ansi_flush_pending_space_only_for(impl, sink, ansi_source_columns(impl, merged)) != 0) return -1;
        if (ansi_write_plain_source_code_wrapped(impl, sink, merged) != 0) return -1;
        mdf_word_clear(&impl->word);
        impl->inline_mode = 0;
        impl->inline_code_len = 0;
        impl->inline_code_delim_len = 0;
        impl->inline_code_pending_ticks = 0;
        return 0;
    }
    had_word = impl->word.len > 0;
    if (had_word) {
        if (ansi_flush_word_reserved(impl, sink, code_len) != 0) return -1;
    }
    if (use_wrapped_code && code_len > 0) {
        ansi_capture_pending_state(impl, &pending_code_state);
    }
    if (!had_word && use_wrapped_code) {
        if (ansi_prepare_code_space(impl, sink, code, code_len, &capture_leading_space) != 0) return -1;
    } else if (!had_word && ansi_flush_pending_space_for(impl, sink, code_len) != 0) {
        return -1;
    }
    if (use_wrapped_code) {
        if (impl->inline_outer_paren_pending && ansi_ensure_left_margin(impl, sink) != 0) return -1;
        if (code_len > 0) {
            int saved_space;
            int saved_space_no_split;
            int saved_space_plain;

            /* The snapshot begins after every prefix that has reached the
             * sink, including a left margin required by an outer parenthesis. */
            saved_space = pending_code_state.space;
            saved_space_no_split = pending_code_state.space_no_split;
            saved_space_plain = pending_code_state.space_plain;
            ansi_capture_pending_state(impl, &pending_code_state);
            if (capture_leading_space) {
                /* This separator belongs to the pending decision rather than
                 * the sink-visible prefix captured above. */
                pending_code_state.space = saved_space;
                pending_code_state.space_no_split = saved_space_no_split;
                pending_code_state.space_plain = saved_space_plain;
            }
        }
        if (code_len > 0 &&
            ansi_capture_inline_code_wrapped(impl, code, code_len,
                                             capture_leading_space, 0) != 0) return -1;
        if (code_len > 0 &&
            ansi_store_pending_inline_code(impl, code, code_len, &pending_code_state) != 0) return -1;
        impl->inline_mode = 0;
        impl->inline_code_len = 0;
        impl->inline_code_delim_len = 0;
        impl->inline_code_pending_ticks = 0;
        return 0;
    }
    prefix = MDF_ANSI_STYLED(impl) ? ansi_inline_code_style(impl, style, sizeof(style)) : "";
    if (impl->format == MDF_FORMAT_HTML) {
        if (code_len > 0 && ansi_emit_styled_visible_chunk(impl, sink, prefix, code, code_len) != 0) {
            return -1;
        }
        if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        impl->inline_mode = 0;
        impl->inline_code_len = 0;
        impl->inline_code_delim_len = 0;
        impl->inline_code_pending_ticks = 0;
        return 0;
    }
    if (MDF_ANSI_STYLED(impl) && ansi_emit_styled_prefix(impl, sink, prefix) != 0) return -1;
    if (code_len > 0 && ansi_write_visible(impl, sink, code, code_len) != 0) return -1;
    if (ansi_flush_word(impl, sink) != 0) return -1;
    if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
    impl->inline_mode = 0;
    impl->inline_code_len = 0;
    impl->inline_code_delim_len = 0;
    impl->inline_code_pending_ticks = 0;
    return 0;
}

/* Only an unescaped ')' outside nested parentheses closes a destination. */
static int ansi_link_destination_closes(size_t *depth, int *escaped, char c)
{
    if (*escaped) {
        *escaped = 0;
    } else if (c == '\\') {
        *escaped = 1;
    } else if (c == '(') {
        (*depth)++;
    } else if (c == ')') {
        if (*depth == 0) return 1;
        (*depth)--;
    }
    return 0;
}

static int ansi_inline_append_link_destination(mdf_impl *impl, char c)
{
    int escaped;

    escaped = impl->inline_url_escaped;
    if (ansi_link_destination_closes(&impl->inline_url_paren_depth,
                                    &impl->inline_url_escaped, c)) return 1;
    /* Retain the escape until the following byte arrives, even across feeds. */
    if (escaped && mdf_markdown_escapable_char(c)) {
        impl->inline_url_len--;
    }
    return ansi_inline_append(impl, &impl->inline_url, &impl->inline_url_len,
                              &impl->inline_url_cap, &c, 1);
}

/* Use the ordinary URL separator rule for either order of the two
 * pieces. Joining views does not copy or retain any text. */
static int ansi_flush_space_before_url(mdf_impl *impl, mdf_sink *sink, size_t columns,
                                       mdf_text_view first, mdf_text_view second)
{
    mdf_text_view word;

    if (!impl->ansi_pending_space) return 0;
    if (!ansi_word_fits_here(impl, columns, 1) &&
        (impl->ansi_col + 1 == ansi_current_rendered_prefix_width(impl) ||
         (!impl->ansi_pending_space_no_split && mdf_text_join(&word, first, second) == 0 &&
          ansi_can_wrap_after_space(impl, word)))) columns = 0;
    return ansi_flush_pending_space_only_for(impl, sink, columns);
}

/* Both completed and still-open emphasis use the same word decision.
 * Return zero without writing if the pieces need separate layout. */
static int ansi_try_attached_word(mdf_impl *impl, mdf_sink *sink, const char *style,
                                  mdf_text_view text, size_t columns)
{
    mdf_text_view plain;
    int terminal_url;

    /* A preceding span with a suffix needs its own reset before the
     * suffix. Use the normal reserved-width flush for that decision. */
    if (impl->ansi_pending_final_emph_suffix) return 0;
    plain = mdf_text_word(&impl->word);
    columns += ansi_pending_word_columns(impl);
    terminal_url = ansi_terminal_link_wrap(impl) &&
                   (ansi_word_contains_url(&impl->word) || ansi_source_is_url_like(impl, text));
    if (!terminal_url && !ansi_word_fits_here(impl, columns, impl->ansi_pending_space)) {
        if (ansi_word_needs_split(impl, columns)) return 0;
        if (!impl->ansi_pending_space && ansi_emit_newline(impl, sink) != 0) return -1;
    }
    if (terminal_url) {
        size_t lead;

        /* If even the plain and styled text before the address cannot
         * share a row, let the ordinary style boundary separate them. */
        lead = ansi_url_lead(text);
        if (lead && !ansi_word_contains_url(&impl->word) &&
            ansi_word_needs_split(impl, ansi_pending_word_columns(impl) +
                                  ansi_source_columns(impl, mdf_text_slice(text, 0, lead)))) return 0;
        /* An emphasis opener inside an address is already literal. Any
         * style reaching this decision encloses the following text. */
        ansi_clear_final_emphasis(impl);
        if (ansi_flush_space_before_url(impl, sink, columns, plain, text) != 0) return -1;
        if (ansi_emit_terminal_rows(impl, sink, plain, style, text, ANSI_TERMINAL_ATTACH) != 0) return -1;
    } else {
        if (ansi_flush_pending_space_only_for(impl, sink, columns) != 0 ||
            ansi_emit_attached_sources(impl, sink, plain, style, text, 0) != 0) return -1;
        ansi_update_visible_source_state(impl, plain);
        ansi_update_visible_source_state(impl, text);
    }
    mdf_word_clear(&impl->word);
    return 1;
}

/* An adjacent style starts a new decision even without a separator.
 * Fit it against the cursor left by the preceding emission. */
static int ansi_start_styled_word(mdf_impl *impl, mdf_sink *sink, size_t columns)
{
    if (impl->ansi_pending_space) return ansi_flush_pending_space_only_for(impl, sink, columns);
    if (!ansi_word_fits_here(impl, columns, 0) && impl->ansi_col > ansi_current_rendered_prefix_width(impl))
        return ansi_emit_newline(impl, sink);
    return 0;
}

static int ansi_flush_attached_emphasis_prefix(mdf_impl *impl, mdf_sink *sink, size_t suffix_cols)
{
    impl->ansi_pending_attached_style = NULL;
    if (ansi_flush_word_reserved(impl, sink, suffix_cols) != 0) return -1;
    impl->inline_emph_after_word = 0;
    /* A separator still pending after the prefix belongs to the next word. */
    return impl->ansi_pending_space ? 0 : ansi_start_styled_word(impl, sink, suffix_cols);
}

static int ansi_inline_emit_pending_emphasis(mdf_impl *impl, mdf_sink *sink, size_t reserve_cols)
{
    const char *prefix;
    const char *effective_prefix;
    const char *continuation_prefix;
    mdf_text_view text;
    size_t text_len;
    size_t first_word_cols;
    size_t first_word_reserve;
    size_t attached_word_cols;
    int single_word;
    int merge_attached_suffix;
    int consumed_trailing_suffix;
    char heading_style_buf[160];

    impl->inline_emph_pending = 0;
    consumed_trailing_suffix = 0;
    text = mdf_text_word(&impl->emph_word);
    text_len = text.len;
    if (text_len == 0 && impl->inline_emph_after_word && impl->emph_word.truncated) {
        impl->ansi_pending_attached_style = NULL;
        ansi_inline_clear_emphasis_state(impl);
        return ansi_flush_word(impl, sink);
    }
    /* Delimiters were consumed by the inline parser. A marker still
     * present in the payload is visible text, including escaped pairs. */
    if (impl->inline_emph_nested_close_count < 0) {
        prefix = mdf_theme_emphasis_strong(impl);
    } else if (impl->inline_emph_count <= 1) {
        prefix = mdf_theme_emphasis(impl);
    } else if (impl->inline_emph_count == 2) {
        prefix = mdf_theme_strong(impl);
    } else {
        prefix = mdf_theme_emphasis_strong(impl);
    }
    effective_prefix = prefix;
    continuation_prefix = prefix;
    if (impl->heading_open) {
        effective_prefix = ansi_heading_inline_style(impl, impl->heading_level, prefix, heading_style_buf, sizeof(heading_style_buf));
        continuation_prefix = ansi_heading_inline_suffix(impl, prefix);
    }
    single_word = !ansi_source_contains_space(impl, text);
    if (impl->inline_emph_after_word &&
        impl->word.len > 0 &&
        single_word) {
        int emitted;

        emitted = ansi_try_attached_word(impl, sink, effective_prefix, text,
                                         ansi_source_columns(impl, text) + reserve_cols);
        if (emitted < 0) return -1;
        if (emitted) {
            if (MDF_ANSI_STYLED(impl)) {
                impl->ansi_pending_style_reset = 1;
                if (impl->heading_open) impl->heading_style_pending_prefix = 1;
            }
            impl->ansi_active_inline_style = NULL;
            impl->ansi_pending_inline_style = NULL;
            goto finish_emphasis;
        }
    }
    first_word_reserve = reserve_cols;
    first_word_cols = ansi_source_first_word_cols(impl, text);
    attached_word_cols = first_word_cols + ansi_source_columns(impl, mdf_text_word(&impl->word));
    merge_attached_suffix = !impl->inline_emph_after_word &&
                            impl->word.len > 0 &&
                            single_word &&
                            ansi_source_has_em_dash_prefix(impl, mdf_text_word(&impl->word)) &&
                            impl->opts.width > 0 &&
                            attached_word_cols > (size_t)impl->opts.width &&
                            !ansi_source_suffix_trailing_only(impl, mdf_text_word(&impl->word));
    if (!merge_attached_suffix &&
        !impl->inline_emph_after_word &&
        impl->word.len > 0 &&
        !single_word &&
        ansi_source_has_em_dash_prefix(impl, mdf_text_word(&impl->word))) {
        first_word_reserve = 0;
    }
    first_word_cols += first_word_reserve;
    if (!impl->inline_emph_after_word &&
        impl->word.len > 0 &&
        ansi_source_has_em_dash_prefix(impl, mdf_text_word(&impl->word))) {
        first_word_cols += 2;
    }
    if (impl->inline_emph_after_word &&
        ansi_flush_attached_emphasis_prefix(impl, sink, first_word_cols) != 0) return -1;
    if (single_word &&
        ansi_terminal_link_wrap(impl) && ansi_source_is_url_like(impl, text)) {
        if (ansi_flush_space_before_url(impl, sink, attached_word_cols, text, mdf_text_word(&impl->word)) != 0)
            return -1;
        if (ansi_emit_styled_source_reset_suffix(impl, sink, effective_prefix,
                text, mdf_text_word(&impl->word)) != 0) return -1;
        if (impl->heading_open) impl->heading_style_suspended = 1;
        mdf_word_clear(&impl->word);
        impl->ansi_pending_attached_style = NULL;
        ansi_inline_clear_emphasis_state(impl);
        return 0;
    }
    if (ansi_start_styled_word(impl, sink, first_word_cols) != 0) return -1;
    if (impl->heading_open && (impl->heading_style_suspended || impl->heading_style_pending_prefix) &&
        impl->ansi_col == (impl->quote_wrap_active ? 0 : impl->heading_level + 1)) {
        continuation_prefix = effective_prefix;
    }
    if (impl->heading_open && MDF_ANSI_STYLED(impl) &&
        impl->ansi_col != (impl->quote_wrap_active ? 0 : impl->heading_level + 1)) {
        impl->ansi_pending_style_reset = 1;
    }
    if (single_word &&
        impl->word.len > 0 &&
        ansi_source_has_em_dash_prefix(impl, mdf_text_word(&impl->word)) &&
        !ansi_source_suffix_trailing_only(impl, mdf_text_word(&impl->word)) &&
        !merge_attached_suffix &&
        text_len + impl->word.len + 1 <= 512) {
        const char *style;
        mdf_text_view combined;

        style = (impl->heading_open && impl->ansi_col == (impl->quote_wrap_active ? 0 : impl->heading_level + 1)) ? continuation_prefix : effective_prefix;
        if (impl->opts.width > 0 &&
            ansi_source_columns(impl, text) + ansi_source_columns(impl, mdf_text_word(&impl->word)) > (size_t)impl->opts.width) {
            if (mdf_text_join(&combined, text, mdf_text_word(&impl->word)) != 0 ||
                ansi_write_styled_split_source_full_width(impl, sink, style, combined) != 0) return -1;
            impl->ansi_pending_style_reset = 1;
        } else if (ansi_emit_styled_source_reset_suffix(impl, sink, style, text, mdf_text_word(&impl->word)) != 0) return -1;
        mdf_word_clear(&impl->word);
        impl->ansi_pending_attached_style = NULL;
        if (impl->heading_open) {
            impl->heading_style_suspended = 1;
        }
        impl->inline_mode = 0;
        mdf_word_clear(&impl->emph_word);
        impl->inline_emph_count = 0;
        impl->inline_emph_close_count = 0;
        impl->inline_emph_pending = 0;
        impl->inline_emph_after_word = 0;
        return 0;
    }
    if (single_word &&
        impl->word.len > 0 &&
        ansi_source_suffix_trailing_only(impl, mdf_text_word(&impl->word)) &&
        !merge_attached_suffix &&
        text_len + impl->word.len + 64 <= 512) {
        const char *style;

        style = (impl->heading_open && impl->ansi_col == (impl->quote_wrap_active ? 0 : impl->heading_level + 1)) ? continuation_prefix : effective_prefix;
        if (ansi_word_needs_split(impl, attached_word_cols)) {
            if (ansi_write_styled_split_source_reset_suffix(impl, sink, style, text, mdf_text_word(&impl->word)) != 0) return -1;
        } else if (ansi_emit_styled_source_reset_suffix(impl, sink, style, text, mdf_text_word(&impl->word)) != 0) return -1;
        mdf_word_clear(&impl->word);
        impl->ansi_pending_attached_style = NULL;
        if (impl->heading_open) {
            impl->heading_style_suspended = 1;
        }
        impl->inline_mode = 0;
        mdf_word_clear(&impl->emph_word);
        impl->inline_emph_count = 0;
        impl->inline_emph_close_count = 0;
        impl->inline_emph_pending = 0;
        impl->inline_emph_after_word = 0;
        return 0;
    }
    if (merge_attached_suffix && impl->word.len > 0 && text_len + impl->word.len <= 512) {
        mdf_text_view combined;
        if (mdf_text_join(&combined, text, mdf_text_word(&impl->word)) != 0 ||
            ansi_write_styled_split_source_full_width(impl, sink, effective_prefix, combined) != 0) return -1;
        impl->ansi_pending_style_reset = 1;
        mdf_word_clear(&impl->word);
    } else if (ansi_write_styled_source_span_reserved(impl, sink, text, effective_prefix, reserve_cols) != 0) return -1;
    if (merge_attached_suffix && impl->word.len > 0) {
        ansi_sim_style attached_sim_style;
        attached_sim_style = ansi_sim_style_flat(effective_prefix);
        if (ansi_sim_emit_styled_source_direct(impl, sink, mdf_text_word(&impl->word),
                &attached_sim_style, &attached_sim_style) != 0) return -1;
        mdf_word_clear(&impl->word);
    }
    consumed_trailing_suffix = impl->word.len == 0 && reserve_cols > 0;
    if (MDF_ANSI_STYLED(impl) && !consumed_trailing_suffix) {
        impl->ansi_pending_style_reset = 1;
    }
    if (impl->heading_open) {
        impl->heading_style_suspended = 1;
    }
finish_emphasis:
    impl->ansi_pending_attached_style = NULL;
    impl->inline_mode = 0;
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_count = 0;
    impl->inline_emph_close_count = 0;
    impl->inline_emph_pending = 0;
    impl->inline_emph_after_word = 0;
    return 0;
}

static int ansi_emit_emphasis_before_suffix(mdf_impl *impl, mdf_sink *sink, char next)
{
    size_t charged;

    /* A possible link or code opener is still part of the word on literal
     * recovery. Confirmed constructs flush it. Keep only the byte count. */
    charged = isspace((unsigned char)next) ? 0 : ansi_word_charge(impl);
    if (ansi_inline_emit_pending_emphasis(impl, sink,
            impl->inline_emph_after_word ? 0 : ansi_pending_word_columns(impl)) != 0) return -1;
    ansi_carry_word_charge(impl, charged);
    return 0;
}

static const char *ansi_inline_emphasis_prefix(mdf_impl *impl, int continuation, char *buf, size_t buf_cap)
{
    const char *prefix;

    if (impl->inline_emph_nested_delim != 0 &&
        impl->inline_emph_nested_count > 0) {
        prefix = ansi_inline_nested_emphasis_style(impl,
                                                  impl->inline_emph_nested_count,
                                                  buf,
                                                  buf_cap);
    } else if (impl->inline_emph_nested_delim != 0 &&
        impl->inline_emph_nested_count == 0 &&
        (impl->inline_emph_count == 2 || impl->inline_emph_nested_close_count < 0)) {
        prefix = mdf_theme_emphasis_strong(impl);
    } else if (impl->inline_emph_count <= 1) {
        prefix = mdf_theme_emphasis(impl);
    } else if (impl->inline_emph_count == 2) {
        prefix = mdf_theme_strong(impl);
    } else {
        prefix = mdf_theme_emphasis_strong(impl);
    }
    if (impl->heading_open) {
        return continuation ? ansi_heading_inline_suffix(impl, prefix) :
                              ansi_heading_inline_style(impl, impl->heading_level, prefix, buf, buf_cap);
    }
    return prefix;
}

static const char *ansi_inline_outer_emphasis_prefix(mdf_impl *impl, int continuation, char *buf, size_t buf_cap)
{
    const char *prefix;

    if (impl->inline_emph_count <= 1) {
        prefix = mdf_theme_emphasis(impl);
    } else if (impl->inline_emph_count == 2) {
        prefix = mdf_theme_strong(impl);
    } else {
        prefix = mdf_theme_emphasis_strong(impl);
    }
    if (impl->heading_open) {
        return continuation ? ansi_heading_inline_suffix(impl, prefix) :
                              ansi_heading_inline_style(impl, impl->heading_level, prefix, buf, buf_cap);
    }
    return prefix;
}

void ansi_inline_clear_emphasis_state(mdf_impl *impl)
{
    impl->inline_mode = 0;
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_count = 0;
    impl->inline_emph_close_count = 0;
    impl->inline_emph_pending = 0;
    impl->inline_emph_after_word = 0;
    impl->inline_emph_streaming = 0;
    impl->inline_emph_skip_spaces = 0;
    ansi_clear_nested_emphasis(impl);
    ansi_clear_final_emphasis(impl);
}

int ansi_inline_emit_streamed_emphasis_word(mdf_impl *impl, mdf_sink *sink, int closing)
{
    const char *prefix;
    const char *active_prefix;
    size_t word_cols;
    size_t reserve;
    char heading_style_buf[160];

    /* Include the one trailing mark in layout before a nested style
     * closes, even though its bytes will follow the style reset. */
    reserve = impl->inline_url_punct_len && ansi_terminal_link_wrap(impl) ?
              visible_cols(impl->inline_url_punct, impl->inline_url_punct_len) : 0;
    if (impl->inline_emph_streaming >= 2) {
        if (impl->inline_emph_nested_count && ansi_emphasis_has_content(impl))
            ansi_commit_nested_content(impl);
        if (reserve) return ansi_flush_word_reserved(impl, sink, reserve);
        return ansi_flush_word(impl, sink);
    }
    if (impl->emph_word.len == 0) {
        if (impl->emph_word.truncated && impl->inline_emph_after_word) {
            if (ansi_flush_word(impl, sink) != 0) return -1;
            impl->inline_emph_after_word = 0;
            mdf_word_clear(&impl->emph_word);
            /* Truncation discards payload, never the word boundary.
             * Later words can open nested styles even if no styled
             * bytes of the first word reached the sink. */
            impl->inline_emph_streaming = 2;
            if (MDF_ANSI_STYLED(impl)) {
                /* Start the style on the first visible word, leaving the
                 * parser-owned separator in the preceding style. */
                impl->ansi_pending_space_plain = 1;
                impl->ansi_pending_inline_style = ansi_inline_emphasis_prefix(impl, 1, NULL, 0);
            }
        }
        return 0;
    }
    word_cols = ansi_source_columns(impl, mdf_text_word(&impl->emph_word)) + reserve;
    prefix = ansi_inline_emphasis_prefix(impl, closing ? 1 : 0, heading_style_buf, sizeof(heading_style_buf));
    active_prefix = ansi_inline_emphasis_prefix(impl, 1, NULL, 0);
    if (impl->inline_emph_after_word &&
        impl->word.len > 0 &&
        impl->emph_word.len > 0 &&
        !ansi_source_contains_space(impl, mdf_text_word(&impl->emph_word))) {
        int emitted;

        emitted = ansi_try_attached_word(impl, sink, prefix, mdf_text_word(&impl->emph_word),
                                         word_cols);
        if (emitted < 0) return -1;
        if (emitted) {
            if (MDF_ANSI_STYLED(impl)) impl->ansi_active_inline_style = active_prefix;
            impl->inline_emph_after_word = 0;
            mdf_word_clear(&impl->emph_word);
            impl->inline_emph_streaming = 2;
            return 0;
        }
    }
    if (impl->inline_emph_after_word) {
        if (ansi_flush_attached_emphasis_prefix(impl, sink, word_cols) != 0) return -1;
    } else if (ansi_start_styled_word(impl, sink, word_cols) != 0) return -1;
    if (ansi_write_styled_source_words(impl, sink, mdf_text_word(&impl->emph_word), prefix, 1, 0) != 0) {
        return -1;
    }
    if (MDF_ANSI_STYLED(impl)) {
        impl->ansi_active_inline_style = active_prefix;
    }
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_streaming = 2;
    return 0;
}

static void ansi_leave_nested_style(mdf_impl *impl, int skip_extra)
{
    if (impl->inline_emph_parent_count) {
        impl->inline_emph_nested_delim = impl->inline_emph_parent_delim;
        impl->inline_emph_nested_count = impl->inline_emph_parent_count;
        impl->inline_emph_nested_committed = impl->inline_emph_parent_committed;
        impl->inline_emph_nested_close_count = 0;
        impl->inline_emph_parent_delim = 0;
        impl->inline_emph_parent_count = 0;
        impl->inline_emph_parent_committed = 0;
        return;
    }
    if (!skip_extra) impl->inline_emph_nested_delim = 0;
    impl->inline_emph_nested_count = 0;
    impl->inline_emph_nested_close_count = skip_extra ? -1 : 0;
    impl->inline_emph_nested_committed = 0;
}

/* Adjacent nested markers require a matching outer delimiter. A pair
 * starting later in the payload resolves independently of the outer one. */
static int ansi_inline_flush_unmatched_nested_emphasis(mdf_impl *impl, mdf_sink *sink)
{
    int i;

    if (impl->inline_emph_nested_delim != 0 &&
        impl->inline_emph_nested_count == 0 &&
        impl->inline_emph_nested_close_count < 0) {
        impl->inline_emph_nested_delim = 0;
        impl->inline_emph_nested_close_count = 0;
        impl->inline_emph_nested_committed = 0;
        return 0;
    }
    if (impl->inline_emph_nested_delim != 0 &&
        impl->inline_emph_nested_count == 0 &&
        impl->inline_emph_nested_close_count > 0) {
        if (impl->inline_emph_after_word && impl->inline_emph_streaming == 1) {
            /* Only a rejected opener belongs to the visible word. The
             * inner pair stays outside its budget until the outer closer
             * settles the style, even when the payload was truncated. */
            if (impl->ansi_emph_marker_pending) {
                impl->ansi_emph_marker_pending = 0;
                impl->inline_emph_nested_close_count = -1;
                return 0;
            }
            if (mdf_word_insert_markers(impl, &impl->emph_word, impl->word.emitted + impl->word.len, 0,
                    impl->inline_emph_nested_delim, (size_t)impl->inline_emph_nested_close_count) != 0) return -1;
            impl->inline_emph_nested_close_count = 0;
        }
        /* A rejected first marker is text in the outer style, even
         * when no earlier word has established that terminal style. */
        if (impl->inline_emph_nested_close_count && MDF_ANSI_STYLED(impl) &&
            !impl->ansi_active_inline_style && !impl->ansi_pending_inline_style)
            impl->ansi_pending_inline_style = ansi_inline_outer_emphasis_prefix(impl, 1, NULL, 0);
        while (impl->inline_emph_nested_close_count > 0) {
            if (ansi_write_visible_char(impl, sink, impl->inline_emph_nested_delim) != 0) return -1;
            impl->inline_emph_nested_close_count--;
        }
        ansi_leave_nested_style(impl, 0);
        return 0;
    }
    if (impl->inline_emph_nested_delim == 0 || impl->inline_emph_nested_count <= 0) {
        return 0;
    }
    /* A rejected opener precedes even a wholly discarded payload.
     * Insert it before the cut instead of appending after the cut. */
    if (impl->word.len || impl->word.truncated) {
        if (!impl->inline_emph_nested_committed) {
            if (mdf_word_insert_markers(impl, &impl->word, impl->word.emitted, 0, impl->inline_emph_nested_delim,
                                         (size_t)impl->inline_emph_nested_count) != 0) return -1;
            for (i = 0; i < impl->inline_emph_nested_close_count; i++) {
                if (mdf_word_append(impl, &impl->word, &impl->inline_emph_nested_delim, 1) != 0) return -1;
            }
        }
    } else {
        if (!impl->inline_emph_nested_committed) {
            for (i = 0; i < impl->inline_emph_nested_count; i++) {
                if (ansi_write_visible_char(impl, sink, impl->inline_emph_nested_delim) != 0) return -1;
            }
        }
        if (impl->emph_word.len > 0 &&
            ansi_write_visible_source(impl, sink, mdf_text_word(&impl->emph_word)) != 0) {
            return -1;
        }
        for (i = 0; i < impl->inline_emph_nested_close_count; i++) {
            if (ansi_write_visible_char(impl, sink, impl->inline_emph_nested_delim) != 0) return -1;
        }
    }
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_streaming = 2;
    /* A rejected marker attached to an emitted prefix (e.g. the star
     * after src/) belongs to that same styled word. An unmatched run
     * starting a new word still recovers in the outer span. */
    if (impl->word.emitted && impl->inline_emph_parent_count && !impl->inline_emph_nested_committed) {
        ansi_leave_nested_style(impl, 0);
        return ansi_resume_outer_style(impl, NULL);
    }
    ansi_clear_nested_emphasis(impl);
    return 0;
}

static int ansi_inline_pop_pending_word_backslash(mdf_impl *impl)
{
    if (impl->word.len == 0 || impl->word.escaped_tail ||
        ((char)mdf_word_byte(impl, &impl->word, impl->word.len - 1)) != '\\') {
        return 0;
    }
    if (mdf_word_shrink(impl, &impl->word, impl->word.len - 1) != 0) return -1;
    impl->ansi_prev_char = impl->word.len > 0 ? ((char)mdf_word_byte(impl, &impl->word, impl->word.len - 1)) : 0;
    return 1;
}

/* The last visible byte may be ahead of the sink or beyond the word cut. */
static char ansi_inline_previous(mdf_impl *impl)
{
    if (impl->inline_mode == 5) {
        if ((impl->inline_emph_streaming < 2 || impl->inline_emph_nested_count > 0) &&
            (impl->emph_word.len || impl->emph_word.truncated))
            return ansi_word_previous(&impl->emph_word);
        if (impl->word.len || impl->word.truncated) return ansi_word_previous(&impl->word);
        if (impl->inline_emph_skip_spaces) return 0;
    } else if (impl->inline_emph_pending) {
        if (impl->inline_emph_after_word || (!impl->word.len && !impl->word.truncated))
            return ansi_word_previous(&impl->emph_word);
        return ansi_word_previous(&impl->word);
    }
    /* A closed multiword span can still own an unstyled suffix. Its
     * lexical tail precedes the next delimiter, even after truncation. */
    if (impl->ansi_pending_final_emph_suffix) return ansi_word_previous(&impl->word);
    return impl->ansi_pending_space && !impl->word.len ? 0 : impl->ansi_prev_char;
}

static int ansi_literal_underscore(mdf_impl *impl)
{
    char prev;

    prev = ansi_inline_previous(impl);
    if (ascii_is_alnum_char(prev)) return impl->inline_mode != 5;
    if (impl->ansi_literal_underscore_run && prev == '_') return 1;
    return 0;
}

static int ansi_word_has_marker(const mdf_word_storage *word, char marker)
{
    return marker == '_' ? word->has_underscore : word->has_star;
}

/* Classify the left side of a delimiter before emitting its word. The
 * existing four-byte tail covers a complete UTF-8 code point. */
static unsigned long ansi_emphasis_previous_codepoint(mdf_impl *impl)
{
    const mdf_word_storage *word;
    unsigned char prev;

    word = ansi_emphasis_payload(impl);
    if (!word->len && !word->truncated && word->emitted && word->discarded_tail[3])
        return inline_emphasis_previous_codepoint((const char *)word->discarded_tail, sizeof(word->discarded_tail));
    prev = (unsigned char)ansi_inline_previous(impl);
    if (!prev) return ' ';
    if (prev < 0x80) return prev;
    return inline_emphasis_previous_codepoint((const char *)ansi_word_lexical_tail(word), sizeof(word->tail));
}

/* Straight quotes are bidirectional. The lexical head restarts after
 * whitespace and tracks the first byte even past the storage limit. */
static int ansi_emphasis_opening_punctuation(mdf_impl *impl, unsigned long cp)
{
    if (cp < 128 && ansi_is_quote_char((char)cp)) {
        const mdf_word_storage *word;

        word = ansi_emphasis_payload(impl);
        return word->head_len == 1 && (!word->emitted || word->head_offset);
    }
    return mdf_unicode_is_opening_punctuation(cp);
}

static int ansi_resume_outer_style(mdf_impl *impl, const char *closed_style)
{
    const char *outer_style;
    char outer_style_buf[160];

    if (MDF_ANSI_STYLED(impl)) {
        outer_style = impl->inline_emph_nested_count ?
            ansi_inline_emphasis_prefix(impl, 0, outer_style_buf, sizeof(outer_style_buf)) :
            ansi_inline_outer_emphasis_prefix(impl, 0, outer_style_buf, sizeof(outer_style_buf));
        if (impl->heading_open) {
            outer_style = ansi_store_owned_inline_style(impl, outer_style);
            if (outer_style == NULL) return -1;
        }
        impl->ansi_pending_inline_style = outer_style;
        impl->ansi_active_inline_style = NULL;
        if (closed_style != NULL && closed_style[0] != '\0') impl->ansi_pending_style_reset = 1;
    }
    return 0;
}

/* A change of style or a possible link decides the preceding segment
 * immediately. Only a confirmed link or word boundary resets its budget.
 * Rejected labels and autolinks recover into the same charged word. */
static int ansi_emit_emphasis_segment(mdf_impl *impl, mdf_sink *sink)
{
    const mdf_word_storage *word;
    unsigned char tail[sizeof(impl->word.discarded_tail)];
    size_t charged;

    /* A style transition settles layout but not the next delimiter's
     * left neighbour. Keep one lexical character with the byte charge. */
    word = ansi_emphasis_payload(impl);
    memcpy(tail, word->len && !word->truncated ? word->tail : word->discarded_tail, sizeof(tail));
    charged = ansi_word_charge(impl);
    if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) != 0) return -1;
    ansi_carry_word_charge(impl, charged);
    if (impl->word.emitted) memcpy(impl->word.discarded_tail, tail, sizeof(tail));
    return 0;
}

static int ansi_close_nested_emphasis(mdf_impl *impl, mdf_sink *sink, int skip_extra)
{
    const char *closed_style;

    if (ansi_emit_emphasis_segment(impl, sink) != 0) return -1;
    closed_style = MDF_ANSI_STYLED(impl) ? ansi_inline_emphasis_prefix(impl, 1, NULL, 0) : NULL;
    ansi_leave_nested_style(impl, skip_extra);
    return ansi_resume_outer_style(impl, closed_style);
}

/* Only the closing run tells us which layer of a triple was inner.
 * Emit the combined style once, then resume the remaining layer just
 * as for a pair of separately opened nested styles. */
static int ansi_close_triple_part(mdf_impl *impl, mdf_sink *sink, int count)
{
    impl->inline_emph_close_count = 0;
    if (ansi_emit_emphasis_segment(impl, sink) != 0) return -1;
    impl->inline_emph_count -= count;
    return ansi_resume_outer_style(impl, mdf_theme_emphasis_strong(impl));
}

/* A space or trailing punctuation can confirm a partial closer only
 * after nonspace content. In ***2 * 3*** the second space settles the
 * literal operator, even while the parser still owns that separator. */
static int ansi_start_nested_run(mdf_impl *impl, mdf_sink *sink);

static int ansi_resolve_triple_run(mdf_impl *impl, mdf_sink *sink, unsigned long next)
{
    unsigned long previous;

    if (impl->inline_mode != 5 || impl->inline_emph_count != 3 || impl->inline_emph_nested_delim) return 0;
    previous = ansi_emphasis_previous_codepoint(impl);
    if (mdf_unicode_is_whitespace(previous)) {
        /* After whitespace a shorter run before punctuation can open
         * a span, as in ***Press *“yes”* now***. */
        if (!mdf_unicode_is_whitespace(next) && impl->inline_emph_close_count < 3)
            return ansi_start_nested_run(impl, sink);
        while (impl->inline_emph_close_count > 0) {
            if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, impl->inline_emph_delim) != 0) return -1;
            impl->inline_emph_close_count--;
        }
        return 0;
    }
    if (impl->inline_emph_close_count >= 3) return 0;
    /* With punctuation on both sides, an opening bracket or quote on
     * either side favours nesting, as in ***see (**$10**) last***.
     * Whitespace cannot start the payload. After ordinary text the
     * same run still closes one style, as in ***abc**(def)*. */
    if (inline_emphasis_punctuation(previous) &&
        (mdf_unicode_is_opening_punctuation(next) ||
         (ansi_emphasis_opening_punctuation(impl, previous) && !mdf_unicode_is_whitespace(next))))
        return ansi_start_nested_run(impl, sink);
    return ansi_close_triple_part(impl, sink, impl->inline_emph_close_count);
}

/* A nested opener changes the style within this word. A preceding
 * breakable space has already settled the previous word's charge. */
static int ansi_begin_nested_style(mdf_impl *impl, mdf_sink *sink, char marker)
{
    size_t charged;

    /* Deeper nesting is unsupported. Treat a fourth opener literally
     * even if the remaining markers look unbalanced. Never replace an
     * enclosing span or change text already committed to the sink. */
    if (impl->inline_emph_parent_count)
        return ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, marker);
    charged = ansi_word_charge(impl);
    if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) != 0) return -1;
    /* In abcd****x the outer span has no payload yet. Commit abcd
     * before the inner span takes over word storage. A recovered marker
     * can then only follow the prefix and shares its remaining budget. */
    if (impl->inline_emph_after_word && ansi_flush_attached_emphasis_prefix(impl, sink, 0) != 0) return -1;
    /* The opener decides the style, but only the nested word decides
     * whether its preceding separator fits. Keep it outside the style. */
    if (impl->ansi_pending_space) impl->ansi_pending_space_plain = 1;
    /* A new run after whitespace can reuse either active delimiter. */
    if (impl->inline_emph_nested_count) {
        impl->inline_emph_parent_delim = impl->inline_emph_nested_delim;
        impl->inline_emph_parent_count = (unsigned char)impl->inline_emph_nested_count;
        impl->inline_emph_parent_committed = (unsigned char)impl->inline_emph_nested_committed;
    }
    impl->inline_emph_nested_delim = marker;
    impl->inline_emph_nested_count = 0;
    impl->inline_emph_nested_close_count = 1;
    impl->inline_emph_nested_committed = 0;
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_streaming = 2;
    ansi_carry_word_charge(impl, charged);
    return 0;
}

/* A separator can be pending or part of the charged word. Inspect
 * the lexical tail even when the word buffer has filled. */
static int ansi_nested_opener_context(mdf_impl *impl)
{
    unsigned long prev;

    if (!impl->inline_emph_nested_count ||
        (impl->inline_emph_nested_close_count && !impl->ansi_emph_marker_pending)) return ANSI_EMPH_LEFT_TEXT;
    if (!ansi_emphasis_has_content(impl))
        return impl->ansi_pending_space && !impl->word.emitted ? ANSI_EMPH_LEFT_SPACE : ANSI_EMPH_LEFT_TEXT;
    prev = ansi_emphasis_previous_codepoint(impl);
    if (mdf_unicode_is_whitespace(prev)) return ANSI_EMPH_LEFT_SPACE;
    return ansi_emphasis_opening_punctuation(impl, prev) ? ANSI_EMPH_LEFT_PUNCT : ANSI_EMPH_LEFT_TEXT;
}

static int ansi_nested_identifier_candidate(const mdf_impl *impl)
{
    return impl->inline_emph_delim == '_' && impl->inline_emph_nested_delim == '*' &&
           impl->inline_emph_nested_count > 0;
}

/* A pair inside single emphasis can open strong text. For the first
 * word the second marker already commits its prefix. In later words
 * the pair may still be a surplus closer (*hello world**), so leave
 * that run for the next code point or boundary. */
static int ansi_resolve_matching_marker(mdf_impl *impl, mdf_sink *sink, unsigned long next)
{
    unsigned char marker;

    marker = impl->inline_emph_delim;
    impl->ansi_emph_marker_pending = 0;
    /* On later words the first pair is still in the same identifier.
     * On the first word the prefix is already committed and the pair is
     * an attached opener until its own word boundary settles it. */
    if (marker == '_' && impl->inline_emph_count == 1 && !impl->inline_emph_nested_count &&
        impl->ansi_emph_left == ANSI_EMPH_LEFT_ALNUM && inline_identifier_char(next) &&
        impl->inline_emph_close_count) {
        impl->inline_emph_close_count = 0;
        ansi_clear_nested_emphasis(impl);
        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, marker) != 0) return -1;
        return ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, marker);
    }
    /* An underscore inside *foo_bar* is identifier text even when the
     * enclosing style uses underscores. Only abandon the inner span
     * once the right neighbour rules out that identifier. */
    if (ansi_nested_identifier_candidate(impl)) {
        if (inline_identifier_char(next) || next == '*' ||
            impl->inline_emph_close_count >= impl->inline_emph_count) {
            if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
            return ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, marker);
        }
        if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
        if (impl->inline_emph_nested_delim == marker)
            return ansi_inline_emit_streamed_emphasis_char(impl, sink, marker);
        if (ansi_inline_handle_streamed_emphasis_delim(impl, sink, 0) != 0) return -1;
        if (!impl->ansi_emph_marker_pending) return 0;
        impl->ansi_emph_marker_pending = 0;
    }
    /* A nonbreaking space belongs to the layout word, but a delimiter
     * following it cannot close emphasis. Keep operators surrounded by
     * spaces literal. A second marker already settles the prefix, even
     * on later words, and the nested style carries its byte charge. */
    if (impl->ansi_emph_left == ANSI_EMPH_LEFT_SPACE) {
        if (mdf_unicode_is_whitespace(next)) {
            if (impl->inline_emph_nested_delim) return ansi_inline_flush_unmatched_nested_emphasis(impl, sink);
            return ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, marker);
        }
        if (impl->inline_emph_nested_delim) return 0;
        if (ansi_begin_nested_style(impl, sink, marker) != 0) return -1;
        if (next == marker) impl->ansi_emph_marker_pending = marker;
        return 0;
    }
    if (!impl->inline_emph_close_count && !impl->inline_emph_nested_delim) {
        if (next != marker) {
            /* Between punctuation and a word the marker can only open
             * emphasis, as in _Note:_important_, please_. A space or
             * punctuation on the right still permits the outer closer. */
            if (impl->ansi_emph_left == ANSI_EMPH_LEFT_PUNCT && !inline_emphasis_boundary(next))
                return ansi_begin_nested_style(impl, sink, marker);
            return ansi_inline_close_streamed_emphasis(impl, sink);
        }
        if (impl->inline_emph_streaming >= 2) impl->inline_emph_close_count = 1;
        else if (ansi_begin_nested_style(impl, sink, marker) != 0) return -1;
        impl->ansi_emph_marker_pending = marker;
        return 0;
    }
    /* A third marker extends the nested opener in *Use:***both*** now*
     * but starts an adjacent strong span in *one***two**. In later
     * words the pair was held as a possible surplus closer until now. */
    if (next == marker && impl->ansi_emph_left == ANSI_EMPH_LEFT_PUNCT) {
        if (impl->inline_emph_close_count) {
            impl->inline_emph_close_count = 0;
            if (ansi_begin_nested_style(impl, sink, marker) != 0) return -1;
            impl->inline_emph_nested_close_count = 2;
        }
        return 0;
    }
    /* A complete pair after punctuation can still open a nested
     * span. In __Note:__important__, the letter rules out a closer. */
    if (impl->inline_emph_count == 2 && impl->ansi_emph_left == ANSI_EMPH_LEFT_PUNCT &&
        ansi_emphasis_has_content(impl) && !inline_emphasis_boundary(next))
        return ansi_start_nested_run(impl, sink);
    /* A pair between a letter and punctuation can't open strong text
     * (_word__”). After punctuation it can (*Use:**(bold)** now*). */
    if (impl->inline_emph_count == 1 && next != marker && !mdf_unicode_is_whitespace(next) &&
        (impl->ansi_emph_left == ANSI_EMPH_LEFT_PUNCT || !inline_emphasis_punctuation(next))) return 0;
    if (impl->inline_emph_close_count) {
        if (next != marker && (impl->inline_emph_count != 1 || mdf_unicode_is_whitespace(next)))
            return ansi_inline_close_streamed_emphasis(impl, sink);
        /* Settle a later word before the adjacent style or literal
         * surplus marker, keeping the same charge as on the first word. */
        if (ansi_emit_emphasis_segment(impl, sink) != 0) return -1;
    }
    if (next == '[' && impl->inline_emph_count == 1) {
        /* In *one**[two](url)* both adjacent spans use the same style.
         * Let the link parser inherit it without a synthetic reset. */
        impl->inline_emph_close_count = 0;
        ansi_clear_nested_emphasis(impl);
        return 0;
    }
    if (ansi_inline_close_streamed_emphasis(impl, sink) != 0) return -1;
    if (next != marker) return ansi_write_visible_char(impl, sink, marker);
    ansi_begin_inline_emphasis(impl, marker);
    return 0;
}

/* Neither an identifier suffix nor an attached inner closer can be
 * decided by a token cut. Escaped markers bypass this decision entirely. */
static int ansi_resolve_emph_marker(mdf_impl *impl, mdf_sink *sink, unsigned long next)
{
    char marker;
    int left;

    marker = impl->ansi_emph_marker_pending;
    if (impl->ansi_emph_following_stars) {
        size_t stars;
        int closes;

        /* After punctuation a star followed by a letter can only open.
         * In _2*3_*ok* the first star is literal. In _a *b_* c_ the
         * second star closes the inner span and the underscore is text. */
        stars = impl->ansi_emph_following_stars;
        impl->ansi_emph_following_stars = 0;
        closes = stars >= (size_t)impl->inline_emph_nested_count && inline_emphasis_boundary(next);
        if (closes) {
            if (ansi_resolve_matching_marker(impl, sink, '*') != 0) return -1;
        } else {
            impl->ansi_emph_marker_pending = 0;
            impl->inline_emph_close_count = 0;
            if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0 ||
                ansi_resume_outer_style(impl, NULL) != 0 ||
                ansi_emit_emphasis_segment(impl, sink) != 0 ||
                ansi_inline_close_streamed_emphasis(impl, sink) != 0) return -1;
        }
        return ansi_process_text(impl, sink, "***", stars, 0);
    }
    /* An attached strong span can also be the middle of an identifier.
     * Only its uncommitted first word can still include the two pairs.
     * A separator confirms the inner style in _word__界__ hi_. */
    if (marker == '_' && ansi_attached_identifier_pair(impl) && impl->inline_emph_nested_close_count == 1) {
        impl->ansi_emph_marker_pending = 0;
        if (!inline_identifier_char(next)) return ansi_close_nested_emphasis(impl, sink, 1);
        impl->inline_emph_nested_close_count++;
        return ansi_restore_identifier_pair(impl, sink);
    }
    if (marker == '_' && impl->inline_emph_nested_delim == '_' &&
        impl->inline_emph_nested_count == 1 && impl->inline_emph_nested_close_count == 1) {
        /* Both underscores are identifier bytes, or the first closes
         * italics and the parent gets the second (e.g. _world___). */
        impl->ansi_emph_marker_pending = 0;
        if (inline_identifier_char(next))
            return ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, marker);
        /* With a different parent delimiter the existing surplus-run
         * rule consumes both underscores in *foo _bar__ baz*. */
        if ((impl->inline_emph_parent_count ? impl->inline_emph_parent_delim : impl->inline_emph_delim) != marker)
            return ansi_close_nested_emphasis(impl, sink, 1);
        if (ansi_close_nested_emphasis(impl, sink, 0) != 0) return -1;
        if (impl->inline_emph_nested_delim == marker)
            return ansi_inline_emit_streamed_emphasis_char(impl, sink, marker);
        return ansi_inline_handle_streamed_emphasis_delim(impl, sink, 0);
    }
    left = ansi_nested_opener_context(impl);
    if (left != ANSI_EMPH_LEFT_TEXT) {
        impl->ansi_emph_marker_pending = 0;
        /* In **Use *open(* to start** the space rules out an opener.
         * Only a full matching run can close the active span here. */
        if (left == ANSI_EMPH_LEFT_PUNCT && marker == impl->inline_emph_nested_delim) {
            int run;

            run = ++impl->inline_emph_nested_close_count;
            if (mdf_unicode_is_whitespace(next) && run == impl->inline_emph_nested_count)
                return ansi_close_nested_emphasis(impl, sink, 0);
            if (impl->inline_emph_parent_count || mdf_unicode_is_whitespace(next))
                return ansi_flush_nested_markers(impl, sink);
            impl->inline_emph_nested_close_count = 0;
            if (ansi_begin_nested_style(impl, sink, marker) != 0) return -1;
            impl->inline_emph_nested_close_count = run;
            return 0;
        }
        /* Between a bracket and another boundary, a lone outer marker
         * can still close the span. Recover the inner opener first. */
        if (left == ANSI_EMPH_LEFT_PUNCT && marker == impl->inline_emph_delim &&
            marker != impl->inline_emph_nested_delim &&
            next != (unsigned char)marker && inline_emphasis_boundary(next) &&
            !mdf_unicode_is_opening_punctuation(next)) {
            if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
            return ansi_inline_handle_streamed_emphasis_delim(impl, sink, 0);
        }
        if (mdf_unicode_is_whitespace(next))
            return ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, marker);
        return ansi_begin_nested_style(impl, sink, marker);
    }
    if (marker == impl->inline_emph_delim) return ansi_resolve_matching_marker(impl, sink, next);
    if (impl->inline_emph_nested_delim && next == (unsigned char)impl->inline_emph_delim) return 0;
    impl->ansi_emph_marker_pending = 0;
    if (next == (unsigned char)impl->inline_emph_delim) return ansi_begin_nested_style(impl, sink, marker);
    impl->ansi_literal_underscore_run = next == '_';
    return ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, marker);
}

static int ansi_activate_nested_style(mdf_impl *impl, int count)
{
    const char *style;
    char buf[160];

    impl->inline_emph_nested_count = count;
    impl->inline_emph_nested_close_count = 0;
    impl->inline_emph_nested_committed = 0;
    if (!MDF_ANSI_STYLED(impl)) return 0;
    style = ansi_inline_emphasis_prefix(impl, 0, buf, sizeof(buf));
    if (impl->heading_open) {
        style = ansi_store_owned_inline_style(impl, style);
        if (style == NULL) return -1;
    }
    impl->ansi_pending_inline_style = style;
    impl->ansi_active_inline_style = NULL;
    impl->ansi_pending_style_reset = 1;
    return 0;
}

static int ansi_resolve_nested_opener(mdf_impl *impl, mdf_sink *sink, unsigned long next)
{
    if (mdf_unicode_is_whitespace(next)) return ansi_inline_flush_unmatched_nested_emphasis(impl, sink);
    impl->ansi_prev_char = 0;
    return ansi_activate_nested_style(impl, impl->inline_emph_nested_close_count);
}

static int ansi_start_nested_run(mdf_impl *impl, mdf_sink *sink)
{
    int run;

    run = impl->inline_emph_close_count;
    if (ansi_begin_nested_style(impl, sink, impl->inline_emph_delim) != 0) return -1;
    impl->inline_emph_close_count = 0;
    return ansi_activate_nested_style(impl, run);
}

/* In **Use _** here the underscore has no payload. A space confirms
 * the enclosing closer, while a letter in **Use _**wow**_ end**
 * starts the innermost span. Keep only the two run lengths until then. */
static int ansi_resolve_empty_nested_run(mdf_impl *impl, mdf_sink *sink, int boundary)
{
    int run;
    int parent;
    char marker;

    run = impl->inline_emph_close_count;
    parent = impl->inline_emph_parent_count;
    marker = parent ? impl->inline_emph_parent_delim : impl->inline_emph_delim;
    if (!boundary && !parent) {
        impl->ansi_prev_char = 0;
        if (ansi_activate_nested_style(impl, impl->inline_emph_nested_close_count) != 0) return -1;
        return ansi_start_nested_run(impl, sink);
    }
    impl->inline_emph_close_count = 0;
    if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
    if (run == (parent ? parent : impl->inline_emph_count))
        return parent ? ansi_close_nested_emphasis(impl, sink, 0) : ansi_inline_close_streamed_emphasis(impl, sink);
    while (run-- > 0)
        if (ansi_write_visible_char(impl, sink, marker) != 0) return -1;
    return 0;
}

/* Ambiguous markers need one complete character of lookahead. Settle
 * the run before delivering those bytes in its style. */
static int ansi_finish_emph_utf8(mdf_impl *impl, mdf_sink *sink)
{
    size_t len;
    unsigned long cp;

    len = impl->ansi_emph_utf8_len;
    impl->ansi_emph_utf8_len = 0;
    if (utf8_decode_codepoint(impl->ansi_emph_utf8, len, &cp) != len) cp = 0xfffd;
    if (ansi_empty_attached_emphasis(impl)) {
        if (!mdf_unicode_is_whitespace(cp)) return ansi_restore_emphasis_text(impl, sink, impl->ansi_emph_utf8, len);
        if (ansi_recover_inline_literal(impl, sink) != 0) return -1;
        return ansi_write_visible(impl, sink, impl->ansi_emph_utf8, len);
    }
    if (impl->inline_emph_close_count && ansi_emphasis_in_url(impl) && ansi_url_closer_count(impl)) {
        int attached;

        /* Quotes and spaces settle the run immediately. A sentence
         * mark needs the same one-character lookahead as an ASCII dot. */
        attached = mdf_unicode_is_whitespace(cp) || cp == 0x85 || cp == 0x2028 || cp == 0x2029 ||
                   ansi_is_quote_codepoint(cp) || cp == 0xbb || cp == 0x203a ||
                   cp == 0x300d || cp == 0x300f || cp == 0x301e || cp == 0x301f || cp == 0xff63;
        if (!attached && !impl->inline_url_punct_len && cp != 0xfffd &&
            inline_emphasis_punctuation(cp) && !mdf_unicode_is_opening_punctuation(cp)) {
            memcpy(impl->inline_url_punct, impl->ansi_emph_utf8, len);
            impl->inline_url_punct_len = (unsigned char)len;
            return 0;
        }
        if (ansi_resolve_url_delimiter(impl, sink, attached ? ANSI_URL_ATTACHED_SUFFIX : ANSI_URL_CONTINUES) != 0)
            return -1;
        return ansi_process_text(impl, sink, impl->ansi_emph_utf8, len, 0);
    }
    if (impl->ansi_emph_marker_pending) {
        if (ansi_resolve_emph_marker(impl, sink, cp) != 0) return -1;
    } else if (impl->inline_emph_nested_close_count > 0) {
        if (ansi_resolve_nested_run(impl, sink, cp) != 0) return -1;
    } else if (impl->inline_emph_close_count == 1 && impl->inline_emph_delim == '_' &&
               inline_identifier_char(cp) && inline_identifier_char(ansi_emphasis_previous_codepoint(impl))) {
        impl->inline_emph_close_count = 0;
        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, '_') != 0) return -1;
    } else if (inline_emphasis_boundary(cp)) {
        if (ansi_resolve_triple_run(impl, sink, cp) != 0) return -1;
    } else if (ansi_start_nested_run(impl, sink) != 0) return -1;
    /* A single marker may just have become an opener. Use the same
     * decoded neighbour for it and for a longer pending run. */
    if (impl->inline_mode == 5 && impl->inline_emph_streaming == 2 &&
        !impl->inline_emph_nested_count && impl->inline_emph_nested_close_count > 0 &&
        ansi_resolve_nested_opener(impl, sink, cp) != 0) return -1;
    return ansi_process_text(impl, sink, impl->ansi_emph_utf8, len, 0);
}

int ansi_inline_emit_streamed_emphasis_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (impl->inline_emph_nested_delim != 0 && impl->inline_emph_nested_count > 0) {
        if (c == ' ' || c == '\t' || c == '\n') {
            if (ansi_attached_identifier_pair(impl) && ansi_restore_identifier_pair(impl, sink) != 0) return -1;
            /* Commit only this word. Once it reaches the sink, unmatched
             * nested openers cannot be reinserted before earlier content. */
            if (ansi_emphasis_has_content(impl)) ansi_commit_nested_content(impl);
            if (ansi_handle_visible_space(impl, sink) != 0) return -1;
            impl->ansi_prev_char = ' ';
            return 0;
        }
        if (c == impl->inline_emph_nested_delim &&
            !impl->word.escaped_tail &&
            impl->word.len > 0 &&
            ((char)mdf_word_byte(impl, &impl->word, impl->word.len - 1)) == '\\' &&
            impl->inline_emph_nested_close_count == 0) {
            if (mdf_word_shrink(impl, &impl->word, impl->word.len - 1) != 0) return -1;
            return ansi_write_visible_char(impl, sink, c);
        }
        if (c == impl->inline_emph_nested_delim &&
            impl->word.len == 0 &&
            impl->ansi_prev_char == 0 &&
            impl->inline_emph_nested_close_count == 0 &&
            impl->inline_emph_nested_count < 3) {
            impl->inline_emph_nested_count++;
            if (MDF_ANSI_STYLED(impl)) {
                const char *nested_style;
                char nested_style_buf[160];

                nested_style = ansi_inline_emphasis_prefix(impl,
                                                           0,
                                                           nested_style_buf,
                                                           sizeof(nested_style_buf));
                if (impl->heading_open) {
                    nested_style = ansi_store_owned_inline_style(impl, nested_style);
                    if (nested_style == NULL) return -1;
                }
                impl->ansi_pending_inline_style = nested_style;
                impl->ansi_active_inline_style = NULL;
                impl->ansi_pending_style_reset = 1;
            }
            return 0;
        }
        if (c == '_' &&
            c == impl->inline_emph_nested_delim &&
            impl->inline_emph_nested_close_count == 0 &&
            (impl->word.len > 0 || impl->ansi_prev_char != 0)) {
            impl->inline_emph_nested_close_count++;
            return 0;
        }
        if (c == impl->inline_emph_nested_delim) {
            impl->inline_emph_nested_close_count++;
            if (impl->inline_emph_nested_close_count >= impl->inline_emph_nested_count)
                return ansi_close_nested_emphasis(impl, sink, 1);
            return 0;
        }
        if (ansi_flush_nested_markers(impl, sink) != 0) return -1;
    }
    if (impl->inline_emph_skip_spaces) {
        if (c == ' ') {
            return 0;
        }
        impl->inline_emph_skip_spaces = 0;
    }
    if (impl->inline_emph_streaming < 2) {
        if (c == ' ') {
            if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) != 0) return -1;
            return ansi_handle_visible_space(impl, sink);
        }
        if ((c == '*' || c == '_') &&
            c != impl->inline_emph_delim &&
            impl->inline_emph_count <= 3 &&
            !(impl->inline_emph_count == 2 &&
              impl->inline_emph_nested_delim == c &&
              impl->inline_emph_nested_count == 0)) {
            if (impl->emph_word.len > 0 && !impl->emph_word.escaped_tail &&
                ((char)mdf_word_byte(impl, &impl->emph_word, impl->emph_word.len - 1)) == '\\') {
                if (mdf_word_shrink(impl, &impl->emph_word, impl->emph_word.len - 1) != 0) return -1;
                if (ansi_inline_append(impl, &impl->emph_word.data, &impl->emph_word.len, &impl->emph_word.cap, &c, 1) != 0) {
                    return -1;
                }
                impl->inline_emph_streaming = 1;
                return 0;
            }
            /* Whitespace rejects this opener through the pending marker
             * state, whether it arrives in this TEXT token or the next. */
            return ansi_begin_nested_style(impl, sink, c);
        }
        if (ansi_inline_append(impl, &impl->emph_word.data, &impl->emph_word.len, &impl->emph_word.cap, &c, 1) != 0) {
            return -1;
        }
        impl->inline_emph_streaming = 1;
        return 0;
    }
    if (c == impl->inline_emph_delim &&
        impl->inline_emph_count > 1 &&
        impl->inline_emph_close_count > 0 &&
        impl->inline_emph_close_count < impl->inline_emph_count &&
        impl->word.len > (size_t)impl->inline_emph_close_count &&
        ((char)mdf_word_byte(impl, &impl->word, 0)) == c) {
        int opener_count;
        const char *nested_style;
        char nested_style_buf[160];

        opener_count = impl->inline_emph_close_count;
        if (mdf_word_erase(impl, &impl->word, 0, (size_t)opener_count) != 0) return -1;
        impl->inline_emph_close_count = 0;
        impl->inline_emph_nested_delim = c;
        impl->inline_emph_nested_count = opener_count;
        impl->inline_emph_nested_close_count = 0;
        impl->inline_emph_nested_committed = 0;
        if (MDF_ANSI_STYLED(impl)) {
            nested_style = ansi_inline_emphasis_prefix(impl,
                                                       0,
                                                       nested_style_buf,
                                                       sizeof(nested_style_buf));
            if (impl->heading_open) {
                nested_style = ansi_store_owned_inline_style(impl, nested_style);
                if (nested_style == NULL) return -1;
            }
            impl->ansi_pending_inline_style = nested_style;
            impl->ansi_active_inline_style = NULL;
            impl->ansi_pending_style_reset = 1;
        }
        return ansi_inline_emit_streamed_emphasis_char(impl, sink, c);
    }
    if ((c == '*' || c == '_') &&
        c != impl->inline_emph_delim &&
        impl->inline_emph_count <= 3 &&
        !(impl->inline_emph_count == 2 &&
          impl->inline_emph_nested_delim == c &&
          impl->inline_emph_nested_count == 0)) {
        if (ansi_inline_pop_pending_word_backslash(impl)) {
            return ansi_write_visible_char(impl, sink, c);
        }
        return ansi_begin_nested_style(impl, sink, c);
    }
    return ansi_write_visible_char(impl, sink, c);
}

static int ansi_inline_emit_streamed_emphasis_literal_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (impl->inline_emph_nested_delim != 0 && impl->inline_emph_nested_count > 0) {
        if (ansi_flush_nested_markers(impl, sink) != 0) return -1;
        return ansi_write_visible_char(impl, sink, c);
    }
    if (impl->inline_emph_skip_spaces) {
        impl->inline_emph_skip_spaces = 0;
    }
    if (impl->inline_emph_streaming < 2) {
        if (ansi_inline_append(impl, &impl->emph_word.data, &impl->emph_word.len, &impl->emph_word.cap, &c, 1) != 0) {
            return -1;
        }
        impl->inline_emph_streaming = 1;
        return 0;
    }
    return ansi_write_visible_char(impl, sink, c);
}

static int ansi_inline_flush_streamed_emphasis_closers(mdf_impl *impl, mdf_sink *sink)
{
    while (impl->inline_emph_close_count > 0) {
        if (ansi_inline_emit_streamed_emphasis_char(impl, sink, impl->inline_emph_delim) != 0) {
            return -1;
        }
        impl->inline_emph_close_count--;
    }
    return 0;
}

static int ansi_inline_close_streamed_emphasis(mdf_impl *impl, mdf_sink *sink)
{
    const char *prefix;
    int single_word;

    prefix = ansi_inline_emphasis_prefix(impl, 1, NULL, 0);
    single_word = impl->inline_emph_streaming < 2;
    if (single_word && (impl->emph_word.len > 0 || impl->emph_word.truncated)) {
        impl->inline_mode = 0;
        impl->inline_emph_pending = 1;
        impl->ansi_pending_attached_style = prefix;
        return 0;
    }
    if (!single_word && impl->word.len > 0) {
        if (impl->inline_emph_nested_delim != 0 && !impl->word.truncated &&
            ansi_word_previous(&impl->word) == impl->inline_emph_nested_delim) {
            if (mdf_word_shrink(impl, &impl->word, impl->word.len - 1) != 0) return -1;
        }
        impl->inline_mode = 0;
        mdf_word_clear(&impl->emph_word);
        impl->inline_emph_count = 0;
        impl->inline_emph_close_count = 0;
        impl->inline_emph_pending = 0;
        impl->inline_emph_after_word = 0;
        impl->inline_emph_streaming = 0;
        ansi_clear_nested_emphasis(impl);
        impl->ansi_pending_attached_style = NULL;
        impl->ansi_pending_style_reset_after_word = 0;
        impl->ansi_pending_final_emph_style = prefix;
        impl->ansi_pending_final_emph_suffix = 0;
        impl->ansi_pending_final_emph_word_suffix = impl->inline_emph_parenthesized;
        impl->ansi_pending_final_emph_base_len = 0;
        impl->inline_emph_parenthesized = 0;
        return 0;
    }
    /* Nested segments can have spent the whole budget before this
     * closer. An empty payload does not authorize another word. */
    if (!impl->word.emitted && ansi_inline_emit_streamed_emphasis_word(impl, sink, 1) != 0) return -1;
    if (MDF_ANSI_STYLED(impl)) {
        impl->ansi_pending_style_reset = 1;
        if (single_word) {
            impl->ansi_pending_attached_style = prefix;
        }
    }
    impl->ansi_active_inline_style = NULL;
    impl->ansi_pending_inline_style = NULL;
    if (impl->heading_open) {
        impl->heading_style_suspended = 1;
    }
    ansi_inline_clear_emphasis_state(impl);
    return 0;
}

/* Save the lexical context before a second marker can emit the prefix.
 * Attached spans (a*b**c*) keep their adjacent-span rule. */
static int ansi_emphasis_needs_lookahead(mdf_impl *impl, int after_item)
{
    unsigned long prev;

    if (!impl->inline_emph_streaming || impl->inline_emph_after_word || impl->inline_emph_nested_delim ||
        impl->inline_emph_close_count) return 0;
    if (after_item) return impl->inline_emph_count == 1;
    /* A separator outlives the word it committed. In *2 * 3* the
     * second space settles the marker even with empty word storage. */
    if (!ansi_emphasis_has_content(impl) && !impl->ansi_pending_space) return 0;
    impl->ansi_emph_left = ANSI_EMPH_LEFT_TEXT;
    if (ansi_emphasis_payload(impl)->entity_state != MDF_WORD_ENTITY_END) {
        prev = ansi_emphasis_previous_codepoint(impl);
        if (mdf_unicode_is_whitespace(prev)) impl->ansi_emph_left = ANSI_EMPH_LEFT_SPACE;
        else if (impl->inline_emph_count == 1 && impl->inline_emph_delim == '_' &&
                 inline_identifier_char(prev))
            impl->ansi_emph_left = ANSI_EMPH_LEFT_ALNUM;
        else if (impl->inline_emph_count == 1 && !ansi_emphasis_payload(impl)->escaped_tail &&
                 inline_emphasis_punctuation(prev))
            impl->ansi_emph_left = ANSI_EMPH_LEFT_PUNCT;
    }
    return impl->inline_emph_count == 1 || impl->ansi_emph_left == ANSI_EMPH_LEFT_SPACE;
}

/* The left context is unchanged until the run resolves. Use it both
 * when the run reaches the enclosing length and when its payload starts.
 * The lexical tail survives truncation and includes Unicode brackets. */
static int ansi_emphasis_run_after_opener(mdf_impl *impl)
{
    if (!ansi_emphasis_has_content(impl))
        return impl->inline_emph_streaming >= 2 && impl->ansi_pending_space;
    return ansi_emphasis_opening_punctuation(impl, ansi_emphasis_previous_codepoint(impl));
}

static int ansi_inline_handle_streamed_emphasis_delim(mdf_impl *impl, mdf_sink *sink, int after_item)
{
    if (impl->inline_emph_close_count < 0) {
        impl->inline_emph_close_count = 0;
    }
    if (!impl->inline_emph_streaming &&
        impl->emph_word.len == 0 &&
        impl->inline_emph_close_count == 0 &&
        impl->inline_emph_count < 3) {
        impl->inline_emph_count++;
    } else if (ansi_emphasis_needs_lookahead(impl, after_item)) {
        impl->ansi_emph_marker_pending = impl->inline_emph_delim;
    } else {
        impl->inline_emph_close_count++;
        /* In *Check (**this** point)* the first star after '(' can
         * still start a nested run. Let the next byte settle the run
         * before closing the outer style. */
        if (impl->inline_emph_close_count == impl->inline_emph_count &&
            !ansi_emphasis_run_after_opener(impl)) {
            /* In **Note:***important*** text** one more marker commits
             * Note: but leaves the run open for a fourth marker. A
             * non-marker settles the pair by its right context. */
            if (impl->inline_emph_count == 2 && !impl->inline_emph_nested_delim &&
                !ansi_emphasis_payload(impl)->escaped_tail &&
                inline_emphasis_punctuation(ansi_emphasis_previous_codepoint(impl))) {
                impl->ansi_emph_left = ANSI_EMPH_LEFT_PUNCT;
                impl->ansi_emph_marker_pending = impl->inline_emph_delim;
                return 0;
            }
            if (ansi_inline_close_streamed_emphasis(impl, sink) != 0) return -1;
        }
    }
    return 0;
}

static const char *ansi_inline_nested_emphasis_style(mdf_impl *impl, int nested_count, char *buf, size_t buf_cap)
{
    int styles;
    const char *style;

    /* A repeated single or double style is suspended. Preserve the
     * other style, as in the bold c of *a **b _c_ d** e*. A triple
     * run explicitly selects both styles. */
    styles = impl->inline_emph_count ^ impl->inline_emph_parent_count ^ nested_count;
    if (impl->inline_emph_count >= 3 || impl->inline_emph_parent_count >= 3 || nested_count >= 3)
        styles = 3;
    if (!styles) return impl->heading_open ? ansi_heading_style(impl, impl->heading_level) : "";
    if (styles == 3) {
        style = mdf_theme_emphasis_strong(impl);
    } else if (styles == 2) {
        style = mdf_theme_strong(impl);
    } else {
        style = mdf_theme_emphasis(impl);
    }
    if (impl->heading_open && buf == NULL) {
        return ansi_heading_inline_suffix(impl, style);
    }
    if (impl->heading_open) {
        return ansi_heading_inline_style(impl, impl->heading_level, style, buf, buf_cap);
    }
    return style;
}

static const struct {
    const char *source;
    const char *visible;
} ansi_entities[] = {
    {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
    {"&nbsp;", " "}, {"&#160;", " "}, {"&#xa0;", " "}, {"&#xA0;", " "}
};

static int ansi_entity_continues(const mdf_impl *impl, char c)
{
    size_t i;
    size_t n;

    n = impl->inline_entity_len;
    for (i = 0; i < sizeof(ansi_entities) / sizeof(ansi_entities[0]); i++) {
        const char *name;

        if (impl->inline_mode == ANSI_INLINE_URL_ENTITY &&
            *ansi_entities[i].visible != ' ' && *ansi_entities[i].visible != '"') continue;
        name = ansi_entities[i].source + 1;
        if (n < strlen(name) && name[n] == c && (!n || !memcmp(name, impl->inline_entity, n))) return 1;
    }
    return 0;
}

static int ansi_inline_emit_entity(mdf_impl *impl, mdf_sink *sink)
{
    const char *decoded;
    size_t i;
    int nbsp_entity;
    int quote_entity;

    decoded = NULL;
    for (i = 0; i < sizeof(ansi_entities) / sizeof(ansi_entities[0]); i++) {
        if (impl->inline_entity_len + 2 == strlen(ansi_entities[i].source) &&
            memcmp(impl->inline_entity, ansi_entities[i].source + 1, impl->inline_entity_len) == 0) {
            decoded = ansi_entities[i].visible;
            break;
        }
    }
    quote_entity = decoded != NULL && *decoded == '"';
    nbsp_entity = decoded != NULL && *decoded == ' ';
    if (impl->inline_mode == ANSI_INLINE_URL_ENTITY) {
        impl->inline_mode = 5;
        if (ansi_resolve_url_delimiter(impl, sink, ANSI_URL_ATTACHED_SUFFIX) != 0) return -1;
    }
    if (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE) {
        impl->ansi_punct_pending = ANSI_PUNCT_NONE;
        if (!nbsp_entity && !quote_entity && ansi_flush_word(impl, sink) != 0) return -1;
    }
    if (nbsp_entity && impl->format == MDF_FORMAT_HTML) {
        impl->inline_html_nbsp_pending = 1;
        impl->inline_html_nbsp_prev_digit = ascii_is_digit_char(impl->ansi_prev_char);
    } else if (nbsp_entity) {
        if (ansi_write_visible_nbsp(impl, sink) != 0) return -1;
    } else if (decoded != NULL) {
        if (ansi_write_visible_cstr(impl, sink, decoded) != 0) return -1;
    } else {
        if (ansi_write_visible_cstr(impl, sink, "&") != 0) return -1;
        if (impl->inline_entity_len > 0 && ansi_write_visible(impl, sink, impl->inline_entity, impl->inline_entity_len) != 0) return -1;
        if (ansi_write_visible_cstr(impl, sink, ";") != 0) return -1;
    }
    if (impl->inline_mode == 6) impl->inline_mode = 0;
    if (!impl->inline_html_nbsp_pending) {
        impl->inline_entity_len = 0;
    }
    return 0;
}

static int autolink_likely(const char *s, size_t len)
{
    size_t i;
    int has_at;
    int has_dot_after_at;

    if (len == 0) {
        return 0;
    }
    for (i = 0; i + 2 < len; i++) {
        if (s[i] == ':' && s[i + 1] == '/' && s[i + 2] == '/') {
            return 1;
        }
    }
    has_at = 0;
    has_dot_after_at = 0;
    for (i = 0; i < len; i++) {
        if (s[i] == '@') {
            has_at = 1;
        } else if (has_at && s[i] == '.') {
            has_dot_after_at = 1;
        }
    }
    return has_at && has_dot_after_at;
}

static int autolink_is_email(const char *s, size_t len)
{
    size_t i;
    int has_at;
    int has_dot_after_at;

    has_at = 0;
    has_dot_after_at = 0;
    for (i = 0; i < len; i++) {
        if (s[i] == ':' && i + 2 < len && s[i + 1] == '/' && s[i + 2] == '/') {
            return 0;
        }
        if (s[i] == '@') {
            has_at = 1;
        } else if (has_at && s[i] == '.') {
            has_dot_after_at = 1;
        }
    }
    return has_at && has_dot_after_at;
}

static int ansi_inline_emit_autolink(mdf_impl *impl, mdf_sink *sink)
{
    int emphasis;

    emphasis = impl->inline_mode == 13;
    if (autolink_likely(impl->inline_url, impl->inline_url_len)) {
        if (ansi_emit_autolink_text(impl, sink, impl->inline_url, impl->inline_url_len, emphasis) != 0) return -1;
        if (emphasis) ansi_note_emphasis_item(impl, ANSI_EMPH_LEFT_TEXT);
    } else if (emphasis) {
        size_t i;

        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, '<') != 0) return -1;
        for (i = 0; i < impl->inline_url_len; i++) {
            if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, impl->inline_url[i]) != 0) return -1;
        }
        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, '>') != 0) return -1;
    } else {
        if (ansi_write_visible_cstr(impl, sink, "<") != 0) return -1;
        if (impl->inline_url_len > 0 && ansi_write_visible(impl, sink, impl->inline_url, impl->inline_url_len) != 0) return -1;
        if (ansi_write_visible_cstr(impl, sink, ">") != 0) return -1;
    }
    impl->inline_mode = emphasis ? 5 : 0;
    impl->inline_url_len = 0;
    return 0;
}

static int ansi_handle_pending_wrapped_link_punct(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (!impl->pending_wrapped_link_punct_valid ||
        c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        return 0;
    }
    if (ansi_flush_pending_wrapped_link_punct(impl, sink) != 0) return -1;
    return 0;
}

static int ansi_handle_pending_wrapped_link_fallback_char(mdf_impl *impl, mdf_sink *sink, char c, int *consumed)
{
    *consumed = 0;
    if (!impl->pending_wrapped_link_fallback) {
        return 0;
    }
    if (ansi_flush_pending_wrapped_link_fallback(impl, sink) != 0) return -1;
    if (c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?') {
        ansi_set_pending_wrapped_link_punct(impl, c);
        *consumed = 1;
    }
    return 0;
}

static int ansi_char_attaches_to_pending_code(char c)
{
    return ansi_attached_punct_char(c);
}

static void ansi_begin_inline_link_text(mdf_impl *impl, int outer_paren_pending)
{
    impl->inline_outer_paren_pending = outer_paren_pending;
    impl->inline_mode = 1;
    impl->inline_text_len = 0;
    impl->inline_url_len = 0;
}

static void ansi_begin_inline_code_open(mdf_impl *impl)
{
    impl->inline_mode = 8;
    impl->inline_code_len = 0;
    impl->inline_code_delim_len = 1;
    impl->inline_code_pending_ticks = 0;
}

static int ansi_finish_inline_code(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_inline_emit_code(impl, sink) != 0) return -1;
    if (impl->inline_emph_streaming != ANSI_EMPH_IN_CODE) return 0;
    /* A movable code span and its separator still depend on the next
     * character. All other code commits at the closing backtick. */
    if (!impl->ansi_pending_emit_leading_space && ansi_flush_pending_code_emit(impl, sink) != 0) return -1;
    impl->inline_mode = 5;
    ansi_note_emphasis_item(impl, ANSI_EMPH_LEFT_TEXT);
    return ansi_resume_outer_style(impl, NULL);
}

static void ansi_begin_inline_emphasis(mdf_impl *impl, char delim)
{
    /* Keep an attached span with its punctuation. If the next space
     * rejects the opener, What?_ and What?* both emit literally there.
     * Neither marker may swallow the space or style the following word. */
    if (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE) impl->ansi_punct_pending = ANSI_PUNCT_NONE;
    impl->inline_mode = 5;
    impl->inline_emph_delim = delim;
    /* HTML can already have emitted the punctuation at a text-token
     * boundary. Preserve lexical attachment without charging its bytes
     * to a new styled word. */
    impl->ansi_emph_left = !impl->ansi_pending_space && ansi_word_punctuation(impl->ansi_prev_char) ?
                           ANSI_EMPH_LEFT_PUNCT : ANSI_EMPH_LEFT_TEXT;
    impl->inline_emph_count = 1;
    impl->inline_emph_close_count = 0;
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_after_word = impl->word.len > 0 || impl->word.emitted > 0;
    impl->inline_emph_parenthesized = 0;
    impl->inline_emph_streaming = 0;
    ansi_clear_nested_emphasis(impl);
}

static void ansi_begin_inline_entity(mdf_impl *impl)
{
    impl->inline_mode = 6;
    impl->inline_entity_len = 0;
}

static void ansi_begin_inline_autolink(mdf_impl *impl)
{
    impl->inline_mode = 7;
    impl->inline_url_len = 0;
}

int ansi_inline_flush_literal_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (ansi_recover_inline_literal(impl, sink) != 0) return -1;
    if (impl->inline_mode == 5) return ansi_restore_emphasis_text(impl, sink, &c, 1);
    return ansi_write_visible_char(impl, sink, c);
}

static int ansi_resolve_sentence_punctuation(mdf_impl *impl, mdf_sink *sink, char c)
{
    const char *prefix;
    int pending;
    unsigned char byte;
    int attached;

    pending = impl->ansi_punct_pending;
    byte = (unsigned char)c;
    prefix = ansi_punct_prefix(pending);
    if (!prefix) {
        if (byte == 0xe2 || byte == 0xc2) {
            impl->ansi_punct_pending = byte;
            return 1;
        }
        attached = ansi_is_quote_char(c) || c == '!' || c == '?';
    } else {
        if (pending == 0xe2 && byte == 0x80) {
            impl->ansi_punct_pending = 0xe280;
            return 1;
        }
        attached = (pending == 0xe280 && byte >= 0x80 && byte <= 0xbf &&
                    ansi_is_quote_codepoint(0x2000u + byte - 0x80u)) ||
                   (pending == 0xc2 && byte == 0xa0);
    }
    impl->ansi_punct_pending = ANSI_PUNCT_NONE;
    if (!attached && ansi_flush_word(impl, sink) != 0) return -1;
    if (prefix != NULL && ansi_write_visible_cstr(impl, sink, prefix) != 0) return -1;
    return 0;
}

static int ansi_handle_plain_visible_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (ansi_is_closing_punct_char(c) && impl->word.len > 0 &&
        ansi_word_ends_sentence(&impl->word) &&
        !ansi_word_in_url(&impl->word)) {
        if (ansi_flush_word(impl, sink) != 0) {
            return -1;
        }
    }
    if (ansi_write_visible_char(impl, sink, c) != 0) {
        return -1;
    }
    if (!ansi_word_punctuation(c)) return 0;
    /* Decide from the address before the punctuation. A slash or dot in
     * the following word must never retroactively join two decisions.
     * Query punctuation stays in a recognized address. With a right
     * margin ansi_source_word_split bounds each row independently. */
    if (ansi_word_in_url(&impl->word)) return 0;
    if (c == '?' || c == '!')
        impl->ansi_punct_pending = ANSI_PUNCT_SENTENCE;
    else if (c == ':' && mdf_word_pending_scheme(&impl->word))
        impl->ansi_punct_pending = ANSI_PUNCT_SCHEME_COLON;
    else
        impl->ansi_punct_pending = ANSI_PUNCT_QUOTE_ASCII;
    return 0;
}

/* A following path byte makes the run and its punctuation literal.
 * The same visible mark can come directly or from a Markdown escape. */
static int ansi_hold_url_punctuation(mdf_impl *impl, char c)
{
    if (impl->inline_url_punct_len || !(ansi_attached_punct_char(c) || ansi_is_closing_punct_char(c))) return 0;
    impl->inline_url_punct[0] = c;
    impl->inline_url_punct_len = 1;
    return 1;
}

static int ansi_process_escaped_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    mdf_word_storage *word;
    int rc;

    if (impl->inline_mode == 1 || impl->inline_mode == 10) {
        /* An undecided URL bracket needs every escape until the closing bracket. */
        if ((impl->inline_url_bracket || ansi_label_keeps_escape(c)) &&
            ansi_inline_append(impl, &impl->inline_text, &impl->inline_text_len,
                               &impl->inline_text_cap, "\\", 1) != 0) return -1;
        return ansi_inline_append(impl, &impl->inline_text, &impl->inline_text_len,
                                  &impl->inline_text_cap, &c, 1);
    }
    if (impl->inline_mode == 5 && impl->inline_emph_close_count && ansi_emphasis_in_url(impl)) {
        if (ansi_hold_url_punctuation(impl, c)) return 0;
        if (ansi_resolve_url_delimiter(impl, sink, ansi_is_quote_char(c) ?
                ANSI_URL_ATTACHED_SUFFIX : ANSI_URL_CONTINUES) != 0) return -1;
    }
    /* Literal bytes still follow any syntax prefix retained before the escape.
     * Use ordinary word flushing so a deferred URI slash keeps its boundary. */
    if (ansi_scheme_pending(impl) && ansi_flush_word(impl, sink) != 0) return -1;
    if (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE &&
        ansi_resolve_sentence_punctuation(impl, sink, c) < 0) return -1;
    if (impl->inline_outer_paren_candidate) {
        if (ansi_write_visible_cstr(impl, sink, "(") != 0) return -1;
        impl->inline_outer_paren_candidate = 0;
    }
    word = &impl->word;
    if (impl->inline_mode == 5) {
        if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
        if (!(impl->inline_emph_nested_delim != 0 && impl->inline_emph_nested_count > 0) &&
            impl->inline_emph_streaming < 2) word = &impl->emph_word;
        rc = ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c);
    } else {
        rc = ansi_write_visible_char(impl, sink, c);
    }
    /* A literal marker before a closer is payload, not punctuation
     * introducing another style. This also applies beyond the cut. */
    if (word->len || word->truncated) word->escaped_tail = c == '\\' || c == '*' || c == '_';
    return rc;
}

static int ansi_resolve_pending_punctuation(mdf_impl *impl, mdf_sink *sink, char c, int literal)
{
    if (impl->ansi_punct_pending == ANSI_PUNCT_NONE) return 0;
    /* Decide before dispatching inline syntax, even when the next byte
     * shares a token with the punctuation. Only :// completes a supported
     * scheme. A quote after https: attaches like any other quoted text. */
    if (impl->ansi_punct_pending == ANSI_PUNCT_QUOTE_ASCII ||
        impl->ansi_punct_pending == ANSI_PUNCT_SCHEME_COLON) {
        if (c == '/' && impl->ansi_punct_pending == ANSI_PUNCT_SCHEME_COLON) {
            impl->ansi_punct_pending = ANSI_PUNCT_SCHEME_SLASH;
            return 1;
        }
        impl->ansi_punct_pending = ANSI_PUNCT_NONE;
        return ansi_is_quote_char(c) ? 0 : ansi_flush_word(impl, sink);
    }
    if (impl->ansi_punct_pending == ANSI_PUNCT_SCHEME_SLASH) {
        impl->ansi_punct_pending = ANSI_PUNCT_NONE;
        /* A lone slash starts the next ordinary word after the colon. */
        if (c != '/' && ansi_flush_word(impl, sink) != 0) return -1;
        if (ansi_write_visible_char(impl, sink, '/') != 0) return -1;
        if (c == '/') return ansi_write_visible_char(impl, sink, c) == 0 ? 1 : -1;
        return 0;
    }
    /* Continuing a sentence mark run does not change the URL decision. */
    if (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE && impl->inline_mode == 0 &&
        !impl->ansi_escape_pending && (c == '?' || c == '!'))
        return ansi_write_visible_char(impl, sink, c) == 0 ? 1 : -1;
    /* A literal byte is already visible, even if it would introduce
     * Markdown syntax. A split quote or NBSP can continue in the next
     * literal fragment without opening that path to unfinished Markdown. */
    if (literal || impl->ansi_punct_pending > ANSI_PUNCT_SENTENCE ||
        (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE && !impl->ansi_escape_pending &&
         impl->inline_mode != 6 && c != '\\' && c != '&' && c != '*' && c != '_')) {
        int consumed;

        consumed = ansi_resolve_sentence_punctuation(impl, sink, c);
        impl->ansi_literal_punct_prefix = literal && consumed > 0;
        return consumed;
    }
    return 0;
}

static int ansi_url_bracket_kind(mdf_impl *impl)
{
    const mdf_word_storage *word;
    size_t prefix;

    word = impl->inline_mode == 5 ? ansi_emphasis_payload(impl) : &impl->word;
    prefix = mdf_word_url_prefix(word->head, word->head_len);
    if (!prefix) return 0;
    /* A bracket directly after // starts the host, even past the word
     * cut. A discarded host byte still makes [label](url) a later link.
     * https:// fills the entire head, so its length alone is ambiguous. */
    if (prefix != 4 && word->head_len == prefix && !word->past_head) return ANSI_URL_HOST;
    return ANSI_URL_TEXT;
}

static int ansi_process_text(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len, int literal_brackets)
{
    size_t i;
    char c;
    int after_item;
    int consumed;
    int literal_underscore;
    int after_punctuation;

    for (i = 0; i < len; i++) {
        c = src[i];
process_inline_input:
        after_item = impl->inline_emph_streaming == ANSI_EMPH_AFTER_ITEM;
        if (after_item) impl->inline_emph_streaming = 2;
        if (after_item && impl->ansi_pending_code_valid) {
            if (ansi_resume_outer_style(impl, NULL) != 0) return -1;
            if (impl->ansi_pending_emit_leading_space && ansi_char_attaches_to_pending_code(c)) {
                if (ansi_emit_pending_code_with_punct(impl, sink, c) != 0) return -1;
                ansi_note_emphasis_item(impl, ANSI_EMPH_LEFT_PUNCT);
                continue;
            }
            if (ansi_flush_pending_code_emit(impl, sink) != 0) return -1;
        }
        /* A punctuation decision can emit the prefix here. Its marker
         * still touches that prefix even after word storage is empty. */
        after_punctuation = impl->ansi_punct_pending == ANSI_PUNCT_QUOTE_ASCII ||
                            impl->ansi_punct_pending == ANSI_PUNCT_SCHEME_COLON;
        consumed = ansi_resolve_pending_punctuation(impl, sink, c, 0);
        if (consumed < 0) return -1;
        if (consumed) continue;
        if (c != '_') impl->ansi_literal_underscore_run = 0;
        if (impl->ansi_escape_pending) {
            impl->ansi_escape_pending = 0;
            if (mdf_markdown_escapable_char(c)) {
                if (ansi_process_escaped_char(impl, sink, c) != 0) return -1;
                continue;
            }
            if (ansi_process_escaped_char(impl, sink, '\\') != 0) return -1;
        }
        if (impl->ansi_link_tail_pending) {
            size_t quote_prefix_len;

            /* A UTF-8 quote can arrive byte by byte. Retain only its undecided
             * prefix in the suffix word, and replay a non-quote as plain text. */
            quote_prefix_len = 0;
            if (impl->word.len > 0 &&
                (unsigned char)((char)mdf_word_byte(impl, &impl->word, impl->word.len - 1)) == 0xe2) {
                quote_prefix_len = 1;
            } else if (impl->word.len > 1 &&
                       (unsigned char)((char)mdf_word_byte(impl, &impl->word, impl->word.len - 2)) == 0xe2 &&
                       (unsigned char)((char)mdf_word_byte(impl, &impl->word, impl->word.len - 1)) == 0x80) {
                quote_prefix_len = 2;
            }
            if (quote_prefix_len > 0) {
                if ((quote_prefix_len == 1 && (unsigned char)c == 0x80) ||
                    (quote_prefix_len == 2 &&
                     ((unsigned char)c == 0x98 || (unsigned char)c == 0x99 ||
                      (unsigned char)c == 0x9c || (unsigned char)c == 0x9d))) {
                    if (ansi_inline_append(impl, &impl->word.data, &impl->word.len,
                                           &impl->word.cap, &c, 1) != 0) return -1;
                    if (after_item) ansi_note_emphasis_item(impl, ANSI_EMPH_LEFT_PUNCT);
                    continue;
                }
                if (mdf_word_shrink(impl, &impl->word, impl->word.len - quote_prefix_len) != 0) return -1;
                if (ansi_flush_link_tail(impl, sink) != 0 ||
                    ansi_write_visible_char(impl, sink, (char)0xe2) != 0 ||
                    (quote_prefix_len == 2 && ansi_write_visible_char(impl, sink, (char)0x80) != 0)) return -1;
            } else {
                if (ansi_char_attaches_to_pending_code(c) || ansi_is_closing_punct_char(c) ||
                    (impl->word.len > 0 && (ansi_is_quote_char(c) || (unsigned char)c == 0xe2) &&
                     (ansi_attached_punct_char(((char)mdf_word_byte(impl, &impl->word, impl->word.len - 1))) ||
                      ansi_is_quote_codepoint(ansi_source_previous_codepoint(impl, mdf_text_word(&impl->word), impl->word.len))))) {
                    if (ansi_inline_append(impl, &impl->word.data, &impl->word.len,
                                           &impl->word.cap, &c, 1) != 0) return -1;
                    if (after_item) ansi_note_emphasis_item(impl, ANSI_EMPH_LEFT_PUNCT);
                    continue;
                }
                if (ansi_flush_link_tail(impl, sink) != 0) return -1;
            }
        }
        if (impl->suppress_list_marker_padding) {
            if (c == ' ' || c == '\t') {
                continue;
            }
            impl->suppress_list_marker_padding = 0;
        }
        if (ansi_handle_pending_wrapped_link_punct(impl, sink, c) != 0) return -1;
        if (impl->inline_html_nbsp_pending) {
            if (ansi_emit_pending_html_nbsp(impl, sink, c) != 0) return -1;
        }
        if (impl->inline_mode == 0 && ansi_pending_link_is(impl, ANSI_LINK_FALLBACK)) {
            if (c == ')' || c == '.') {
                if (ansi_emit_fallback_punctuation(impl, sink, c) != 0) return -1;
                continue;
            }
            if (ansi_flush_pending_fallback_emit(impl, sink) != 0) return -1;
        }
        /* Text or a nested style change resumes the surrounding span.
         * Only a possible outer closing run can still expose punctuation
         * immediately after the destination. */
        if (after_item && (impl->inline_emph_count == 1 || impl->inline_emph_nested_delim ||
                           c != impl->inline_emph_delim) && ansi_flush_pending_fallback_emit(impl, sink) != 0) return -1;
        if (ansi_pending_link_is(impl, ANSI_LINK_AUTOLINK)) {
            if (ansi_char_attaches_to_pending_code(c)) {
                if (ansi_emit_pending_autolink_with_punct(impl, sink, c) != 0) return -1;
                /* In *See <https://a>.**bold** rest* the period flanks
                 * the opener even though it went to the sink with the URL. */
                if (after_item) ansi_note_emphasis_item(impl, ANSI_EMPH_LEFT_PUNCT);
                continue;
            }
            if (ansi_flush_pending_autolink_emit(impl, sink) != 0) return -1;
        }
        if (impl->inline_mode == 0) {
            if (impl->ansi_pending_emit_valid) {
                if (ansi_char_attaches_to_pending_code(c)) {
                    if (ansi_emit_pending_code_with_punct(impl, sink, c) != 0) return -1;
                    continue;
                }
                if (ansi_flush_pending_code_emit(impl, sink) != 0) return -1;
            }
            if (ansi_handle_pending_wrapped_link_fallback_char(impl, sink, c, &consumed) != 0) return -1;
            if (consumed) {
                continue;
            }
            if (c == '.') {
                if (ansi_emit_pending_exact_fallback_with_period(impl, sink, &consumed) != 0) return -1;
                if (consumed) {
                    continue;
                }
            }
            if (c == ')') {
                if (ansi_emit_pending_exact_fallback_with_close(impl, sink, &consumed) != 0) return -1;
                if (consumed) {
                    continue;
                }
            }
            if (ansi_flush_pending_exact_fallback(impl, sink, c) != 0) return -1;
        }
        switch (impl->inline_mode) {
        case 0:
reprocess_inline_char:
            if (impl->inline_outer_paren_candidate) {
                if (impl->inline_emph_pending && ((c == '[' && !literal_brackets) ||
                    (c == '`' && !impl->inline_code_recovering))) {
                    if (ansi_emit_emphasis_before_suffix(impl, sink, '(') != 0 ||
                        ansi_resolve_pending_punctuation(impl, sink, '(', 0) < 0) return -1;
                    if (c == '`' && ansi_emit_pending_style_reset(impl, sink) != 0) return -1;
                }
                if (c == '[' && !literal_brackets) {
                    impl->inline_outer_paren_candidate = 0;
                    ansi_begin_inline_link_text(impl, 1);
                    break;
                }
                if (c == '`' && !impl->inline_code_recovering) {
                    impl->inline_outer_paren_candidate = 0;
                    impl->inline_outer_paren_pending = 1;
                    goto reprocess_inline_char;
                }
                if (ansi_write_visible_char(impl, sink, '(') != 0) return -1;
                if ((c == '*' || c == '_') && !ansi_word_in_url(&impl->word)) {
                    size_t charged;

                    impl->inline_outer_paren_candidate = 0;
                    charged = ansi_word_charge(impl);
                    if (ansi_flush_word(impl, sink) != 0) return -1;
                    /* The parenthesis consumes storage but starts a
                     * fresh lexical span, including any nested style. */
                    ansi_begin_inline_emphasis(impl, c);
                    ansi_carry_word_charge(impl, charged);
                    impl->inline_emph_parenthesized = 1;
                    impl->ansi_emph_left = ANSI_EMPH_LEFT_PUNCT;
                    break;
                }
                impl->inline_outer_paren_candidate = 0;
                goto reprocess_inline_char;
            }
            if (c == '[') {
                int context;

                if (literal_brackets) {
                    if (ansi_process_escaped_char(impl, sink, c) != 0) return -1;
                    break;
                }
                context = ansi_url_bracket_kind(impl);
                if (context) {
                    /* Only the host is unambiguous. Other brackets can
                     * still start a link, so use the normal label parser. */
                    if (context == ANSI_URL_TEXT) {
                        impl->inline_url_bracket = 1;
                        ansi_begin_inline_link_text(impl, 0);
                    } else if (ansi_write_visible_char(impl, sink, c) != 0) return -1;
                    break;
                }
            }
            /* A marker within the address cannot start a new style or
             * decide an earlier styled word joined by nonbreaking space. */
            if ((c == '*' || c == '_') && ansi_word_in_url(&impl->word)) {
                if (ansi_write_visible_char(impl, sink, c) != 0) return -1;
                break;
            }
            /* Classify in source order. A discarded punctuation mark or
             * a pending NBSP can separate the underscore from the last
             * alphanumeric byte that actually reached the sink. */
            literal_underscore = c == '_' && !after_punctuation && ansi_literal_underscore(impl);
            if (impl->inline_emph_pending) {
                if (impl->inline_emph_after_word || impl->inline_emph_parenthesized || c == ' ' || c == '\n' ||
                    c == '<' || c == '[' || c == '`' || c == '*' || (c == '_' && !literal_underscore)) {
                    if (ansi_emit_emphasis_before_suffix(impl, sink, c) != 0) return -1;
                    if (impl->inline_mode == 0 && c != ' ' && c != '\n') {
                        impl->ansi_active_inline_style = NULL;
                    }
                }
            }
            if (c == '\\') {
                impl->ansi_escape_pending = 1;
            } else if (c == '(') {
                impl->inline_outer_paren_candidate = 1;
            } else if (c == '[') {
                ansi_begin_inline_link_text(impl, 0);
            } else if (c == '`' && !impl->inline_code_recovering) {
                ansi_begin_inline_code_open(impl);
            } else if (literal_underscore) {
                /* An intraword underscore run cannot open emphasis. Keep it
                 * in the pending word, including across input fragments. */
                if (ansi_write_visible_char(impl, sink, c) != 0) {
                    return -1;
                }
                impl->ansi_literal_underscore_run = 1;
            } else if (c == '*' || c == '_') {
                if (ansi_word_is_opening_punct_only(impl, &impl->word)) {
                    if (ansi_flush_word(impl, sink) != 0) return -1;
                }
                ansi_begin_inline_emphasis(impl, c);
                if (after_punctuation) impl->ansi_emph_left = ANSI_EMPH_LEFT_PUNCT;
            } else if (c == '&') {
                ansi_begin_inline_entity(impl);
            } else if (c == '<') {
                ansi_begin_inline_autolink(impl);
            } else {
                if (ansi_handle_plain_visible_char(impl, sink, c) != 0) return -1;
            }
            break;
        /* Plain and emphasized labels share the same bracket grammar. */
        case 1:
        case 10:
            if (c == ']') {
                impl->inline_mode = impl->inline_mode == 1 ? 2 : 11;
            } else if (c == '\\') {
                impl->ansi_escape_pending = 1;
            } else if (c == '\n') {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            } else if (ansi_inline_append(impl, &impl->inline_text, &impl->inline_text_len, &impl->inline_text_cap, &c, 1) != 0) {
                return -1;
            }
            break;
        case 2:
        case 11:
            if (impl->inline_url_bracket) {
                if (c != '(') {
                    if (ansi_restore_url_bracket(impl, sink) != 0) return -1;
                    goto process_inline_input;
                }
                ansi_url_link_label(impl);
                if (impl->inline_mode == 11) {
                    impl->inline_mode = 5;
                    if (ansi_resolve_url_delimiter(impl, sink, ANSI_URL_END) != 0) return -1;
                    if (impl->inline_mode == 5) {
                        if (ansi_emit_emphasis_segment(impl, sink) != 0) return -1;
                        impl->inline_mode = 11;
                    } else {
                        if (ansi_end_word_before_inline(impl, sink) != 0) return -1;
                        impl->inline_mode = 2;
                    }
                }
            }
            if (c == '(') {
                impl->inline_mode = impl->inline_mode == 2 ? 3 : 12;
                impl->inline_url_paren_depth = 0;
                impl->inline_url_escaped = 0;
            } else if (impl->inline_mode == 11) {
                /* The rejecting byte can itself close the enclosing style. */
                if (ansi_recover_inline_literal(impl, sink) != 0) return -1;
                goto process_inline_input;
            } else {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            }
            break;
        case 3: {
            int destination_end;

            if (c == '\n') {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
                break;
            }
            destination_end = ansi_inline_append_link_destination(impl, c);
            if (destination_end < 0) return -1;
            if (destination_end) {
                if (impl->inline_emph_pending && ansi_inline_emit_pending_emphasis(impl, sink,
                        impl->inline_emph_after_word ? 0 : ansi_pending_word_columns(impl)) != 0) return -1;
                if (ansi_inline_emit_link(impl, sink) != 0) return -1;
            }
            break;
        }
        case 4:
            if (c == '`') {
                impl->inline_mode = 9;
                impl->inline_code_pending_ticks = 1;
                if (impl->inline_code_pending_ticks == impl->inline_code_delim_len) {
                    if (ansi_finish_inline_code(impl, sink) != 0) return -1;
                }
            } else if (c == '\n') {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            } else if (ansi_inline_append(impl, &impl->inline_code, &impl->inline_code_len, &impl->inline_code_cap, &c, 1) != 0) {
                return -1;
            }
            break;
        case 8:
            if (c == '`') {
                impl->inline_code_delim_len++;
            } else if (c == '\n') {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            } else {
                impl->inline_mode = 4;
                if (ansi_inline_append(impl, &impl->inline_code, &impl->inline_code_len, &impl->inline_code_cap, &c, 1) != 0) {
                    return -1;
                }
            }
            break;
        case 9:
            if (c == '`') {
                impl->inline_code_pending_ticks++;
                if (impl->inline_code_pending_ticks == impl->inline_code_delim_len) {
                    if (ansi_finish_inline_code(impl, sink) != 0) return -1;
                }
            } else if (c == '\n') {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            } else {
                while (impl->inline_code_pending_ticks > 0) {
                    if (ansi_inline_append(impl, &impl->inline_code, &impl->inline_code_len, &impl->inline_code_cap, "`", 1) != 0) {
                        return -1;
                    }
                    impl->inline_code_pending_ticks--;
                }
                impl->inline_mode = 4;
                if (ansi_inline_append(impl, &impl->inline_code, &impl->inline_code_len, &impl->inline_code_cap, &c, 1) != 0) {
                    return -1;
                }
            }
            break;
        case 5:
            /* Closing emphasis can expose deferred link output. Let the
             * deciding byte settle it before starting a suffix word. */
            if (impl->ansi_emph_utf8_len) {
                if (!utf8_continuation_byte(c)) {
                    if (ansi_finish_emph_utf8(impl, sink) != 0) return -1;
                    goto process_inline_input;
                }
                impl->ansi_emph_utf8[impl->ansi_emph_utf8_len++] = c;
                if (impl->ansi_emph_utf8_len == utf8_expected_len((unsigned char)impl->ansi_emph_utf8[0]) &&
                    ansi_finish_emph_utf8(impl, sink) != 0) return -1;
                break;
            }
            /* An opener and an intraword underscore both depend on
             * the complete character to their right. */
            if ((impl->ansi_emph_marker_pending || ansi_empty_attached_emphasis(impl)) &&
                utf8_expected_len((unsigned char)c) > 1) {
                impl->ansi_emph_utf8[impl->ansi_emph_utf8_len++] = c;
                break;
            }
            if (impl->ansi_emph_marker_pending) {
                int left;

                left = ansi_nested_opener_context(impl);
                if (left == ANSI_EMPH_LEFT_PUNCT && c == impl->ansi_emph_marker_pending &&
                    c == impl->inline_emph_nested_delim &&
                    impl->inline_emph_nested_close_count + 1 < impl->inline_emph_nested_count) {
                    impl->inline_emph_nested_close_count++;
                    break;
                }
                if (left != ANSI_EMPH_LEFT_TEXT && ansi_resolve_emph_marker(impl, sink, (unsigned char)c) != 0) return -1;
            }
            if (impl->ansi_emph_marker_pending) {
                int link_punct;

                /* In __See *foo__bar* now__ the right neighbour of the
                 * whole run decides. Keep only a possible closer (at most
                 * three markers including the pending one). */
                if (c == '*' && impl->ansi_emph_marker_pending == '_' && ansi_nested_identifier_candidate(impl) &&
                    !impl->inline_emph_parent_count && impl->inline_emph_close_count + 1 == impl->inline_emph_count &&
                    impl->ansi_emph_following_stars < 3) {
                    impl->ansi_emph_following_stars++;
                    break;
                }
                if (c == '_' && !impl->ansi_emph_following_stars &&
                    impl->ansi_emph_marker_pending == '_' && ansi_nested_identifier_candidate(impl)) {
                    if (impl->inline_emph_close_count < 2) impl->inline_emph_close_count++;
                    else if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    break;
                }
                /* In **[call](url)**. this byte closes the span and
                 * commits (url). The punctuation is a separate write
                 * outside that style, decided by the very same byte. */
                link_punct = (c == '.' || c == ')') && ansi_pending_link_is(impl, ANSI_LINK_FALLBACK);
                if (ansi_resolve_emph_marker(impl, sink, (unsigned char)c) != 0) return -1;
                if (link_punct && impl->inline_mode == 0) {
                    if (ansi_emit_fallback_punctuation(impl, sink, c) != 0) return -1;
                    break;
                }
                if (impl->inline_mode != 5) goto process_inline_input;
            } else if (impl->inline_emph_nested_close_count > 0 && !impl->inline_emph_nested_count &&
                       impl->inline_emph_streaming == 2 && c != impl->inline_emph_nested_delim &&
                       c == (impl->inline_emph_parent_count ? impl->inline_emph_parent_delim : impl->inline_emph_delim) &&
                       impl->inline_emph_close_count < 3) {
                /* Only a previously undecided opener can compete with
                 * the enclosing closer. The identifier lookahead above
                 * has already settled the underscore in **a_**(suffix). */
                impl->inline_emph_close_count++;
                break;
            }
            if (impl->inline_emph_nested_close_count > 0 &&
                ((impl->inline_emph_nested_close_count < impl->inline_emph_nested_count &&
                  c != impl->inline_emph_nested_delim) ||
                 (!impl->inline_emph_nested_count && impl->inline_emph_streaming == 2 &&
                  impl->inline_emph_close_count > 0))) {
                if (utf8_expected_len((unsigned char)c) > 1) {
                    impl->ansi_emph_utf8[impl->ansi_emph_utf8_len++] = c;
                    break;
                }
                if (ansi_resolve_nested_run(impl, sink, (unsigned char)c) != 0) return -1;
                if (impl->inline_mode != 5) goto process_inline_input;
            }
            if ((c == ' ' || c == '\t' || c == '\n') && ansi_empty_attached_emphasis(impl)) {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
                break;
            }
ansi_case5_reprocess:
            if ((impl->inline_emph_close_count || c == '*' || c == '_') && ansi_emphasis_in_url(impl)) {
                enum ansi_url_boundary boundary;
                int run;

                run = impl->inline_emph_close_count;
                if (ansi_url_closer_count(impl)) {
                    if (c == '\\') {
                        impl->ansi_escape_pending = 1;
                        break;
                    }
                    if (ansi_hold_url_punctuation(impl, c)) break;
                    if (utf8_expected_len((unsigned char)c) > 1) {
                        impl->ansi_emph_utf8[impl->ansi_emph_utf8_len++] = c;
                        break;
                    }
                    /* Only a space or quote entity can end the style.
                     * A query such as *https://x/a*&q=v* keeps '*&q=v'. */
                    if (c == '&') {
                        impl->inline_mode = ANSI_INLINE_URL_ENTITY;
                        impl->inline_entity_len = 0;
                        break;
                    }
                    /* Keep the run undecided until the label parser can
                     * distinguish an adjacent link from a query bracket. */
                    if (c == '[' && !literal_brackets) {
                        impl->inline_url_bracket = 1;
                        impl->inline_mode = 10;
                        impl->inline_text_len = 0;
                        impl->inline_url_len = 0;
                        break;
                    }
                }
                if (!impl->inline_url_punct_len && (c == '*' || c == '_')) {
                    if (run < ansi_url_delimiter_count(impl) &&
                        c == ansi_url_delimiter_at(impl, run)) {
                        impl->inline_emph_close_count++;
                        break;
                    }
                    /* No partial URL styling or recovery of pathological
                     * mixed runs. Only move a surplus copy before identical
                     * bytes. Otherwise fall through and keep source order. */
                    if (run && ansi_url_run_is_uniform(impl, run, c)) {
                        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                        break;
                    }
                }
                /* In **See _https://x_.** the period belongs to the
                 * outer style. Bound the count by the remaining layers
                 * and wait for a boundary so a*.*b stays URL data. */
                if (impl->inline_url_punct_len && run + impl->inline_url_outer_count < ansi_url_delimiter_count(impl) &&
                    c == ansi_url_delimiter_at(impl, run + impl->inline_url_outer_count)) {
                    impl->inline_url_outer_count++;
                    break;
                }
                /* An extra identical marker rules out split closers.
                 * Keep the trailing copies as one run. Ambiguous mixed
                 * runs around punctuation are unsupported and may leave
                 * visible markers or an open style until the block ends. */
                if (impl->inline_url_outer_count &&
                    ansi_url_run_is_uniform(impl, run + impl->inline_url_outer_count, c)) {
                    int trailing;

                    trailing = impl->inline_url_outer_count;
                    impl->inline_url_outer_count = 0;
                    if (ansi_resolve_url_delimiter(impl, sink, ANSI_URL_CONTINUES) != 0) return -1;
                    impl->inline_emph_close_count = trailing + 1;
                    break;
                }
                boundary = ANSI_URL_CONTINUES;
                if (ansi_is_quote_char(c)) boundary = ANSI_URL_ATTACHED_SUFFIX;
                else if (isspace((unsigned char)c) || c == '>' || c == '<' || c == '`') boundary = ANSI_URL_END;
                if (ansi_resolve_url_delimiter(impl, sink, boundary) != 0) return -1;
                if (impl->inline_mode != 5) {
                    if ((c == '`' || c == '<') && ansi_end_word_before_inline(impl, sink) != 0) return -1;
                    goto reprocess_inline_char;
                }
                if (!ansi_emphasis_in_url(impl)) goto ansi_case5_reprocess;
                if (c == '*' || c == '_') {
                    if (c == ansi_url_delimiter_at(impl, 0)) impl->inline_emph_close_count = 1;
                    else if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    break;
                }
            }
            if (c == '_' && c != impl->inline_emph_delim && !impl->inline_emph_nested_delim &&
                impl->inline_emph_streaming < 2 && (impl->inline_emph_streaming || impl->inline_emph_count == 1) &&
                ansi_literal_underscore(impl)) {
                if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                impl->ansi_literal_underscore_run = 1;
                break;
            }
            if (impl->inline_emph_nested_delim != 0 &&
                impl->inline_emph_nested_count == 0 &&
                impl->inline_emph_nested_close_count < 0) {
                if (c == impl->inline_emph_nested_delim &&
                    c != impl->inline_emph_delim) {
                    break;
                }
                if (impl->inline_emph_after_word && impl->inline_emph_streaming == 1 &&
                    c == impl->inline_emph_delim) {
                    if (ansi_inline_handle_streamed_emphasis_delim(impl, sink, after_item) != 0) return -1;
                    break;
                }
                impl->inline_emph_nested_delim = 0;
                impl->inline_emph_nested_close_count = 0;
                impl->inline_emph_nested_committed = 0;
                goto ansi_case5_reprocess;
            }
            if (impl->inline_emph_nested_delim != 0 &&
                impl->inline_emph_nested_count == 0 &&
                impl->inline_emph_nested_close_count > 0) {
                if (c == impl->inline_emph_nested_delim && impl->inline_emph_after_word &&
                    impl->inline_emph_streaming < 2 && impl->inline_emph_nested_close_count == 1) {
                    /* Only one inner pair surrounds an attached word. Extra
                     * copies are literal inside that pair. */
                    if (impl->inline_emph_streaming) impl->ansi_emph_marker_pending = c;
                    else if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    break;
                }
                if (c == impl->inline_emph_nested_delim) {
                    if (impl->inline_emph_nested_close_count < 3) {
                        impl->inline_emph_nested_close_count++;
                        break;
                    }
                    /* Four markers exceed a nested opener. Close the
                     * current span and open the remaining three or two. */
                    if (impl->inline_emph_count <= 2 && c == impl->inline_emph_delim &&
                        !impl->inline_emph_parent_count && impl->ansi_emph_left == ANSI_EMPH_LEFT_PUNCT) {
                        int adjacent;

                        adjacent = 4 - impl->inline_emph_count;
                        ansi_clear_nested_emphasis(impl);
                        if (ansi_inline_close_streamed_emphasis(impl, sink) != 0) return -1;
                        ansi_begin_inline_emphasis(impl, c);
                        impl->inline_emph_count = adjacent;
                        break;
                    }
                }
                if (impl->inline_emph_after_word && impl->inline_emph_streaming < 2) {
                    if (!impl->inline_emph_streaming &&
                        (c == impl->inline_emph_delim || c == impl->inline_emph_nested_delim)) {
                        if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
                        break;
                    }
                    /* A shorter run can be a wildcard within the inner pair. */
                    if (impl->inline_emph_streaming && (c == ' ' || c == '\t' || c == '\n')) {
                        impl->inline_emph_nested_close_count = 0;
                    } else if ((c == impl->inline_emph_delim &&
                                impl->inline_emph_close_count + 1 == impl->inline_emph_count) ||
                               c == ' ' || c == '\t' || c == '\n') {
                        if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
                    }
                    goto ansi_case5_content;
                }
                if (utf8_expected_len((unsigned char)c) > 1) {
                    impl->ansi_emph_utf8[impl->ansi_emph_utf8_len++] = c;
                    break;
                }
                if (ansi_resolve_nested_opener(impl, sink, (unsigned char)c) != 0) return -1;
                goto ansi_case5_reprocess;
            }
ansi_case5_content:
            /* In __snake_case__ a single underscore is too short to
             * close the span and cannot open one between identifier
             * characters. After identifier text inside strong emphasis,
             * no UTF-8 neighbour can extend the run or make it an opener.
             * In __hello _world___ it follows a space.
             * A complete closer (_c_suffix) keeps its suffix rule. */
            if (impl->inline_emph_close_count == 1 && impl->inline_emph_count > 1 &&
                impl->inline_emph_delim == '_' && !impl->inline_emph_nested_delim &&
                (ascii_is_alnum_char(c) || (impl->inline_emph_count == 2 && (unsigned char)c >= 0x80)) &&
                ansi_emphasis_has_content(impl) &&
                inline_identifier_char(ansi_emphasis_previous_codepoint(impl))) {
                impl->inline_emph_close_count = 0;
                if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, '_') != 0) return -1;
            }
            if (impl->inline_emph_close_count > 0 && impl->inline_emph_close_count < 3 &&
                impl->inline_emph_count == 3 && !impl->inline_emph_nested_delim &&
                utf8_expected_len((unsigned char)c) > 1) {
                impl->ansi_emph_utf8[impl->ansi_emph_utf8_len++] = c;
                break;
            }
            if (impl->inline_emph_close_count > 0 && c != impl->inline_emph_delim &&
                inline_emphasis_boundary((unsigned char)c) &&
                ansi_resolve_triple_run(impl, sink, (unsigned char)c) != 0) return -1;
            if (impl->inline_emph_close_count > 0 && c != impl->inline_emph_delim &&
                (impl->inline_emph_close_count >= impl->inline_emph_count ||
                 (!impl->inline_emph_nested_delim && c != ' ' && c != '\t' && c != '\n'))) {
                int run;

                run = impl->inline_emph_close_count;
                if (run == impl->inline_emph_count &&
                    (!ansi_emphasis_run_after_opener(impl) || c == ' ' || c == '\t' || c == '\n')) {
                    if (ansi_inline_close_streamed_emphasis(impl, sink) != 0) return -1;
                    goto process_inline_input;
                }
                /* A shorter run inside a strong span starts a nested style.
                 * It shares the same word limit as a different marker. */
                if (ansi_start_nested_run(impl, sink) != 0) return -1;
                goto ansi_case5_reprocess;
            }
            if (impl->inline_emph_nested_delim != 0 && impl->inline_emph_nested_count > 0) {
                /* Check both neighbours before treating the enclosing
                 * delimiter as a closer or emitting a literal operator. */
                if ((c == '*' || c == '_') && ansi_nested_opener_context(impl) != ANSI_EMPH_LEFT_TEXT) {
                    impl->ansi_emph_marker_pending = c;
                    break;
                }
                if (mdf_markdown_escapable_char(c) && ansi_inline_pop_pending_word_backslash(impl)) {
                    if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                    if (ansi_write_visible_char(impl, sink, c) != 0) return -1;
                    break;
                } else if (c == '_' && impl->inline_emph_nested_close_count == 1 &&
                           ansi_attached_identifier_pair(impl) && inline_identifier_char(ansi_emphasis_previous_codepoint(impl))) {
                    impl->ansi_emph_marker_pending = c;
                    break;
                } else if (c == '_' && impl->inline_emph_nested_delim == '_' &&
                           impl->inline_emph_nested_count == 1 && impl->inline_emph_nested_close_count == 1 &&
                           inline_identifier_char(ansi_emphasis_previous_codepoint(impl))) {
                    /* Commit the known prefix at the second underscore
                     * but keep both markers pending until the next byte. */
                    if (ansi_emit_emphasis_segment(impl, sink) != 0) return -1;
                    impl->ansi_emph_marker_pending = c;
                    break;
                } else if (impl->inline_emph_nested_close_count == impl->inline_emph_nested_count &&
                    !isalnum((unsigned char)c) &&
                    (c != impl->inline_emph_nested_delim ||
                     c == (impl->inline_emph_parent_count ? impl->inline_emph_parent_delim : impl->inline_emph_delim))) {
                    /* A pending underscore can be followed directly by
                     * its parent's closer. Let the parent consume it. */
                    if (ansi_close_nested_emphasis(impl, sink, 0) != 0) return -1;
                    goto ansi_case5_reprocess;
                } else if (c == impl->inline_emph_nested_delim) {
                    char nested_delim;

                    nested_delim = c;
                    if (ansi_inline_emit_streamed_emphasis_char(impl, sink, c) != 0) return -1;
                    if (impl->inline_emph_nested_delim == 0) {
                        while (i + 1 < len && src[i + 1] == nested_delim) {
                            i++;
                        }
                    }
                    break;
                } else if (c == impl->inline_emph_delim) {
                    if (c == '_' && inline_identifier_char(ansi_emphasis_previous_codepoint(impl))) {
                        impl->ansi_emph_marker_pending = c;
                        break;
                    }
                    if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
                    if (c == impl->inline_emph_nested_delim) goto ansi_case5_reprocess;
                    if (ansi_inline_handle_streamed_emphasis_delim(impl, sink, after_item) != 0) return -1;
                    break;
                }
            }
            if (mdf_markdown_escapable_char(c) && ansi_inline_pop_pending_word_backslash(impl)) {
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                if (ansi_write_visible_char(impl, sink, c) != 0) return -1;
                break;
            }
            if (c == impl->inline_emph_delim) {
                if (ansi_inline_handle_streamed_emphasis_delim(impl, sink, after_item) != 0) return -1;
            } else if ((c == '*' || c == '_') &&
                       c != impl->inline_emph_delim &&
                       impl->inline_emph_count <= 3 &&
                       !(impl->inline_emph_count == 2 &&
                         impl->inline_emph_nested_delim == c &&
                         impl->inline_emph_nested_count == 0)) {
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                /* In foo__bar__ the second underscore follows a literal
                 * one even when the retained prefix ends at foo. */
                if (ansi_word_has_marker(&impl->word, c) ||
                    (impl->inline_emph_streaming < 2 && ansi_word_has_marker(&impl->emph_word, c))) {
                    if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    break;
                }
                if (impl->inline_emph_after_word && !impl->inline_emph_streaming &&
                    impl->inline_emph_count == 2) {
                    /* Keep the possible inner opener outside the visible word. */
                    impl->inline_emph_nested_delim = c;
                    impl->inline_emph_nested_close_count = 1;
                    break;
                }
                if (c == '_' && inline_identifier_char(ansi_emphasis_previous_codepoint(impl))) {
                    impl->ansi_emph_marker_pending = c;
                    break;
                }
                if (ansi_inline_emit_streamed_emphasis_char(impl, sink, c) != 0) return -1;
            } else if (c == '`' && !impl->inline_code_recovering) {
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0 ||
                    ansi_emit_emphasis_segment(impl, sink) != 0) return -1;
                impl->inline_emph_streaming = ANSI_EMPH_IN_CODE;
                ansi_begin_inline_code_open(impl);
            } else if (c == '[' && !literal_brackets) {
                int context;

                context = ansi_url_bracket_kind(impl);
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                if (context == ANSI_URL_HOST) {
                    if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    break;
                }
                impl->inline_url_bracket = context == ANSI_URL_TEXT;
                if (!impl->inline_url_bracket && ansi_emit_emphasis_segment(impl, sink) != 0) return -1;
                impl->inline_mode = 10;
                impl->inline_text_len = 0;
                impl->inline_url_len = 0;
            } else if (c == '<') {
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                if (ansi_emit_emphasis_segment(impl, sink) != 0) return -1;
                impl->inline_mode = 13;
                impl->inline_url_len = 0;
            } else if (c == '\\') {
                /* The closer/nesting decisions above precede the escape,
                 * including when its literal byte arrives in another feed. */
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                impl->ansi_escape_pending = 1;
            } else if (c == '\n') {
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                if (ansi_inline_emit_streamed_emphasis_char(impl, sink, ' ') != 0) return -1;
                impl->inline_emph_skip_spaces = 1;
            } else {
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                if (ansi_inline_emit_streamed_emphasis_char(impl, sink, c) != 0) return -1;
            }
            break;
        case 12: {
            int destination_end;

            if (c == '\n') {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
                break;
            }
            destination_end = ansi_inline_append_link_destination(impl, c);
            if (destination_end < 0) return -1;
            if (destination_end) {
                const char *label_prefix;
                const char *resume_prefix;
                char resume_style_buf[160];

                if (impl->inline_emph_nested_delim != 0 &&
                    impl->inline_emph_nested_count > 0) {
                    label_prefix = ansi_inline_emphasis_prefix(impl,
                                                               1,
                                                               resume_style_buf,
                                                               sizeof(resume_style_buf));
                    resume_prefix = ansi_store_owned_inline_style(
                        impl,
                        label_prefix);
                    if (resume_prefix == NULL) return -1;
                } else {
                    label_prefix = ansi_inline_emphasis_prefix(impl, 1, NULL, 0);
                    if (impl->heading_open) {
                        resume_prefix = ansi_inline_emphasis_prefix(impl,
                                                                   0,
                                                                   resume_style_buf,
                                                                   sizeof(resume_style_buf));
                        resume_prefix = ansi_store_owned_inline_style(impl, resume_prefix);
                        if (resume_prefix == NULL) return -1;
                    } else {
                        resume_prefix = NULL;
                    }
                }
                if (ansi_emit_link_parts_ex(impl, sink,
                        impl->inline_text,
                        impl->inline_text_len,
                        impl->inline_url,
                        impl->inline_url_len,
                        label_prefix,
                        resume_prefix) != 0) return -1;
                impl->inline_mode = 5;
                ansi_note_emphasis_item(impl, ANSI_EMPH_LEFT_TEXT);
                impl->inline_text_len = 0;
                impl->inline_url_len = 0;
            }
            break;
        }
        case 13:
            if (c == '>') {
                if (ansi_inline_emit_autolink(impl, sink) != 0) return -1;
            } else if (c == ' ' || c == '\t') {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            } else if (c == '\n' || impl->inline_url_len >= 2048) {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            } else if (ansi_inline_append(impl, &impl->inline_url, &impl->inline_url_len, &impl->inline_url_cap, &c, 1) != 0) {
                return -1;
            }
            break;
        case ANSI_INLINE_URL_ENTITY:
        case 6:
            if (impl->inline_mode == ANSI_INLINE_URL_ENTITY) {
                if (!ansi_entity_continues(impl, c)) {
                    if (ansi_restore_url_entity(impl, sink) != 0) return -1;
                    goto process_inline_input;
                }
            } else if (c == '\\' || ((impl->inline_emph_pending ||
                ansi_word_in_url(&impl->word)) &&
                !ansi_entity_continues(impl, c))) {
                if (ansi_append_literal_entity(impl, sink) != 0) return -1;
                goto reprocess_inline_char;
            }
            if (c == ';') {
                if (ansi_inline_emit_entity(impl, sink) != 0) return -1;
            } else if (c == ' ' || c == '\t') {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            } else if (c == '\n' || impl->inline_entity_len >= 32) {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            } else if (ansi_inline_append(impl, &impl->inline_entity, &impl->inline_entity_len, &impl->inline_entity_cap, &c, 1) != 0) {
                return -1;
            }
            break;
        case 7:
            if (c == '>') {
                if (ansi_inline_emit_autolink(impl, sink) != 0) return -1;
            } else if (c == ' ' || c == '\t') {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
                if (impl->ansi_pending_space) {
                    impl->ansi_pending_space_no_split = 1;
                }
            } else if (c == '\n' || impl->inline_url_len >= 256) {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
            } else if (ansi_inline_append(impl, &impl->inline_url, &impl->inline_url_len, &impl->inline_url_cap, &c, 1) != 0) {
                return -1;
            }
            break;
        }
    }
    return 0;
}

int ansi_flush_pending_breaks(mdf_impl *impl, mdf_sink *sink)
{
    int emitted_break;

    emitted_break = 0;
    if (impl->pending_quote_paragraph_separator) {
        if (impl->pending_quote_paragraph_separator == 2) {
            if (ansi_emit_resumed_quote_paragraph(impl, sink, 0, &emitted_break) != 0) {
                return -1;
            }
            return 0;
        }
        impl->pending_quote_paragraph_separator = 0;
        if (impl->pending_quote_end && impl->ansi_col > 0) {
            if (ansi_emit_plain_newline(impl, sink) != 0) {
                return -1;
            }
            emitted_break = 1;
        }
        ansi_clear_pending_quote_end_state(impl);
        ansi_raise_pending_breaks(impl, 1);
    }
    if (impl->pending_quote_end) {
        if (impl->ansi_col && ansi_write_newline(impl, sink) != 0) {
            return -1;
        }
        emitted_break = 1;
        ansi_clear_pending_quote_end_state(impl);
    }
    while (impl->pending_breaks > 0) {
        if (ansi_write_newline(impl, sink) != 0) {
            return -1;
        }
        emitted_break = 1;
        impl->pending_breaks--;
    }
    (void)emitted_break;
    return 0;
}

int ansi_flush_pending_list_marker(mdf_impl *impl, mdf_sink *sink)
{
    size_t marker_start;
    int marker_indent;
    int ordered_marker;

    if (!impl->pending_list_marker) {
        return 0;
    }
    if (ansi_flush_pending_breaks(impl, sink) != 0) return -1;
    if (ansi_flush_pending_space(impl, sink) != 0) return -1;
    marker_start = 0;
    while (marker_start < impl->pending_list_marker_len &&
           (impl->pending_list_marker_text[marker_start] == ' ' ||
            impl->pending_list_marker_text[marker_start] == '\t')) {
        marker_start++;
    }
    if (marker_start > 0) {
        if (ansi_write_visible(impl, sink, impl->pending_list_marker_text, marker_start) != 0) return -1;
        if (ansi_flush_word(impl, sink) != 0) return -1;
    }
    if (MDF_ANSI_STYLED(impl)) {
        if (ansi_emit_styled_visible_chunk(impl, sink, mdf_theme_list_marker(impl),
                impl->pending_list_marker_text + marker_start,
                impl->pending_list_marker_len - marker_start) != 0) return -1;
    } else if (ansi_emit_visible_chunk(impl, sink,
            impl->pending_list_marker_text + marker_start,
            impl->pending_list_marker_len - marker_start) != 0) return -1;
    ordered_marker = ansi_is_ordered_list_marker(impl->pending_list_marker_text + marker_start,
                                                 impl->pending_list_marker_len - marker_start);
    marker_indent = ordered_marker ?
                        ((int)(impl->pending_list_marker_len - marker_start) < 3 ? 3 : (int)(impl->pending_list_marker_len - marker_start)) :
                        (int)(impl->pending_list_marker_len - marker_start + 1);
    impl->ansi_wrap_indent = (int)marker_start + marker_indent;
    impl->ansi_wrap_indent_in_quote = impl->quote_open;
    if (MDF_ANSI_STYLED(impl) && ordered_marker && impl->pending_list_marker_quote_context) {
        if (mdf_emit_cstr(impl, sink, "\033[0m ") != 0) return -1;
        impl->ansi_col++;
        impl->ansi_prev_char = ' ';
        impl->ansi_line_has_space = 1;
    } else if (MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        if (impl->pending_list_marker_quote_context) {
            if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
            impl->ansi_col++;
            impl->ansi_prev_char = ' ';
            impl->ansi_line_has_space = 1;
        } else if (ansi_write_visible_cstr(impl, sink, " ") != 0) return -1;
    } else {
        if (ansi_write_visible_cstr(impl, sink, " ") != 0) return -1;
    }
    impl->suppress_list_marker_padding = ordered_marker && impl->pending_list_marker_quote_context;
    ansi_clear_pending_list_marker_state(impl);
    return 0;
}

/* A continued quote offers a plain space between source lines. A heading
 * or nested quote starts a block instead. The space after a fresh '>'
 * belongs to the prefix and must stay there. */
static int ansi_start_quoted_block(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->quote_open || !impl->ansi_pending_space || !impl->ansi_pending_space_plain) return 0;
    /* A resumed quote has one implicit level. Count it before nesting. */
    if (impl->quote_depth == 0) impl->quote_depth = 1;
    return ansi_emit_newline(impl, sink);
}

/* The heading marker is a decided structural prefix. It neither spends
 * the first word's budget nor reserves its own hanging indent twice. */
static int ansi_emit_heading_marker(mdf_impl *impl, mdf_sink *sink, int level)
{
    const char *style;
    size_t style_len;
    char marker[32];

    style = MDF_ANSI_STYLED(impl) ? ansi_heading_style(impl, level) : "";
    style_len = strlen(style);
    if (level < 0 || style_len > sizeof(marker) || (size_t)level > sizeof(marker) - style_len) return -1;
    memcpy(marker, style, style_len);
    memset(marker + style_len, '#', (size_t)level);
    while (level > 0) {
        int count;

        if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
        count = impl->opts.width - impl->ansi_col;
        /* Repeating a mandatory prefix cannot free space. Make the
         * minimum progress on a full line, even at deep quote levels. */
        if (impl->opts.width <= 0 || count > level) count = level;
        else if (count <= 0) count = 1;
        if (mdf_emit_all(impl, sink, marker, style_len + (size_t)count) != 0) return -1;
        impl->heading_style_pending_prefix = 0;
        impl->ansi_col += count;
        impl->ansi_prev_char = '#';
        level -= count;
        if (level > 0 && ansi_emit_newline(impl, sink) != 0) return -1;
    }
    return 0;
}

int ansi_finish_heading_end(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->in_pre && ansi_flush_pre_code_buffer(impl, sink) != 0) return -1;
    if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
    if (ansi_flush_word(impl, sink) != 0) return -1;
    impl->heading_open = 0;
    impl->heading_level = 0;
    impl->heading_style_suspended = 0;
    if (MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
    }
    impl->ansi_active_inline_style = NULL;
    impl->ansi_pending_inline_style = NULL;
    impl->ansi_pending_style_reset = 0;
    if (!impl->quote_open) {
        ansi_raise_pending_breaks(impl, 1);
    }
    return ansi_write_newline(impl, sink);
}

int ansi_resolve_emphasis_line_end(mdf_impl *impl, mdf_sink *sink)
{
    /* A synthetic separator breaks adjacency just like a literal space.
     * Surplus closer suppression only applies within the same run. */
    if (impl->inline_emph_nested_close_count < 0) ansi_clear_nested_emphasis(impl);
    if (impl->inline_emph_streaming == ANSI_EMPH_AFTER_ITEM) impl->inline_emph_streaming = 2;
    if (ansi_resolve_trailing_escape(impl, sink) != 0) return -1;
    return ansi_inline_flush_streamed_emphasis_closers(impl, sink);
}

static int ansi_handle_token_newline(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->inline_mode == 5 && !impl->in_pre) {
        if (ansi_resolve_emphasis_line_end(impl, sink) != 0) return -1;
        if (ansi_inline_emit_streamed_emphasis_char(impl, sink, ' ') != 0) return -1;
        impl->inline_emph_skip_spaces = 1;
        if (impl->source_quote_break) return ansi_write_newline(impl, sink);
        return 0;
    }
    if (impl->pending_list_quote_blank_indent > 0 && !impl->in_pre) {
        if (ansi_flush_word(impl, sink) != 0) return -1;
        return ansi_emit_list_quote_blank(impl, sink);
    }
    if (impl->quote_wrap_active && !impl->in_pre) {
        if (ansi_flush_word(impl, sink) != 0) return -1;
        if (impl->heading_open) {
            return ansi_emit_newline(impl, sink);
        }
        if (impl->source_quote_break) return ansi_emit_plain_newline(impl, sink);
        return ansi_emit_quote_newline(impl, sink);
    }
    if (impl->list_item_open && !impl->in_pre) {
        if (impl->ansi_col == 0) {
            if (impl->list_blank_newline_emitted) {
                return 0;
            }
            impl->list_blank_newline_emitted = 1;
        } else {
            impl->list_blank_newline_emitted = 0;
        }
        impl->suppress_list_hardbreak_space = 1;
    }
    if (impl->in_pre) {
        ansi_pre_code_reset_line_state(impl);
    }
    return ansi_write_newline(impl, sink);
}

typedef struct ansi_chart_row {
    char *label;
    size_t label_len;
    double value;
} ansi_chart_row;

typedef struct ansi_chart_data {
    ansi_chart_row *rows;
    size_t len;
    size_t cap;
    double max;
    double total;
    size_t label_width;
} ansi_chart_data;

typedef struct ansi_chart_plot_layout {
    size_t points;
    int step;
    int bar_width;
    int height;
    size_t visible_width;
    size_t scale_width;
    int pad;
    int show_labels;
} ansi_chart_plot_layout;

static void ansi_chart_free(mdf_impl *impl, ansi_chart_data *chart)
{
    size_t i;

    for (i = 0; i < chart->len; i++) {
        mdf_free_mem(&impl->allocator, chart->rows[i].label, chart->rows[i].label_len + 1);
    }
    mdf_free_mem(&impl->allocator, chart->rows, chart->cap * sizeof(chart->rows[0]));
    memset(chart, 0, sizeof(*chart));
}

static void ansi_chart_trim(const char *src, size_t len, const char **out, size_t *out_len)
{
    while (len > 0 && (*src == ' ' || *src == '\t')) {
        src++;
        len--;
    }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t' || src[len - 1] == '\r')) {
        len--;
    }
    *out = src;
    *out_len = len;
}

static int ansi_chart_parse_double(mdf_impl *impl, const char *src, size_t len, double *out)
{
    char *buf;
    char *end;
    double value;

    buf = (char *)mdf_alloc(&impl->allocator, len + 1);
    if (buf == NULL) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    memcpy(buf, src, len);
    buf[len] = '\0';
    value = strtod(buf, &end);
    while (*end == ' ' || *end == '\t') {
        end++;
    }
    if (end == buf || *end != '\0' || !isfinite(value) || value < 0.0) {
        mdf_free_mem(&impl->allocator, buf, len + 1);
        return 0;
    }
    *out = value;
    mdf_free_mem(&impl->allocator, buf, len + 1);
    return 1;
}

static int ansi_chart_append_row(mdf_impl *impl, ansi_chart_data *chart, const char *label, size_t label_len, double value)
{
    ansi_chart_row *next;
    size_t cap;
    char *copy;

    if (label_len == 0) {
        return 0;
    }
    if (chart->len == chart->cap) {
        cap = chart->cap == 0 ? 8 : chart->cap * 2;
        next = (ansi_chart_row *)mdf_realloc_mem(&impl->allocator,
                                                 chart->rows,
                                                 chart->cap * sizeof(chart->rows[0]),
                                                 cap * sizeof(chart->rows[0]));
        if (next == NULL) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        chart->rows = next;
        chart->cap = cap;
    }
    copy = (char *)mdf_alloc(&impl->allocator, label_len + 1);
    if (copy == NULL) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    memcpy(copy, label, label_len);
    copy[label_len] = '\0';
    chart->rows[chart->len].label = copy;
    chart->rows[chart->len].label_len = label_len;
    chart->rows[chart->len].value = value;
    chart->len++;
    if (value > chart->max) {
        chart->max = value;
    }
    if (value > DBL_MAX - chart->total) {
        chart->total = DBL_MAX;
    } else {
        chart->total += value;
    }
    {
        size_t label_cols = visible_cols(label, label_len);
        if (label_cols > chart->label_width) {
            chart->label_width = label_cols;
        }
    }
    return 0;
}

static int ansi_chart_parse(mdf_impl *impl, const char *src, size_t len, ansi_chart_data *chart)
{
    size_t line_start;
    size_t line_end;
    size_t comma;
    const char *label;
    const char *value_src;
    size_t label_len;
    size_t value_len;
    double value;
    int parsed;

    memset(chart, 0, sizeof(*chart));
    line_start = 0;
    while (line_start <= len) {
        line_end = line_start;
        while (line_end < len && src[line_end] != '\n') {
            line_end++;
        }
        comma = line_start;
        while (comma < line_end && src[comma] != ',') {
            comma++;
        }
        if (comma < line_end) {
            ansi_chart_trim(src + line_start, comma - line_start, &label, &label_len);
            ansi_chart_trim(src + comma + 1, line_end - comma - 1, &value_src, &value_len);
            parsed = ansi_chart_parse_double(impl, value_src, value_len, &value);
            if (parsed < 0) {
                ansi_chart_free(impl, chart);
                return -1;
            }
            if (parsed > 0) {
                if (ansi_chart_append_row(impl, chart, label, label_len, value) != 0) {
                    ansi_chart_free(impl, chart);
                    return -1;
                }
            }
        }
        if (line_end == len) {
            break;
        }
        line_start = line_end + 1;
    }
    if (chart->label_width > 18) {
        chart->label_width = 18;
    }
    return 0;
}

static void ansi_chart_sort(ansi_chart_data *chart, int flags)
{
    size_t i;
    size_t j;
    ansi_chart_row tmp;
    int asc;

    asc = (flags & MDF_CHART_FLAG_SORT_ASC) != 0;
    if ((flags & (MDF_CHART_FLAG_SORT_ASC | MDF_CHART_FLAG_SORT_DESC)) == 0) {
        return;
    }
    for (i = 0; i < chart->len; i++) {
        for (j = i + 1; j < chart->len; j++) {
            if ((asc && chart->rows[j].value < chart->rows[i].value) ||
                (!asc && chart->rows[j].value > chart->rows[i].value)) {
                tmp = chart->rows[i];
                chart->rows[i] = chart->rows[j];
                chart->rows[j] = tmp;
            }
        }
    }
}

static int ansi_chart_append_style(mdf_impl *impl, const char *style)
{
    if (!MDF_ANSI_STYLED(impl) || style == NULL || style[0] == '\0') {
        return 0;
    }
    return mdf_emit_buffer_append_cstr(impl, style);
}

static int ansi_chart_append_reset(mdf_impl *impl)
{
    if (!MDF_ANSI_STYLED(impl)) {
        return 0;
    }
    return mdf_emit_buffer_append_cstr(impl, "\033[0m");
}

static int ansi_chart_append_styled(mdf_impl *impl, const char *style, const char *src, size_t len)
{
    int styled;

    styled = MDF_ANSI_STYLED(impl) && style != NULL && style[0] != '\0';
    if (styled && ansi_chart_append_style(impl, style) != 0) return -1;
    if (mdf_emit_buffer_append(impl, src, len) != 0) return -1;
    if (styled && ansi_chart_append_reset(impl) != 0) return -1;
    return 0;
}

static const char *ansi_chart_mark_style(mdf_impl *impl, size_t index, int flags)
{
    if ((flags & MDF_CHART_FLAG_MONO_BARS) != 0) {
        return mdf_theme_heading(impl, 3);
    }
    switch (index % 8) {
    case 0:
        return mdf_theme_heading(impl, 1);
    case 1:
        return mdf_theme_heading(impl, 2);
    case 2:
        return mdf_theme_heading(impl, 3);
    case 3:
        return mdf_theme_heading(impl, 4);
    case 4:
        return mdf_theme_heading(impl, 5);
    case 5:
        return mdf_theme_heading(impl, 6);
    case 6:
        return mdf_theme_list_marker(impl);
    default:
        return mdf_theme_table_header(impl);
    }
}

static int ansi_chart_style_bg_code(const char *style, char *buf, size_t buf_len)
{
    const char *p;
    int basic_bg;
    int xterm_bg;

    basic_bg = -1;
    xterm_bg = -1;
    p = style;
    while (p != NULL && *p != '\0') {
        if (p[0] == '\033' && p[1] == '[') {
            const char *end;
            char tmp[96];
            size_t len;
            char *scan;

            end = strchr(p + 2, 'm');
            if (end == NULL) {
                break;
            }
            len = (size_t)(end - (p + 2));
            if (len >= sizeof(tmp)) {
                len = sizeof(tmp) - 1;
            }
            memcpy(tmp, p + 2, len);
            tmp[len] = '\0';
            scan = tmp;
            while (*scan != '\0') {
                long value;
                char *next;

                value = strtol(scan, &next, 10);
                if (next == scan) {
                    break;
                }
                if (value >= 30 && value <= 37) {
                    basic_bg = (int)value + 10;
                } else if (value >= 90 && value <= 97) {
                    basic_bg = (int)value + 10;
                } else if (value == 38 && next[0] == ';' && next[1] == '5' && next[2] == ';') {
                    long color;
                    char *color_end;

                    color = strtol(next + 3, &color_end, 10);
                    if (color_end != next + 3 && color >= 0 && color <= 255) {
                        xterm_bg = (int)color;
                        next = color_end;
                    }
                }
                if (*next == ';') {
                    next++;
                }
                scan = next;
            }
            p = end + 1;
        } else {
            p++;
        }
    }
    if (xterm_bg >= 0) {
        return snprintf(buf, buf_len, "\033[30;48;5;%dm", xterm_bg) > 0 ? 0 : -1;
    }
    if (basic_bg >= 0) {
        return snprintf(buf, buf_len, "\033[30;%dm", basic_bg) > 0 ? 0 : -1;
    }
    return snprintf(buf, buf_len, "\033[7m") > 0 ? 0 : -1;
}

static int ansi_chart_style_bg_only_code(const char *style, char *buf, size_t buf_len)
{
    const char *p;
    int basic_bg;
    int xterm_bg;

    basic_bg = -1;
    xterm_bg = -1;
    p = style;
    while (p != NULL && *p != '\0') {
        const char *end;
        const char *scan;
        int prev;
        int prev2;

        if (*p != '\033' || p[1] != '[') {
            p++;
            continue;
        }
        end = strchr(p, 'm');
        if (end == NULL) {
            break;
        }
        scan = p + 2;
        prev = -1;
        prev2 = -1;
        while (scan < end) {
            int value;
            const char *next;

            value = 0;
            next = scan;
            while (next < end && *next >= '0' && *next <= '9') {
                value = value * 10 + (*next - '0');
                next++;
            }
            if (next == scan) {
                value = 0;
            }
            if (prev2 == 38 && prev == 5) {
                xterm_bg = value;
            } else if (value >= 30 && value <= 37) {
                basic_bg = value + 10;
            } else if (value >= 90 && value <= 97) {
                basic_bg = value + 10;
            }
            prev2 = prev;
            prev = value;
            if (next < end && *next == ';') {
                scan = next + 1;
            } else {
                scan = next;
            }
        }
        p = end + 1;
    }
    if (xterm_bg >= 0) {
        return snprintf(buf, buf_len, "\033[48;5;%dm", xterm_bg) > 0 ? 0 : -1;
    }
    if (basic_bg >= 0) {
        return snprintf(buf, buf_len, "\033[%dm", basic_bg) > 0 ? 0 : -1;
    }
    return snprintf(buf, buf_len, "\033[7m") > 0 ? 0 : -1;
}

static int ansi_chart_append_tile_segment(mdf_impl *impl, const char *style, const char *src, size_t len)
{
    char bg_style[64];
    int styled;

    styled = MDF_ANSI_STYLED(impl) && style != NULL && style[0] != '\0';
    if (styled) {
        if (ansi_chart_style_bg_code(style, bg_style, sizeof(bg_style)) != 0) return -1;
        if (ansi_chart_append_style(impl, bg_style) != 0) return -1;
    }
    if (mdf_emit_buffer_append(impl, src, len) != 0) return -1;
    if (styled && ansi_chart_append_reset(impl) != 0) return -1;
    return 0;
}

static int ansi_chart_append_tile_fill(mdf_impl *impl, const char *style)
{
    char bg_style[64];
    int styled;

    styled = MDF_ANSI_STYLED(impl) && style != NULL && style[0] != '\0';
    if (styled) {
        if (ansi_chart_append_style(impl, style) != 0) return -1;
        /* Bold can brighten a basic foreground without brightening its
         * background. Keep block fills at the label background's intensity. */
        if (mdf_emit_buffer_append_cstr(impl, "\033[22m") != 0) return -1;
        if (ansi_chart_style_bg_only_code(style, bg_style, sizeof(bg_style)) != 0) return -1;
        if (ansi_chart_append_style(impl, bg_style) != 0) return -1;
    }
    if (mdf_emit_buffer_append(impl, "█", strlen("█")) != 0) return -1;
    if (styled && ansi_chart_append_reset(impl) != 0) return -1;
    return 0;
}

static int ansi_chart_append_spaces(mdf_impl *impl, size_t count)
{
    while (count > 0) {
        if (mdf_emit_buffer_append_cstr(impl, " ") != 0) return -1;
        count--;
    }
    return 0;
}

static int ansi_chart_append_line_margin(mdf_impl *impl)
{
    if (impl->opts.margin_left <= 0) {
        return 0;
    }
    return ansi_chart_append_spaces(impl, (size_t)impl->opts.margin_left);
}

static int ansi_chart_append_line_prefix(mdf_impl *impl, size_t *container_cols)
{
    int quote_depth;
    size_t quote_wrap_extra;
    int i;

    *container_cols = 0;
    if (impl->ansi_col > 0) {
        *container_cols = (size_t)impl->ansi_col;
        if (impl->opts.margin_left > 0 && *container_cols >= (size_t)impl->opts.margin_left) {
            *container_cols -= (size_t)impl->opts.margin_left;
        }
        return 0;
    }
    if (ansi_chart_append_line_margin(impl) != 0) {
        return -1;
    }
    quote_depth = impl->quote_depth > 0 ? impl->quote_depth :
                  ((impl->quote_open || impl->quote_wrap_active) ? 1 : 0);
    if (quote_depth > 0) {
        quote_wrap_extra = 0;
        if (!impl->in_pre && impl->ansi_wrap_indent > 0 && impl->ansi_wrap_indent_in_quote) {
            quote_wrap_extra = (size_t)impl->ansi_wrap_indent;
        }
        if (impl->quote_prefix_indent > 0 &&
            ansi_chart_append_spaces(impl, (size_t)impl->quote_prefix_indent) != 0) {
            return -1;
        }
        for (i = 0; i < quote_depth; i++) {
            if (ansi_chart_append_styled(impl, mdf_theme_quote(impl), ">", 1) != 0) return -1;
            if (ansi_chart_append_spaces(impl, 1) != 0) return -1;
        }
        if (quote_wrap_extra > 0 && ansi_chart_append_spaces(impl, quote_wrap_extra) != 0) {
            return -1;
        }
        *container_cols = (size_t)impl->quote_prefix_indent + ((size_t)quote_depth * 2) + quote_wrap_extra;
    } else if (!impl->in_pre && impl->list_item_open && impl->ansi_wrap_indent > 0) {
        if (ansi_chart_append_spaces(impl, (size_t)impl->ansi_wrap_indent) != 0) {
            return -1;
        }
        *container_cols = (size_t)impl->ansi_wrap_indent;
    }
    return 0;
}

static int ansi_chart_content_width(mdf_impl *impl)
{
    int width;

    width = ansi_content_limit(impl);
    return width > 0 ? width : 80;
}

static int ansi_chart_center_pad(mdf_impl *impl, size_t visible_width)
{
    int width;

    if (impl->chart_suppress_centering) {
        return 0;
    }
    width = ansi_chart_content_width(impl);
    if (width <= 0 || visible_width >= (size_t)width) {
        return 0;
    }
    return (int)(((size_t)width - visible_width) / 2);
}

static int ansi_chart_center_pad_after_prefix(mdf_impl *impl, size_t visible_width, size_t container_cols)
{
    int pad;

    pad = ansi_chart_center_pad(impl, visible_width);
    if (container_cols >= (size_t)pad) {
        return 0;
    }
    return pad - (int)container_cols;
}

static int ansi_chart_clamp_int(int value, int min_value, int max_value)
{
    if (value < min_value) {
        return min_value;
    }
    if (value > max_value) {
        return max_value;
    }
    return value;
}

static void ansi_chart_plot_layout_init(mdf_impl *impl,
                                        const ansi_chart_data *chart,
                                        int vertical_bars,
                                        ansi_chart_plot_layout *layout)
{
    int width;
    size_t content_width;
    size_t target_width;
    size_t max_points;
    size_t plot_width;

    width = ansi_chart_content_width(impl);
    content_width = width > 0 ? (size_t)width : 80;
    memset(layout, 0, sizeof(*layout));
    layout->points = chart->len;
    if (content_width <= 3) {
        layout->points = 1;
    } else if (layout->points + 2 > content_width) {
        max_points = content_width - 2;
        layout->points = max_points > 0 ? max_points : 1;
    }
    if (layout->points == 0) {
        layout->points = 1;
    }
    target_width = (content_width * 3) / 5;
    if (target_width < 12 && content_width >= 12) {
        target_width = 12;
    }
    if (target_width > content_width) {
        target_width = content_width;
    }
    layout->step = 1;
    if (target_width > 2 && layout->points > 0) {
        layout->step = (int)(((target_width - 2) + layout->points - 1) / layout->points);
    }
    if (layout->step < 1) {
        layout->step = 1;
    }
    if (layout->step < 2 && layout->points * 2 + 2 <= content_width) {
        layout->step = 2;
    }
    while (layout->step > 1 && 2 + layout->points * (size_t)layout->step > content_width) {
        layout->step--;
    }
    plot_width = layout->points * (size_t)layout->step;
    layout->bar_width = 1;
    if (vertical_bars && layout->step >= 3) {
        layout->bar_width = ansi_chart_clamp_int((layout->step + 1) / 2, 1, 6);
    }
    layout->visible_width = 2 + plot_width;
    layout->height = ansi_chart_clamp_int((int)(layout->visible_width / 4), 6, 16);
    layout->pad = ansi_chart_center_pad(impl, layout->visible_width);
    layout->show_labels = layout->step > 1 && layout->points <= 12;
}

static int ansi_chart_format_number(char *buf, size_t cap, double value)
{
    int n;

    if (cap == 0) {
        return -1;
    }
    if (value <= (double)LONG_MAX && value == (double)(long)value) {
        n = snprintf(buf, cap, "%ld", (long)value);
    } else if (value > (double)LONG_MAX) {
        n = snprintf(buf, cap, "%.6g", value);
    } else {
        n = snprintf(buf, cap, "%.2f", value);
    }
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}

static size_t ansi_chart_number_width(double value)
{
    char buf[64];
    int n;

    n = ansi_chart_format_number(buf, sizeof(buf), value);
    return n > 0 ? (size_t)n : 1;
}

static size_t ansi_chart_label_bytes_for_cols(const char *src, size_t len, size_t max_cols, size_t *out_cols)
{
    size_t i;
    size_t cols;
    size_t adv;
    size_t w;
    unsigned long cp;

    i = 0;
    cols = 0;
    while (i < len) {
        adv = utf8_decode_codepoint(src + i, len - i, &cp);
        if (adv == 0) {
            break;
        }
        w = utf8_display_width(cp);
        if (cols + w > max_cols) {
            break;
        }
        cols += w;
        i += adv;
    }
    if (out_cols != NULL) {
        *out_cols = cols;
    }
    return i;
}

static int ansi_chart_append_number(mdf_impl *impl, double value)
{
    char buf[64];
    int n;

    n = ansi_chart_format_number(buf, sizeof(buf), value);
    if (n < 0) return -1;
    return mdf_emit_buffer_append(impl, buf, (size_t)n);
}

static double ansi_chart_scaled_total(const ansi_chart_data *chart)
{
    size_t i;
    double total;

    if (chart->max <= 0.0) {
        return 0.0;
    }
    total = 0.0;
    for (i = 0; i < chart->len; i++) {
        total += chart->rows[i].value / chart->max;
    }
    return total;
}

static double ansi_chart_percent_value(const ansi_chart_data *chart, double value)
{
    double total;
    double percent;

    total = ansi_chart_scaled_total(chart);
    if (total <= 0.0 || chart->max <= 0.0) {
        return 0.0;
    }
    percent = ((value / chart->max) * 100.0) / total;
    if (!isfinite(percent)) {
        return 0.0;
    }
    return percent;
}

static int ansi_chart_append_percent(mdf_impl *impl, const ansi_chart_data *chart, double value, const char *style)
{
    char buf[64];
    int n;

    n = sprintf(buf, " %.1f%%", ansi_chart_percent_value(chart, value));
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        return -1;
    }
    return ansi_chart_append_styled(impl, style, buf, (size_t)n);
}

static size_t ansi_chart_percent_width(const ansi_chart_data *chart, double value)
{
    char buf[64];
    int n;

    n = snprintf(buf, sizeof(buf), " %.1f%%", ansi_chart_percent_value(chart, value));
    return n > 0 ? (size_t)n : 1;
}

static double ansi_chart_bucket_value(const ansi_chart_data *chart, size_t index, size_t points)
{
    size_t start;
    size_t end;
    size_t i;
    double max;

    if (chart->len == 0) {
        return 0.0;
    }
    if (points == 0 || points >= chart->len) {
        return chart->rows[index].value;
    }
    start = (index * chart->len) / points;
    end = ((index + 1) * chart->len) / points;
    if (end <= start) {
        end = start + 1;
    }
    if (end > chart->len) {
        end = chart->len;
    }
    max = chart->rows[start].value;
    for (i = start + 1; i < end; i++) {
        if (chart->rows[i].value > max) {
            max = chart->rows[i].value;
        }
    }
    return max;
}

static size_t ansi_chart_bucket_label_index(const ansi_chart_data *chart, size_t index, size_t points)
{
    if (points == 0 || points >= chart->len) {
        return index;
    }
    return (index * chart->len) / points;
}

static int ansi_chart_append_tick_label(mdf_impl *impl, const ansi_chart_row *row)
{
    size_t i;
    size_t start;

    if (row->label_len == 0) {
        return ansi_chart_append_spaces(impl, 1);
    }
    i = row->label_len;
    while (i > 0 && (row->label[i - 1] == ' ' || row->label[i - 1] == '\t')) {
        i--;
    }
    while (i > 0 && (row->label[i - 1] & 0xc0) == 0x80) {
        i--;
    }
    if (i == 0) {
        return ansi_chart_append_spaces(impl, 1);
    }
    start = i - 1;
    while (start > 0 && (row->label[start] & 0xc0) == 0x80) {
        start--;
    }
    return ansi_chart_append_styled(impl, "", row->label + start, i - start);
}

static int ansi_chart_append_centered_tick_slot(mdf_impl *impl, const ansi_chart_row *row, int step, int mark_width)
{
    int mark_left;
    int label_col;
    size_t label_bytes;
    size_t label_cols;
    size_t left;
    size_t right;

    if (step <= 1) {
        return ansi_chart_append_tick_label(impl, row);
    }
    label_bytes = ansi_chart_label_bytes_for_cols(row->label,
                                                   row->label_len,
                                                   (size_t)step,
                                                   &label_cols);
    /* A vertical label is useful only when it fits within its own bar slot:
     * print and center the whole label in that case. Dense charts retain the
     * one-grapheme tick below so adjacent labels cannot overlap. */
    if (label_bytes == row->label_len && label_cols > 0 && label_cols <= (size_t)step) {
        left = ((size_t)step - label_cols) / 2;
        right = (size_t)step - label_cols - left;
        if (left > 0 && ansi_chart_append_spaces(impl, left) != 0) return -1;
        if (ansi_chart_append_styled(impl, "", row->label, label_bytes) != 0) return -1;
        if (right > 0 && ansi_chart_append_spaces(impl, right) != 0) return -1;
        return 0;
    }
    if (mark_width < 1) {
        mark_width = 1;
    }
    if (mark_width > step) {
        mark_width = step;
    }
    mark_left = (step - mark_width) / 2;
    label_col = mark_left + ((mark_width - 1) / 2);
    if (label_col > 0 && ansi_chart_append_spaces(impl, (size_t)label_col) != 0) return -1;
    if (ansi_chart_append_tick_label(impl, row) != 0) return -1;
    if (step - label_col - 1 > 0 &&
        ansi_chart_append_spaces(impl, (size_t)(step - label_col - 1)) != 0) return -1;
    return 0;
}

static int ansi_chart_commit_line(mdf_impl *impl, mdf_sink *sink)
{
    if (mdf_emit_buffer_append_cstr(impl, "\n") != 0) return -1;
    if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    impl->ansi_col = 0;
    impl->ansi_soft_wrap_line = 0;
    impl->ansi_prev_char = '\n';
    return 0;
}

static void ansi_chart_trim_trailing_spaces(mdf_impl *impl)
{
    while (impl->emit_len > 0 && impl->emit_buf[impl->emit_len - 1] == ' ') {
        impl->emit_len--;
    }
}

static int ansi_chart_emit_empty(mdf_impl *impl, mdf_sink *sink)
{
    size_t container_cols;

    if (mdf_emit_buffer_reset(impl) != 0) return -1;
    if (ansi_chart_append_line_prefix(impl, &container_cols) != 0) return -1;
    if (ansi_chart_append_styled(impl, mdf_theme_table_wire(impl), "chart: no data", 14) != 0) return -1;
    return ansi_chart_commit_line(impl, sink);
}

static int ansi_chart_emit_horizontal(mdf_impl *impl, mdf_sink *sink, const ansi_chart_data *chart, int flags)
{
    size_t i;
    size_t j;
    size_t label_len;
    size_t label_width;
    size_t bar_width;
    size_t filled;
    int width;
    size_t target_width;
    size_t reserve;
    const char *mark_style;
    int show_percentage;

    show_percentage = (flags & MDF_CHART_FLAG_DISABLE_PERCENTAGE) == 0;
    width = ansi_chart_content_width(impl);
    target_width = ((size_t)width * 3) / 5;
    if (target_width < 12 && width >= 12) {
        target_width = 12;
    }
    if (target_width < 1) {
        target_width = 1;
    }
    if (target_width > (size_t)width) {
        target_width = (size_t)width;
    }
    reserve = 1;
    for (i = 0; i < chart->len; i++) {
        size_t row_reserve;

        row_reserve = 1 +
                      ansi_chart_number_width(chart->rows[i].value);
        if (show_percentage) {
            row_reserve += ansi_chart_percent_width(chart, chart->rows[i].value);
        }
        if (row_reserve > reserve) {
            reserve = row_reserve;
        }
    }
    label_width = chart->label_width;
    if (width > 0 && label_width > target_width / 3) {
        label_width = target_width / 3;
    }
    if (label_width < 1) {
        label_width = 1;
    }
    while (label_width > 1 && label_width + 3 + 1 + reserve > target_width) {
        label_width--;
    }
    if (target_width > label_width + reserve + 3) {
        bar_width = target_width - label_width - reserve - 3;
    } else {
        bar_width = 1;
    }
    for (i = 0; i < chart->len; i++) {
        size_t label_cols;
        size_t container_cols;

        label_len = ansi_chart_label_bytes_for_cols(chart->rows[i].label,
                                                    chart->rows[i].label_len,
                                                    label_width,
                                                    &label_cols);
        filled = chart->max > 0.0 ? (size_t)((chart->rows[i].value / chart->max) * (double)bar_width + 0.5) : 0;
        if (filled == 0 && chart->rows[i].value > 0.0) {
            filled = 1;
        }
        if (filled > bar_width) {
            filled = bar_width;
        }
        mark_style = ansi_chart_mark_style(impl, i, flags);
        if (mdf_emit_buffer_reset(impl) != 0) return -1;
        if (ansi_chart_append_line_prefix(impl, &container_cols) != 0) return -1;
        if (ansi_chart_append_spaces(impl, (size_t)ansi_chart_center_pad_after_prefix(impl, label_width + 3 + bar_width + reserve, container_cols)) != 0) return -1;
        if (ansi_chart_append_styled(impl, mark_style, chart->rows[i].label, label_len) != 0) return -1;
        if (ansi_chart_append_spaces(impl, label_width - label_cols) != 0) return -1;
        if (ansi_chart_append_styled(impl, mdf_theme_table_wire(impl), " │ ", strlen(" │ ")) != 0) return -1;
        for (j = 0; j < filled; j++) {
            if (ansi_chart_append_styled(impl, mark_style, "█", strlen("█")) != 0) return -1;
        }
        if (ansi_chart_append_spaces(impl, bar_width - filled + 1) != 0) return -1;
        if (ansi_chart_append_style(impl, mark_style) != 0) return -1;
        if (ansi_chart_append_number(impl, chart->rows[i].value) != 0) return -1;
        if (ansi_chart_append_reset(impl) != 0) return -1;
        if (show_percentage && ansi_chart_append_percent(impl, chart, chart->rows[i].value, mark_style) != 0) return -1;
        if (ansi_chart_commit_line(impl, sink) != 0) return -1;
    }
    return 0;
}

static int ansi_chart_emit_vertical(mdf_impl *impl, mdf_sink *sink, const ansi_chart_data *chart, int flags)
{
    int row;
    size_t source_i;
    size_t i;
    int j;
    int slot_left;
    int slot_right;
    int level;
    int tick_row;
    double value;
    double tick_value;
    size_t tick_width;
    size_t plot_width;
    ansi_chart_plot_layout layout;
    const char *mark_style;

    ansi_chart_plot_layout_init(impl, chart, 1, &layout);
    plot_width = layout.points * (size_t)layout.step;
    layout.scale_width = ansi_chart_number_width(chart->max);
    tick_width = ansi_chart_number_width(chart->max / 2.0);
    if (tick_width > layout.scale_width) {
        layout.scale_width = tick_width;
    }
    tick_width = ansi_chart_number_width(0.0);
    if (tick_width > layout.scale_width) {
        layout.scale_width = tick_width;
    }
    layout.visible_width = layout.scale_width + 3 + plot_width;
    layout.pad = ansi_chart_center_pad(impl, layout.visible_width);
    for (row = layout.height; row >= 1; row--) {
        size_t container_cols;

        if (mdf_emit_buffer_reset(impl) != 0) return -1;
        if (ansi_chart_append_line_prefix(impl, &container_cols) != 0) return -1;
        if (ansi_chart_append_spaces(impl, (size_t)ansi_chart_center_pad_after_prefix(impl, layout.visible_width, container_cols)) != 0) return -1;
        tick_row = row == layout.height || row == ((layout.height + 1) / 2);
        if (tick_row) {
            tick_value = row == layout.height ? chart->max : chart->max / 2.0;
            tick_width = ansi_chart_number_width(tick_value);
            if (layout.scale_width > tick_width &&
                ansi_chart_append_spaces(impl, layout.scale_width - tick_width) != 0) return -1;
            if (ansi_chart_append_number(impl, tick_value) != 0) return -1;
            if (ansi_chart_append_styled(impl, mdf_theme_table_wire(impl), " ┤ ", strlen(" ┤ ")) != 0) return -1;
        } else {
            if (ansi_chart_append_spaces(impl, layout.scale_width) != 0) return -1;
            if (ansi_chart_append_styled(impl, mdf_theme_table_wire(impl), " │ ", strlen(" │ ")) != 0) return -1;
        }
        for (i = 0; i < layout.points; i++) {
            value = ansi_chart_bucket_value(chart, i, layout.points);
            level = chart->max > 0.0 ? (int)((value / chart->max) * (double)layout.height + 0.5) : 0;
            if (level == 0 && value > 0.0) {
                level = 1;
            }
            mark_style = ansi_chart_mark_style(impl, i, flags);
            slot_left = (layout.step - layout.bar_width) / 2;
            slot_right = layout.step - slot_left - layout.bar_width;
            if (slot_left > 0 && ansi_chart_append_spaces(impl, (size_t)slot_left) != 0) return -1;
            if (level >= row) {
                for (j = 0; j < layout.bar_width; j++) {
                    if (ansi_chart_append_styled(impl, mark_style, "█", strlen("█")) != 0) return -1;
                }
            } else if (ansi_chart_append_spaces(impl, (size_t)layout.bar_width) != 0) return -1;
            if (slot_right > 0 && ansi_chart_append_spaces(impl, (size_t)slot_right) != 0) return -1;
        }
        if (ansi_chart_commit_line(impl, sink) != 0) return -1;
    }
    if (mdf_emit_buffer_reset(impl) != 0) return -1;
    {
        size_t container_cols;

        if (ansi_chart_append_line_prefix(impl, &container_cols) != 0) return -1;
        if (ansi_chart_append_spaces(impl, (size_t)ansi_chart_center_pad_after_prefix(impl, layout.visible_width, container_cols)) != 0) return -1;
    }
    if (layout.scale_width > 1 && ansi_chart_append_spaces(impl, layout.scale_width - 1) != 0) return -1;
    if (ansi_chart_append_number(impl, 0.0) != 0) return -1;
    if (ansi_chart_append_styled(impl, mdf_theme_table_wire(impl), " ", 1) != 0) return -1;
    if (ansi_chart_append_styled(impl, mdf_theme_table_wire(impl), "└", strlen("└")) != 0) return -1;
    for (i = 0; i <= plot_width; i++) {
        if (ansi_chart_append_styled(impl, mdf_theme_table_wire(impl), "─", strlen("─")) != 0) return -1;
    }
    if (ansi_chart_commit_line(impl, sink) != 0) return -1;
    if (layout.show_labels) {
        size_t container_cols;

        if (mdf_emit_buffer_reset(impl) != 0) return -1;
        if (ansi_chart_append_line_prefix(impl, &container_cols) != 0) return -1;
        if (ansi_chart_append_spaces(impl, (size_t)ansi_chart_center_pad_after_prefix(impl, layout.visible_width, container_cols)) != 0) return -1;
        if (ansi_chart_append_spaces(impl, layout.scale_width + 3) != 0) return -1;
        for (i = 0; i < layout.points; i++) {
            source_i = ansi_chart_bucket_label_index(chart, i, layout.points);
            if (ansi_chart_append_centered_tick_slot(impl, &chart->rows[source_i], layout.step, layout.bar_width) != 0) return -1;
        }
        ansi_chart_trim_trailing_spaces(impl);
        return ansi_chart_commit_line(impl, sink);
    }
    return 0;
}

static int ansi_chart_append_tile_spaces(mdf_impl *impl, const char *style, size_t count)
{
    while (count > 0) {
        if (ansi_chart_append_tile_fill(impl, style) != 0) return -1;
        count--;
    }
    return 0;
}

static int ansi_chart_append_tile_text(mdf_impl *impl, const char *style, const char *text, size_t width)
{
    size_t len;
    size_t left;
    size_t right;

    len = strlen(text);
    if (len > width) {
        return ansi_chart_append_tile_spaces(impl, style, width);
    }
    left = (width - len) / 2;
    right = width - len - left;
    if (ansi_chart_append_tile_spaces(impl, style, left) != 0) return -1;
    if (ansi_chart_append_tile_segment(impl, style, text, len) != 0) return -1;
    if (ansi_chart_append_tile_spaces(impl, style, right) != 0) return -1;
    return 0;
}

static int ansi_chart_emit_tile_row(mdf_impl *impl,
                                    const ansi_chart_data *chart,
                                    size_t tile_width,
                                    int flags,
                                    int text_mode)
{
    size_t i;
    size_t start;
    double seen_scaled;
    double scaled_total;

    start = 0;
    seen_scaled = 0.0;
    scaled_total = ansi_chart_scaled_total(chart);
    for (i = 0; i < chart->len; i++) {
        size_t end;
        size_t seg_width;
        const char *style;
        char text[96];
        int n;

        if (chart->max > 0.0) {
            seen_scaled += chart->rows[i].value / chart->max;
        }
        if (scaled_total <= 0.0) {
            end = start;
        } else if (i + 1 == chart->len) {
            end = tile_width;
        } else {
            end = (size_t)((seen_scaled / scaled_total) * (double)tile_width + 0.5);
        }
        if (end < start) {
            end = start;
        }
        if (end == start && chart->rows[i].value > 0.0 && start < tile_width) {
            end = start + 1;
        }
        seg_width = end - start;
        style = ansi_chart_mark_style(impl, i, flags);
        if (text_mode == 0 || seg_width == 0) {
            if (ansi_chart_append_tile_spaces(impl, style, seg_width) != 0) return -1;
        } else {
            if (text_mode == 1) {
                n = snprintf(text, sizeof(text), "%s", chart->rows[i].label);
            } else {
                n = snprintf(text, sizeof(text), "%.1f%%", ansi_chart_percent_value(chart, chart->rows[i].value));
            }
            if (n < 0 || (size_t)n >= sizeof(text) || (size_t)n > seg_width) {
                if (ansi_chart_append_tile_spaces(impl, style, seg_width) != 0) return -1;
            } else if (ansi_chart_append_tile_text(impl, style, text, seg_width) != 0) {
                return -1;
            }
        }
        start = end;
    }
    return 0;
}

static int ansi_chart_emit_tile_spacer(mdf_impl *impl, mdf_sink *sink)
{
    size_t container_cols;

    if (mdf_emit_buffer_reset(impl) != 0) return -1;
    if (ansi_chart_append_line_prefix(impl, &container_cols) != 0) return -1;
    return ansi_chart_commit_line(impl, sink);
}

static int ansi_chart_tile_legend_fit(const ansi_chart_data *chart, size_t limit, size_t *visible_width)
{
    size_t i;
    size_t used;
    size_t fit;
    char value[64];
    char suffix[32];
    int n;

    used = 0;
    fit = 0;
    for (i = 0; i < chart->len; i++) {
        size_t item_width;
        size_t gap;
        size_t suffix_width;

        n = ansi_chart_format_number(value, sizeof(value), chart->rows[i].value);
        if (n < 0) return -1;
        item_width = 1 + 1 + chart->rows[i].label_len + 1 + (size_t)n;
        gap = used > 0 ? 2 : 0;
        suffix_width = 0;
        if (i + 1 < chart->len) {
            n = snprintf(suffix, sizeof(suffix), " +%lu", (unsigned long)(chart->len - i - 1));
            if (n < 0 || (size_t)n >= sizeof(suffix)) return -1;
            suffix_width = (size_t)n;
        }
        if (used + gap + item_width + suffix_width > limit) {
            break;
        }
        used += gap + item_width;
        fit++;
    }
    if (fit < chart->len) {
        n = snprintf(suffix, sizeof(suffix), " +%lu", (unsigned long)(chart->len - fit));
        if (n < 0 || (size_t)n >= sizeof(suffix)) return -1;
        if (used == 0) {
            if ((size_t)n <= limit) {
                used = (size_t)n;
            }
        } else if (used + (size_t)n <= limit) {
            used += (size_t)n;
        }
    }
    *visible_width = used;
    return (int)fit;
}

static int ansi_chart_emit_tile_legend(mdf_impl *impl,
                                       mdf_sink *sink,
                                       const ansi_chart_data *chart,
                                       size_t tile_width,
                                       int flags)
{
    size_t i;
    size_t legend_width;
    size_t visible_width;
    size_t container_cols;
    int fit;
    int pad;

    legend_width = (size_t)ansi_chart_content_width(impl);
    if (legend_width < 1) {
        legend_width = tile_width;
    }
    if (legend_width < 1) {
        legend_width = 1;
    }
    fit = ansi_chart_tile_legend_fit(chart, legend_width, &visible_width);
    if (fit < 0) return -1;
    if (mdf_emit_buffer_reset(impl) != 0) return -1;
    if (ansi_chart_append_line_prefix(impl, &container_cols) != 0) return -1;
    pad = ansi_chart_center_pad_after_prefix(impl, visible_width, container_cols);
    if (ansi_chart_append_spaces(impl, (size_t)pad) != 0) return -1;
    for (i = 0; i < (size_t)fit; i++) {
        char value[64];
        int n;

        n = ansi_chart_format_number(value, sizeof(value), chart->rows[i].value);
        if (n < 0) return -1;
        if (i > 0 && ansi_chart_append_spaces(impl, 2) != 0) return -1;
        if (ansi_chart_append_styled(impl, ansi_chart_mark_style(impl, i, flags), "■", strlen("■")) != 0) return -1;
        if (ansi_chart_append_spaces(impl, 1) != 0) return -1;
        if (ansi_chart_append_styled(impl, ansi_chart_mark_style(impl, i, flags), chart->rows[i].label, chart->rows[i].label_len) != 0) return -1;
        if (ansi_chart_append_spaces(impl, 1) != 0) return -1;
        if (ansi_chart_append_styled(impl, ansi_chart_mark_style(impl, i, flags), value, (size_t)n) != 0) return -1;
    }
    if ((size_t)fit < chart->len && ((size_t)fit > 0 || visible_width > 0)) {
        char suffix[32];
        int n;

        n = snprintf(suffix, sizeof(suffix), " +%lu", (unsigned long)(chart->len - (size_t)fit));
        if (n < 0 || (size_t)n >= sizeof(suffix)) return -1;
        if (ansi_chart_append_styled(impl, mdf_theme_table_header(impl), suffix, (size_t)n) != 0) return -1;
    }
    return ansi_chart_commit_line(impl, sink);
}

static int ansi_chart_emit_tile(mdf_impl *impl, mdf_sink *sink, const ansi_chart_data *chart, int flags)
{
    size_t tile_width;
    size_t visible_width;
    int pad;
    int row;

    tile_width = (size_t)ansi_chart_content_width(impl);
    if (tile_width > 72) {
        tile_width = 72;
    }
    if (tile_width < 12) {
        tile_width = (size_t)ansi_chart_content_width(impl);
    }
    if (tile_width < 1) {
        tile_width = 1;
    }
    visible_width = tile_width;
    for (row = 1; row <= 2; row++) {
        size_t container_cols;

        if (mdf_emit_buffer_reset(impl) != 0) return -1;
        if (ansi_chart_append_line_prefix(impl, &container_cols) != 0) return -1;
        pad = ansi_chart_center_pad_after_prefix(impl, visible_width, container_cols);
        if (ansi_chart_append_spaces(impl, (size_t)pad) != 0) return -1;
        if (ansi_chart_emit_tile_row(impl, chart, tile_width, flags, row) != 0) return -1;
        if (ansi_chart_commit_line(impl, sink) != 0) return -1;
    }
    if (ansi_chart_emit_tile_spacer(impl, sink) != 0) return -1;
    if (ansi_chart_emit_tile_legend(impl, sink, chart, tile_width, flags) != 0) return -1;
    return 0;
}

int ansi_write_chart_token(mdf_impl *impl, mdf_sink *sink, const mdf_token *token)
{
    ansi_chart_data chart;
    int kind;
    int rc;

    if (ansi_flush_pre_code_if_active(impl, sink) != 0) return -1;
    if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
    if (ansi_flush_word(impl, sink) != 0) return -1;
    if (ansi_flush_pending_breaks(impl, sink) != 0) return -1;
    if (impl->format == MDF_FORMAT_ANSI &&
        impl->ansi_col > ansi_current_rendered_prefix_width(impl)) {
        impl->ansi_pending_space = 0;
        impl->ansi_pending_space_no_split = 0;
        impl->ansi_pending_space_plain = 0;
        if (ansi_write_newline(impl, sink) != 0) return -1;
    } else if (ansi_flush_pending_space(impl, sink) != 0) {
        return -1;
    }
    if (ansi_chart_parse(impl, token->text, token->len, &chart) != 0) return -1;
    ansi_chart_sort(&chart, token->level);
    if (chart.len == 0) {
        rc = ansi_chart_emit_empty(impl, sink);
        ansi_chart_free(impl, &chart);
        ansi_raise_pending_breaks(impl, 1);
        return rc;
    }
    kind = token->level & MDF_CHART_KIND_MASK;
    if (kind == MDF_CHART_KIND_VERTICAL_BAR) {
        rc = ansi_chart_emit_vertical(impl, sink, &chart, token->level);
    } else if (kind == MDF_CHART_KIND_TILE) {
        rc = ansi_chart_emit_tile(impl, sink, &chart, token->level);
    } else {
        rc = ansi_chart_emit_horizontal(impl, sink, &chart, token->level);
    }
    ansi_chart_free(impl, &chart);
    ansi_raise_pending_breaks(impl, 1);
    return rc;
}

static int ansi_process_literal_text(mdf_renderer *self, mdf_sink *sink, const char *data, size_t len)
{
    mdf_impl *impl;
    mdf_token newline;
    size_t i;

    impl = (mdf_impl *)self->impl;
    memset(&newline, 0, sizeof(newline));
    newline.type = MDF_TOKEN_NEWLINE;
    for (i = 0; i < len; i++) {
        if (impl->ansi_punct_pending != ANSI_PUNCT_NONE) {
            int consumed;

            consumed = ansi_resolve_pending_punctuation(impl, sink, data[i], 1);
            if (consumed < 0) return -1;
            if (consumed) continue;
        }
        if (data[i] == '\n') {
            if (ansi_write_token(self, &newline, sink) != 0) return -1;
        } else {
            if (ansi_write_visible_char(impl, sink, data[i]) != 0) return -1;
            if (!impl->word.truncated && impl->word.len > 0) impl->word.escaped_tail = data[i] == '\\';
        }
    }
    return 0;
}

int ansi_write_token(mdf_renderer *self, const mdf_token *token, mdf_sink *sink)
{
    mdf_impl *impl;
    int i;
    int handled;
    int prior_quote_prefix_indent;
    int was_quote_open;
    int preflight;

    impl = (mdf_impl *)self->impl;
    preflight = ansi_prepare_for_token(impl, sink, token);
    if (preflight != 0) {
        return preflight < 0 ? -1 : 0;
    }
    prior_quote_prefix_indent = 0;
    was_quote_open = 0;
    switch (token->type) {
    case MDF_TOKEN_TEXT:
    case MDF_TOKEN_SPACE:
    case MDF_TOKEN_CODE_TEXT:
    case MDF_TOKEN_LITERAL_TEXT:
        if (ansi_flush_pending_list_marker_if_any(impl, sink) != 0) return -1;
        if (impl->suppress_list_hardbreak_space) {
            impl->suppress_list_hardbreak_space = 0;
            if (token->type == MDF_TOKEN_SPACE) {
                return 0;
            }
        }
        if (!impl->quote_open && !impl->pending_quote_end) {
            impl->quote_prefix_indent = 0;
        }
        if (ansi_flush_pending_breaks(impl, sink) != 0) return -1;
        if (!impl->heading_open && !impl->list_item_open && !impl->quote_open && !impl->in_pre) {
            impl->in_paragraph = 1;
        }
        if (token->type == MDF_TOKEN_CODE_TEXT) {
            if (impl->in_pre && impl->opts.width > 0) {
                /* A structural prefix arrives separately from the code.
                 * Manual CODE_TEXT is literal regardless of token level. */
                if (impl->pre_code_quote_remaining && !impl->pre_code_len &&
                    impl->pre_code_quote_remaining >= (size_t)ansi_pre_code_content_limit(impl))
                    return ansi_pre_code_quote_line(impl, sink);
                return ansi_feed_pre_code(impl, sink, token->text, token->len);
            }
            if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
            if (ansi_flush_pending_space(impl, sink) != 0) return -1;
            if (impl->in_pre && ansi_emit_pre_code_indent(impl, sink) != 0) return -1;
            if (impl->in_pre && impl->code_style_open && token->len > 0 && token->text[0] == ' ' &&
                (impl->ansi_prev_char == '-' || impl->ansi_prev_char == '#')) {
                if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
                impl->code_style_open = 0;
            }
            if (impl->in_pre && MDF_ANSI_STYLED(impl)) {
                if (!impl->code_style_open) {
                    if (mdf_emit_cstr(impl, sink, mdf_theme_code_block(impl)) != 0) return -1;
                    impl->code_style_open = 1;
                }
            }
            impl->ansi_pending_space = 0;
            impl->ansi_pending_space_no_split = 0;
            impl->ansi_pending_space_plain = 0;
            if (mdf_emit_all(impl, sink, token->text, token->len) != 0) return -1;
            for (i = 0; i < (int)token->len; i++) {
                if (!utf8_continuation_byte(token->text[i])) {
                    impl->ansi_col++;
                }
                impl->ansi_prev_char = token->text[i];
            }
            return 0;
        }
        if (token->type == MDF_TOKEN_LITERAL_TEXT)
            return ansi_process_literal_text(self, sink, token->text, token->len);
        return ansi_process_text(impl, sink, token->text, token->len, 0);
    case MDF_TOKEN_NEWLINE:
        if (ansi_flush_pending_list_marker_if_any(impl, sink) != 0) return -1;
        if (token->level < 0 && impl->list_item_open && !impl->in_pre) {
            return 0;
        }
        /* Only a span with content can continue across a newline. A
         * dangling opening run must precede the line break literally. */
        if (impl->inline_mode == 5 && !impl->in_pre &&
            (impl->inline_emph_streaming || impl->ansi_escape_pending)) {
            return ansi_handle_token_newline(impl, sink);
        }
        if (ansi_flush_pre_code_if_active(impl, sink) != 0) return -1;
        if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
        if (impl->code_style_open) {
            if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            impl->code_style_open = 0;
        }
        return ansi_handle_token_newline(impl, sink);
    case MDF_TOKEN_PARAGRAPH_END:
        return ansi_end_paragraph(impl, sink);
    case MDF_TOKEN_HEADING_START:
        if (ansi_flush_pre_code_if_active(impl, sink) != 0) return -1;
        if (ansi_flush_pending_breaks(impl, sink) != 0) return -1;
        if (ansi_start_quoted_block(impl, sink) != 0) return -1;
        if (ansi_flush_pending_space(impl, sink) != 0) return -1;
        impl->in_paragraph = 0;
        impl->heading_open = 1;
        impl->heading_level = token->level;
        impl->heading_style_suspended = 0;
        if (ansi_emit_heading_marker(impl, sink, token->level) != 0) return -1;
        if (ansi_write_visible_cstr(impl, sink, " ") != 0) return -1;
        if (ansi_flush_pending_space(impl, sink) != 0) return -1;
        if (MDF_ANSI_STYLED(impl)) {
            if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            impl->heading_style_pending_prefix = 1;
        }
        return 0;
    case MDF_TOKEN_HEADING_END:
        return ansi_finish_heading_end(impl, sink);
    case MDF_TOKEN_BLOCKQUOTE_START:
        if (ansi_flush_pre_code_if_active(impl, sink) != 0) return -1;
        prior_quote_prefix_indent = impl->quote_prefix_indent;
        was_quote_open = impl->quote_open;
        if (impl->pending_quote_paragraph_separator) {
            /* The paragraph break defers the prefix, but each explicit
             * marker still contributes one level to that prefix. */
            impl->quote_depth++;
            impl->pending_quote_paragraph_separator = 2;
            impl->quote_open = 1;
            impl->quote_wrap_active = 1;
            return 0;
        }
        if (impl->pending_quote_end) {
            handled = ansi_handle_pending_quote_block_start(impl, sink, token);
            if (handled != 0) {
                return handled < 0 ? -1 : 0;
            }
        }
        if (ansi_start_quoted_block(impl, sink) != 0) return -1;
        return ansi_begin_blockquote(impl, sink, prior_quote_prefix_indent, was_quote_open);
    case MDF_TOKEN_BLOCKQUOTE_END:
        return ansi_end_blockquote(impl, sink);
    case MDF_TOKEN_LIST_ITEM_START:
        return ansi_start_list_item(impl, sink, token);
    case MDF_TOKEN_LIST_ITEM_END:
        return ansi_finish_list_item(impl, sink);
    case MDF_TOKEN_TASK_UNCHECKED:
        return ansi_write_task_token(impl, sink, token, 0);
    case MDF_TOKEN_TASK_CHECKED:
        return ansi_write_task_token(impl, sink, token, 1);
    case MDF_TOKEN_CODE_BLOCK_START:
        if (ansi_flush_pre_code_if_active(impl, sink) != 0) return -1;
        if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
        if (ansi_flush_word(impl, sink) != 0) return -1;
        if (ansi_flush_pending_breaks(impl, sink) != 0) return -1;
        ansi_pre_code_reset_line_state(impl);
        /* Indented code has already consumed its structural markers. */
        if (token->level > 0 && ansi_start_quoted_block(impl, sink) != 0) return -1;
        /* A fresh quote has already emitted the marker on this line.
         * A continued paragraph still needs a newline and the full raw
         * code prefix. Remember the distinction even on narrow screens. */
        impl->pre_code_quote_emitted = impl->quote_open && impl->ansi_pending_space &&
                                       !impl->ansi_pending_space_plain && impl->ansi_prev_char == '>';
        if ((impl->quote_open && impl->ansi_pending_space && impl->ansi_pending_space_plain) ||
            (impl->pre_code_quote_emitted && ansi_pre_code_quote_fills_line(impl)) ||
            (impl->list_item_open && impl->ansi_col > ansi_current_rendered_prefix_width(impl)) ||
            (impl->opts.width > 0 && impl->ansi_col && !ansi_pre_code_content_limit(impl))) {
            if (ansi_write_newline(impl, sink) != 0) return -1;
        }
        impl->in_pre = 1;
        return 0;
    case MDF_TOKEN_CODE_BLOCK_END:
        if (ansi_flush_pre_code_buffer(impl, sink) != 0) return -1;
        if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
        if (impl->code_style_open) {
            if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            impl->code_style_open = 0;
        }
        impl->in_pre = 0;
        ansi_pre_code_reset_line_state(impl);
        ansi_raise_pending_breaks(impl, 1);
        return 0;
    case MDF_TOKEN_THEMATIC_BREAK:
        if (ansi_flush_pre_code_if_active(impl, sink) != 0) return -1;
        return ansi_flush_word(impl, sink);
    case MDF_TOKEN_CHART_BLOCK:
        return ansi_write_chart_token(impl, sink, token);
    case MDF_TOKEN_DOCUMENT_END:
        if (ansi_flush_pre_code_if_active(impl, sink) != 0) return -1;
        if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
        return ansi_finish_document_end(impl, sink);
    }
    return 0;
}

/* A chart is a complete aggregate decision; ordinary text is forwarded as
 * visible input runs and never copied into a second token-sized buffer. */
static mdf_status ansi_plain_token_consume(void *userdata, const char *data, size_t len)
{
    mdf_impl *impl;
    char *next;
    size_t need;
    size_t cap;

    impl = (mdf_impl *)userdata;
    if (len > (size_t)-1 - impl->plain_token_input_len) return MDF_ERROR_NOMEM;
    need = impl->plain_token_input_len + len;
    if (need > impl->plain_token_input_cap) {
        cap = impl->plain_token_input_cap > 0 ? impl->plain_token_input_cap : 128;
        while (cap < need) {
            if (cap > (size_t)-1 / 2) {
                cap = need;
                break;
            }
            cap *= 2;
        }
        next = (char *)mdf_realloc_mem(&impl->allocator, impl->plain_token_input,
                                       impl->plain_token_input_cap, cap);
        if (next == NULL) return MDF_ERROR_NOMEM;
        impl->plain_token_input = next;
        impl->plain_token_input_cap = cap;
    }
    memcpy(impl->plain_token_input + impl->plain_token_input_len, data, len);
    impl->plain_token_input_len = need;
    return MDF_OK;
}

typedef struct ansi_plain_input {
    mdf_renderer *renderer;
    mdf_sink *sink;
    const mdf_token *token;
} ansi_plain_input;

static mdf_status ansi_plain_stream_consume(void *userdata, const char *data, size_t len)
{
    ansi_plain_input *input;
    mdf_token visible;

    input = (ansi_plain_input *)userdata;
    visible = *input->token;
    visible.text = data;
    visible.len = len;
    return ansi_write_token(input->renderer, &visible, input->sink) == 0 ? MDF_OK : MDF_ERROR_IO;
}

static mdf_status ansi_plain_newline_consume(void *userdata, const char *data, size_t len)
{
    ansi_plain_input *input;
    mdf_token visible;

    input = (ansi_plain_input *)userdata;
    visible = *input->token;
    visible.text = data;
    visible.len = len;
    /* A retained C2 lead precedes the newline as text, not as a second
     * newline token. The original newline metadata remains intact. */
    if (len != 1 || data[0] != '\n') visible.type = MDF_TOKEN_TEXT;
    return ansi_write_token(input->renderer, &visible, input->sink) == 0 ? MDF_OK : MDF_ERROR_IO;
}

static int ansi_finish_plain_tokens(mdf_renderer *self, mdf_sink *sink)
{
    mdf_impl *impl;
    mdf_token token;
    ansi_plain_input input;

    impl = (mdf_impl *)self->impl;
    memset(&token, 0, sizeof(token));
    token.type = MDF_TOKEN_TEXT;
    input.renderer = self;
    input.sink = sink;
    input.token = &token;
    return mdf_plain_filter_finish(&impl->plain_tokens, ansi_plain_stream_consume, &input) == MDF_OK ? 0 : -1;
}

static int ansi_write_plain_token(mdf_renderer *self, const mdf_token *token, mdf_sink *sink)
{
    mdf_impl *impl;
    mdf_token normalized;
    ansi_plain_input input;
    size_t i;
    unsigned char byte;
    int needed;

    impl = (mdf_impl *)self->impl;
    if (token->type == MDF_TOKEN_DOCUMENT_END && ansi_finish_plain_tokens(self, sink) != 0) return -1;
    if (token->type == MDF_TOKEN_NEWLINE &&
        (impl->plain_tokens.mode || impl->plain_tokens.pending_c2 || impl->plain_tokens.utf8_left)) {
        input.renderer = self;
        input.sink = sink;
        input.token = token;
        return mdf_plain_filter_feed(&impl->plain_tokens, "\n", 1,
                                     ansi_plain_newline_consume, &input) == MDF_OK ? 0 : -1;
    }
    if (token->text == NULL || token->len == 0) return ansi_write_token(self, token, sink);
    needed = impl->plain_tokens.mode || impl->plain_tokens.pending_c2 || impl->plain_tokens.utf8_left;
    for (i = 0; !needed && i < token->len; i++) {
        byte = (unsigned char)token->text[i];
        needed = byte == 0x1b || byte == 7 || byte == 0x18 || byte == 0x1a || byte >= 0x80;
    }
    if (!needed) return ansi_write_token(self, token, sink);
    if (token->type == MDF_TOKEN_TEXT || token->type == MDF_TOKEN_SPACE ||
        token->type == MDF_TOKEN_CODE_TEXT || token->type == MDF_TOKEN_LITERAL_TEXT) {
        input.renderer = self;
        input.sink = sink;
        input.token = token;
        return mdf_plain_filter_feed(&impl->plain_tokens, token->text, token->len,
                                     ansi_plain_stream_consume, &input) == MDF_OK ? 0 : -1;
    }
    impl->plain_token_input_len = 0;
    if (mdf_plain_filter_feed(&impl->plain_tokens, token->text, token->len,
                              ansi_plain_token_consume, impl) != MDF_OK) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    normalized = *token;
    normalized.text = impl->plain_token_input;
    normalized.len = impl->plain_token_input_len;
    return ansi_write_token(self, &normalized, sink);
}

mdf_status mdf_renderer_write_token_internal(mdf_renderer *self, const mdf_token *token, mdf_sink *sink)
{
    mdf_impl *impl;
    int rc;

    impl = mdf_renderer_require_sink(self, sink, "write_token requires renderer, token, and sink");
    if (impl == NULL || token == NULL) {
        if (impl == NULL) {
            return MDF_ERROR_INVALID;
        }
        mdf_set_error(self, "write_token requires renderer, token, and sink");
        return MDF_ERROR_INVALID;
    }
    if (impl->incremental_state == MDF_INCREMENTAL_FAILED) {
        mdf_set_error(self, "rendering requires reset after a failed reflow");
        return MDF_ERROR_INVALID;
    }
    if (mdf_token_has_missing_text(token)) {
        mdf_set_error(self, "text token missing text");
        return MDF_ERROR_INVALID;
    }
    if (impl->format == MDF_FORMAT_HTML_DECK) {
        mdf_set_error(self, "deck renderers do not support token streaming");
        return MDF_ERROR_INVALID;
    }
    if (token->type == MDF_TOKEN_LITERAL_TEXT) {
        if (token->len == 0) return MDF_OK;
        if (impl->inline_emph_pending || !ansi_inline_boundary_ready(impl, 1)) {
            mdf_set_error(self, "literal text requires closed inline Markdown syntax");
            return MDF_ERROR_INVALID;
        }
    }
    if (impl->format == MDF_FORMAT_HTML) rc = html_write_token(self, token, sink);
    else if (impl->opts.ansi_mode == MDF_ANSI_OFF) rc = ansi_write_plain_token(self, token, sink);
    else rc = ansi_write_token(self, token, sink);
    if (rc != 0 || impl->word_error != MDF_OK) {
        return mdf_renderer_fail_from_impl(self, impl, "sink write failed");
    }
    return MDF_OK;
}

mdf_status mdf_renderer_begin_internal(mdf_renderer *self, mdf_sink *sink)
{
    mdf_impl *impl;

    impl = mdf_renderer_require_sink(self, sink, "begin requires renderer and sink");
    if (impl == NULL) {
        return MDF_ERROR_INVALID;
    }
    if (impl->incremental_state == MDF_INCREMENTAL_FAILED) {
        mdf_set_error(self, "rendering requires reset after a failed reflow");
        return MDF_ERROR_INVALID;
    }
    if (impl->format == MDF_FORMAT_HTML_DECK) {
        mdf_set_error(self, "deck renderers do not support token streaming");
        return MDF_ERROR_INVALID;
    }
    if (impl->format == MDF_FORMAT_HTML && !impl->html_open && html_start(self, sink) != 0) {
        return mdf_renderer_fail_from_impl(self, impl, "sink write failed");
    }
    return MDF_OK;
}

static mdf_status html_renderer_finish_flush_ansi_tail(mdf_renderer *self, mdf_impl *impl, mdf_sink *sink)
{
    if (!(impl->ansi_col > 0 || impl->ansi_pending_space || impl->word.len > 0 ||
          impl->ansi_escape_pending || impl->inline_emph_pending)) {
        return MDF_OK;
    }
    if (html_bridge_run_ansi_newline(self, sink) != 0) {
        return mdf_renderer_fail_sink_write(self);
    }
    return MDF_OK;
}

static mdf_status html_renderer_finish_flush_pending_lines(mdf_renderer *self,
                                                           mdf_impl *impl,
                                                           mdf_sink *sink,
                                                           int *footer_needs_newline)
{
    html_state *state;

    state = html_state_get(impl);
    if (state == NULL) {
        return mdf_renderer_fail_from_impl(self, impl, "out of memory");
    }
    if (state->direct_prefix_open ||
        state->pending_newline ||
        state->line_plain_len > 0 ||
        state->stream_mode != 0) {
        *footer_needs_newline = 1;
    }
    if (state->direct_prefix_open) {
        if (html_direct_close_prefix_line(sink, 1) != 0) {
            return mdf_renderer_fail_sink_write(self);
        }
        state->direct_prefix_open = 0;
    }
    if (state->pending_newline || state->line_plain_len > 0) {
        if (html_flush_pending_lines(self, sink, 1, '\0') != 0) {
            return mdf_renderer_fail_sink_write(self);
        }
    }
    return MDF_OK;
}

mdf_status html_renderer_finish(mdf_renderer *self, mdf_impl *impl, mdf_sink *sink)
{
    int footer_needs_newline;
    mdf_status st;

    if (!impl->html_open && html_start(self, sink) != 0) {
        return mdf_renderer_fail_from_impl(self, impl, "sink write failed");
    }
    footer_needs_newline = !impl->html_body_emitted || impl->html_footer_needs_newline;
    st = html_renderer_finish_flush_ansi_tail(self, impl, sink);
    if (st != MDF_OK) {
        return st;
    }
    st = html_renderer_finish_flush_pending_lines(self, impl, sink, &footer_needs_newline);
    if (st != MDF_OK) {
        return st;
    }
    if (impl->html_fragment) {
        if (footer_needs_newline && mdf_write_cstr(sink, "\n") != 0) {
            return mdf_renderer_fail_sink_write(self);
        }
        return MDF_OK;
    }
    if (mdf_write_cstr(sink, footer_needs_newline ? "\n</main>\n" : "</main>\n") != 0 ||
        html_write_c89_footer(impl, sink) != 0 ||
        mdf_write_cstr(sink, "</body>\n</html>\n") != 0) {
        return mdf_renderer_fail_sink_write(self);
    }
    return MDF_OK;
}
