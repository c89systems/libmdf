#include "render_internal.h"
#include "unicode_classify.h"

#include <float.h>
#include <limits.h>
#include <math.h>

#define ANSI_LINK_LABEL_MAX_NESTING 16
#define ANSI_LINK_LABEL_MAX_FAILED_CODE_SPANS 16
#define ANSI_URI_SCHEME_PENDING_COLON 1
#define ANSI_URI_SCHEME_PENDING_SLASH 2

enum { ANSI_URL_HOST = 1, ANSI_URL_TEXT, ANSI_URL_FIRST_SLASH };

enum ansi_punct_state {
    ANSI_PUNCT_NONE,
    ANSI_PUNCT_QUOTE_ASCII,
    ANSI_PUNCT_SENTENCE,
    ANSI_PUNCT_UTF8_E2,
    ANSI_PUNCT_UTF8_E280,
    ANSI_PUNCT_UTF8_C2
};

static const char *ansi_punct_prefix(int pending)
{
    switch (pending) {
    case ANSI_PUNCT_UTF8_E2: return "\342";
    case ANSI_PUNCT_UTF8_E280: return "\342\200";
    case ANSI_PUNCT_UTF8_C2: return "\302";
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

int ansi_inline_append(mdf_impl *impl, char **buf, size_t *len, size_t *cap, const char *src, size_t n)
{
    char *next;
    size_t new_cap;
    size_t need;

    if (buf == &impl->word.data) {
        if (impl->inline_emph_pending && !impl->inline_emph_after_word)
            return mdf_word_append_after(impl, &impl->word, impl->emph_word.len, src, n);
        return mdf_word_append(impl, &impl->word, src, n);
    }
    if (buf == &impl->emph_word.data) {
        if (impl->inline_emph_after_word)
            return mdf_word_append_after(impl, &impl->emph_word,
                                         impl->word.url_prefix_len + impl->word.len, src, n);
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
static int ansi_inline_emit_pending_emphasis(mdf_impl *impl, mdf_sink *sink, size_t reserve_cols);
static int ansi_finish_url_probe(mdf_impl *impl, mdf_sink *sink, int confirmed);
static int ansi_url_bracket_context(mdf_impl *impl);
static int ansi_process_text(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len, int literal_brackets);
static int ansi_inline_flush_unmatched_nested_emphasis(mdf_impl *impl, mdf_sink *sink);
static int ansi_inline_handle_streamed_emphasis_delim(mdf_impl *impl, mdf_sink *sink);
static int ansi_resolve_url_run(mdf_impl *impl, mdf_sink *sink);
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
static int ansi_pre_code_line_has_only_whitespace_prefix(mdf_impl *impl, int prefix_width);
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
    if (limit <= 0 || (impl->opts.margin_left == 0 && impl->opts.margin_right == 0)) {
        return limit;
    }
    prefix = ansi_continuation_prefix_width(impl) + impl->opts.margin_left;
    return prefix < limit ? limit - prefix : 1;
}

static int ansi_word_needs_split(mdf_impl *impl, size_t columns)
{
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

static int ansi_source_is_opening_punct_only(mdf_impl *impl, mdf_text_view text)
{
    size_t i;

    if (text.len == 0) {
        return 0;
    }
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


/* The confirmed probe can extend past the first span ready for emission.
 * Read its break evidence in place, without joining the payload bytes. */
static int ansi_source_has_break_before_cols(mdf_impl *impl, mdf_text_view text,
                                              const mdf_text_view *tail, int limit)
{
    size_t i;
    size_t offset;
    int cols;
    char c;
    char next;
    char first;

    if (limit <= 0 || !text.len) return 0;
    first = (char)ansi_source_byte(impl, text, 0);
    cols = 0;
    offset = 0;
    for (;;) {
        for (i = 0; i < text.len; i++) {
            c = (char)ansi_source_byte(impl, text, i);
            if (utf8_continuation_byte(c)) continue;
            if (++cols > limit) return 0;
            next = i + 1 < text.len ? (char)ansi_source_byte(impl, text, i + 1) :
                   tail && tail->len ? (char)ansi_source_byte(impl, *tail, 0) : '\0';
            /* A capital after a dot is a layout hint inside a retained
             * word. It never gives a dotted name a second word budget. */
            if ((c == '.' && next >= 'A' && next <= 'Z') ||
                (ansi_word_punctuation(c) && !ansi_is_quote_char(next)) ||
                (offset + i > 0 && ((c == '/' && !(offset + i == 1 && first == '/')) ||
                                    c == '\\' || c == ':' || c == '?' || c == '&'))) return 1;
        }
        if (!tail) return 0;
        offset = text.len;
        text = *tail;
        tail = NULL;
    }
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

static int ansi_source_has_url_scheme(mdf_impl *impl, mdf_text_view text)
{
    size_t i;
    int has_dot;
    int has_slash;

    /* Both storage modes track URL evidence for the retained word.
     * Only slices and joins need a fresh scan. */
    if (text.parts[1].len == 0 && text.parts[0].word != NULL &&
        text.parts[0].offset == 0 && text.len == text.parts[0].word->len) {
        const mdf_word_storage *word;

        word = text.parts[0].word;
        return word->confirmed_url || word->has_scheme || (word->has_dot && word->has_slash);
    }
    has_dot = 0;
    has_slash = 0;

    for (i = 0; i + 2 < text.len; i++) {
        if (((char)ansi_source_byte(impl, text, i)) == ':' && ((char)ansi_source_byte(impl, text, i + 1)) == '/' && ((char)ansi_source_byte(impl, text, i + 2)) == '/') {
            return 1;
        }
        if (((char)ansi_source_byte(impl, text, i)) == '.') {
            has_dot = 1;
        }
        if (((char)ansi_source_byte(impl, text, i)) == '/') {
            has_slash = 1;
        }
    }
    if (i < text.len && ((char)ansi_source_byte(impl, text, i)) == '.') {
        has_dot = 1;
    }
    if (i < text.len && ((char)ansi_source_byte(impl, text, i)) == '/') {
        has_slash = 1;
    }
    return has_dot && has_slash;
}


static int ansi_source_has_url_prefix(mdf_impl *impl, mdf_text_view text)
{
    const mdf_word_storage *word;

    word = text.parts[0].word;
    if (word && word->truncated && !text.parts[0].offset && text.len == word->len)
        text = mdf_text_memory((const char *)word->head, word->head_len);
    return (text.len >= 2 && ((char)ansi_source_byte(impl, text, 0)) == '/' && ((char)ansi_source_byte(impl, text, 1)) == '/') ||
           (text.len >= 4 && ansi_source_byte(impl, text, 0) == 'w' && ansi_source_byte(impl, text, 1) == 'w' && ansi_source_byte(impl, text, 2) == 'w' && ansi_source_byte(impl, text, 3) == '.');
}

static int ansi_source_is_url_like(mdf_impl *impl, mdf_text_view text)
{
    return ansi_source_has_url_scheme(impl, text) || ansi_source_has_url_prefix(impl, text);
}

/* The beginning of this URL may already be visible. Its remaining
 * text still follows the current geometry for hard wrapping. */
static int ansi_word_in_url(mdf_impl *impl)
{
    return impl->word.url_prefix_len || ansi_source_is_url_like(impl, mdf_text_word(&impl->word));
}

enum { ANSI_REPLAY_PLAIN = 1, ANSI_REPLAY_URL };

static int ansi_word_has_dot(const mdf_word_storage *word)
{
    return word->has_dot || word->discarded_dot || word->tail[3] == '.';
}

static int ansi_word_has_slash(const mdf_word_storage *word)
{
    return word->has_slash || word->discarded_slash || word->tail[3] == '/';
}

/* With leading emphasis the plain store holds the suffix. Keep all URL
 * evidence and continuation decisions in visible order. */
static void ansi_url_parts(mdf_impl *impl, mdf_word_storage **first, mdf_word_storage **last)
{
    int leading;

    leading = impl->inline_emph_pending && !impl->inline_emph_after_word;
    *first = leading ? &impl->emph_word : &impl->word;
    *last = leading ? &impl->word : &impl->emph_word;
}

static int ansi_attached_word_is_url(mdf_impl *impl, mdf_text_view first, mdf_text_view second)
{
    mdf_text_view joined;

    if (impl->url_probe_replay == ANSI_REPLAY_URL || impl->inline_emph_url_suffix_start != 0 ||
        impl->word.url_prefix_len != 0 || ansi_source_is_url_like(impl, first) ||
        ansi_source_is_url_like(impl, second)) return 1;
    if (first.parts[0].word && second.parts[0].word &&
        (first.parts[0].word->truncated || second.parts[0].word->truncated)) {
        const mdf_word_storage *a;
        const mdf_word_storage *b;

        /* Only the lexical edges and dot/path evidence survive a word cut. */
        a = first.parts[0].word;
        b = second.parts[0].word;
        if ((ansi_word_has_dot(a) || ansi_word_has_dot(b)) &&
            (ansi_word_has_slash(a) || ansi_word_has_slash(b))) return 1;
        if (b->head_len && b->head[0] == '/' &&
            (a->truncated ? a->discarded_colon_slash : a->tail[2] == ':' && a->tail[3] == '/')) return 1;
        first = mdf_text_memory((const char *)a->head, a->head_len);
        second = mdf_text_memory((const char *)b->head, b->head_len);
        return mdf_text_join(&joined, first, second) == 0 && ansi_source_has_url_prefix(impl, joined);
    }
    if (mdf_text_join(&joined, first, second) != 0) return 0;
    /* A final slash can itself be the path separator after a styled host. */
    return ansi_source_is_url_like(impl, joined) ||
           (joined.len > 0 && ansi_source_byte(impl, joined, joined.len - 1) == '/' &&
            ansi_source_contains_byte(impl, joined, '.'));
}

static int ansi_attached_word_is_terminal_url(mdf_impl *impl, mdf_text_view first, mdf_text_view second)
{
    return ansi_terminal_link_wrap(impl) && ansi_attached_word_is_url(impl, first, second);
}

static int ansi_word_is_url_like(const char *s, size_t len)
{
    return ansi_source_is_url_like(NULL, mdf_text_memory(s, len));
}

static int ansi_pending_uri_scheme(mdf_impl *impl)
{
    mdf_text_view text;
    size_t i;

    text = mdf_text_word(&impl->word);
    if (impl->inline_emph_pending && !impl->inline_emph_after_word &&
        mdf_text_join(&text, mdf_text_word(&impl->emph_word), text) != 0) return 0;

    if (text.len < 2 || ((char)ansi_source_byte(impl, text, text.len - 1)) != ':' ||
        !((((char)ansi_source_byte(impl, text, 0)) >= 'A' && ((char)ansi_source_byte(impl, text, 0)) <= 'Z') ||
          (((char)ansi_source_byte(impl, text, 0)) >= 'a' && ((char)ansi_source_byte(impl, text, 0)) <= 'z'))) {
        return 0;
    }
    for (i = 1; i + 1 < text.len; i++) {
        if (!((((char)ansi_source_byte(impl, text, i)) >= 'A' && ((char)ansi_source_byte(impl, text, i)) <= 'Z') ||
              (((char)ansi_source_byte(impl, text, i)) >= 'a' && ((char)ansi_source_byte(impl, text, i)) <= 'z') ||
              (((char)ansi_source_byte(impl, text, i)) >= '0' && ((char)ansi_source_byte(impl, text, i)) <= '9') ||
              ((char)ansi_source_byte(impl, text, i)) == '+' || ((char)ansi_source_byte(impl, text, i)) == '-' || ((char)ansi_source_byte(impl, text, i)) == '.')) {
            return 0;
        }
    }
    return 1;
}


static int ansi_source_ends_with_open_bracket(mdf_impl *impl, mdf_text_view text)
{
    if (text.len == 0) {
        return 0;
    }
    return ((char)ansi_source_byte(impl, text, text.len - 1)) == '(' || ((char)ansi_source_byte(impl, text, text.len - 1)) == '[' || ((char)ansi_source_byte(impl, text, text.len - 1)) == '{';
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
        adv = ansi_source_decode(impl, text, i, &cp);
        if (adv == 0) {
            break;
        }
        if (cols + (int)utf8_display_width(cp) > limit) {
            /* An indivisible rune wider than the whole continuation
             * occupies a line by itself. Keep splitting the remainder. */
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
        next_adv = ansi_source_decode(impl, text, split, &next_cp);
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
    size_t scheme_break;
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
    scheme_break = 0;
    for (i = 0; i + 2 < text.len &&
         (text.parts[1].len != 0 || text.parts[0].word == NULL ||
          text.parts[0].word->file == NULL ||
          text.parts[0].offset + i + 3 <= text.parts[0].word->last_scheme); i++) {
        if (((char)ansi_source_byte(impl, text, i)) == ':' && ((char)ansi_source_byte(impl, text, i + 1)) == '/' && ((char)ansi_source_byte(impl, text, i + 2)) == '/') {
            scheme_break = i + 3;
            break;
        }
    }
    /* Keep :// together only when it cannot fit in the requested row. */
    if (scheme_break > 0 && (int)scheme_break > limit) {
        return scheme_break;
    }
    cols = 0;
    last_break = 0;
    split = 0;
    i = 0;
    last_rune_start = 0;
    last_rune_cp = 0;
    while (i < text.len) {
        adv = ansi_source_decode(impl, text, i, &cp);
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
        next_adv = ansi_source_decode(impl, text, split, &next_cp);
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
        return ansi_emit_text(impl, sink, text, NULL, 1);
    }
    /* A URL can use a break after a separator on an occupied line.
     * Only subsequent chunks have the whole continuation width. */
    if (url_like && impl->ansi_col > 0 && impl->ansi_col < impl->opts.width &&
        impl->opts.width - impl->ansi_col < limit) {
        limit = impl->opts.width - impl->ansi_col;
    }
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

    if (ansi_terminal_link_wrap(impl) && ansi_source_is_url_like(impl, text)) {
        return ansi_emit_text(impl, sink, text, style, ansi_source_is_url_like(impl, text));
    }
    limit = ansi_word_content_limit(impl);
    if (limit <= 0) {
        if (ansi_emit_styled_prefix(impl, sink, style) != 0) return -1;
        return ansi_write_direct_text(impl, sink, text);
    }
    off = 0;
    need_style = style != NULL && style[0] != '\0' && MDF_ANSI_STYLED(impl);
    chunk_cols = 0;
    while (off < text.len) {
        unsigned long cp;
        size_t adv;
        int cols;

        adv = ansi_source_decode(impl, text, off, &cp);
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
    if ((int)ansi_source_columns(impl, mdf_text_slice(text, 0, rem_len)) <= limit) {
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

            adv = ansi_source_decode(impl, source, off, &cp);
            if (adv == 0) break;
            if (impl->ansi_col >= impl->opts.width) {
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
        size_t rem_len;
        size_t i;
        size_t cols;
        size_t last_rune_start;
        unsigned long last_rune_cp;
        unsigned long next_cp;
        size_t adv;
        size_t next_adv;

        if (impl->opts.width <= 0) {
            if (ansi_sim_style_switch(impl, sink, active_style, style) != 0) return -1;
            if (ansi_write_direct_text(impl, sink, mdf_text_slice(source, off, source.len - off)) != 0) return -1;
            break;
        }
        /* Account for the lazy margin before sizing this visible chunk. */
        if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
        avail = impl->opts.width - impl->ansi_col;
        if (avail <= 0) {
            if (ansi_sim_style_switch(impl, sink, active_style, &ansi_sim_empty_style) != 0) return -1;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            /* A continuation prefix can consume the entire configured width
             * (for example, "1. " at width three).  A further newline would
             * recreate that prefix without consuming input, so force one
             * codepoint through the overfull structural line. */
            if (impl->ansi_col >= impl->opts.width) {
                adv = ansi_source_decode(impl, source, off, &cp);
                if (adv == 0) {
                    break;
                }
                if (ansi_sim_style_switch(impl, sink, active_style, style) != 0) return -1;
                if (ansi_write_direct_text(impl, sink, mdf_text_slice(source, off, adv)) != 0) return -1;
                off += adv;
            }
            continue;
        }
        rem_len = source.len - off;
        split = 0;
        cols = 0;
        i = off;
        last_rune_start = off;
        last_rune_cp = 0;
        while (i < source.len) {
            adv = ansi_source_decode(impl, source, i, &last_rune_cp);
            if (adv == 0) {
                break;
            }
            if (cols + utf8_display_width(last_rune_cp) > (size_t)avail) {
                break;
            }
            last_rune_start = i;
            cols += utf8_display_width(last_rune_cp);
            i += adv;
            split = i;
        }
        if (i == source.len) {
            if (ansi_sim_style_switch(impl, sink, active_style, style) != 0) return -1;
            if (ansi_write_direct_text(impl, sink, mdf_text_slice(source, off, rem_len)) != 0) return -1;
            break;
        }
        if (split < source.len) {
            next_adv = ansi_source_decode(impl, source, split, &next_cp);
            if (last_rune_start > off &&
                ((ansi_is_quote_codepoint(last_rune_cp)) ||
                 (next_adv > 0 && split + next_adv == source.len && ansi_is_quote_codepoint(next_cp)))) {
                split = last_rune_start;
            }
        }
        if (split <= off) {
            unsigned long cp0;

            split = off + ansi_source_decode(impl, source, off, &cp0);
            if (split <= off) {
                break;
            }
        }
        if (ansi_sim_style_switch(impl, sink, active_style, style) != 0) return -1;
        if (ansi_write_direct_text(impl, sink, mdf_text_slice(source, off, split - off)) != 0) return -1;
        off = split;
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
    size_t cols;
    size_t adv;
    unsigned long cp;
    unsigned long next_cp;
    size_t next_adv;
    size_t last_rune_start;
    unsigned long last_rune_cp;

    if (limit <= 0) {
        *emitted_bytes = 0;
        return 0;
    }
    split = 0;
    cols = 0;
    i = 0;
    last_rune_start = 0;
    last_rune_cp = 0;
    while (i < len) {
        adv = utf8_decode_codepoint(text + i, len - i, &cp);
        if (adv == 0) {
            break;
        }
        if (cols + utf8_display_width(cp) > (size_t)limit) {
            break;
        }
        last_rune_start = i;
        last_rune_cp = cp;
        cols += utf8_display_width(cp);
        i += adv;
        split = i;
    }
    if (split < len) {
        next_adv = utf8_decode_codepoint(text + split, len - split, &next_cp);
        if (last_rune_start > 0 &&
            (ansi_is_quote_codepoint(last_rune_cp) ||
             (next_adv > 0 && split + next_adv == len && ansi_is_quote_codepoint(next_cp)))) {
            split = last_rune_start;
            cols = visible_cols(text, split);
        }
    }
    if (split == 0) {
        split = len;
        cols = visible_cols(text, len);
    }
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

        adv = utf8_decode_codepoint(text + off, split - off, &cp);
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

static int ansi_sim_emit_atoms(mdf_impl *impl, mdf_sink *sink, const ansi_sim_word *word, ansi_sim_style *active_style)
{
    size_t i;

    if ((word->has_url && ansi_terminal_link_wrap(impl)) ||
        (word->atom_count > 1 && ansi_sim_atom_kind(&word->atoms[0]) == ANSI_SIM_PREFIX)) {
        ansi_sim_style current_style;
        int opened_osc8;

        current_style = *active_style;
        opened_osc8 = 0;
        /* The margin is its own decision and shares the emission buffer. Emit
         * it before composing this mixed parenthesized-link decision. */
        if (ansi_ensure_left_margin(impl, sink) != 0 ||
            mdf_emit_buffer_reset(impl) != 0) return -1;
        for (i = 0; i < word->atom_count; i++) {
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
        if (word->has_url) ansi_update_url_output_state(impl, word->buf, word->len);
        else ansi_update_visible_output_state(impl, word->buf, word->len);
        *active_style = current_style;
        return 0;
    }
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

    if (word->atom_count == 0) {
        return 0;
    }
    force_plain_mixed_url_exact = impl->opts.width > 0 &&
                                  (boundary == ANSI_SIM_BOUNDARY_PUNCT || boundary == ANSI_SIM_BOUNDARY_PUNCT_END) &&
                                  word->has_url &&
                                  word->has_non_url &&
                                  word->cols == (size_t)impl->opts.width;
    preserve_prefix_line = impl->opts.width > 0 &&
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
        if (ansi_sim_emit_atoms(impl, sink, word, active_style) != 0) return -1;
    } else if (impl->opts.width > 0 &&
        (word->cols > (size_t)impl->opts.width || force_plain_mixed_url_exact)) {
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
        fallback_cols >= (size_t)impl->opts.width) {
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
    if (impl->opts.width <= 0 || fallback_cols + 1 > (size_t)impl->opts.width) {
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
    if (impl->opts.width <= 0 || fallback_cols + 1 > (size_t)impl->opts.width) {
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

static int ansi_write_split_source_bytes(mdf_impl *impl, mdf_sink *sink, mdf_text_view text)
{
    size_t off;
    size_t remaining_cols;

    if (impl->opts.width <= 0) {
        return ansi_write_direct_text(impl, sink, text);
    }
    remaining_cols = ansi_source_columns(impl, text);
    off = 0;
    while (off < text.len) {
        int avail;
        size_t split;
        size_t rem_len;

        avail = impl->opts.width - impl->ansi_col;
        rem_len = text.len - off;
        if (avail <= 0) {
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            continue;
        }
        if ((int)remaining_cols <= avail) {
            return ansi_emit_text(impl, sink, mdf_text_slice(text, off, rem_len), NULL, 0);
        }
        split = ansi_source_word_split(impl, mdf_text_slice(text, off, rem_len), avail);
        if (split == 0) {
            return ansi_emit_text(impl, sink, mdf_text_slice(text, off, rem_len), NULL, 0);
        }
        if (ansi_emit_text(impl, sink, mdf_text_slice(text, off, split), NULL, 0) != 0) return -1;
        remaining_cols -= ansi_source_columns(impl, mdf_text_slice(text, off, split));
        off += split;
        if (off < text.len) {
            if (ansi_emit_newline(impl, sink) != 0) return -1;
        }
    }
    return 0;
}


static int utf8_continuation_byte(char c)
{
    return ((unsigned char)c & 0xc0) == 0x80;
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

static int ansi_emit_newline(mdf_impl *impl, mdf_sink *sink)
{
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
    quote_depth = impl->quote_depth > 0 ? impl->quote_depth : (impl->quote_wrap_active ? 1 : 0);
    quote_prefix_indent = ansi_line_start_quote_prefix_indent(impl);
    quote_wrap_extra = 0;
    if (!impl->in_pre && impl->ansi_wrap_indent > 0 &&
        quote_depth > 0 && impl->ansi_wrap_indent_in_quote) {
        quote_wrap_extra = (size_t)impl->ansi_wrap_indent;
    }
    if (quote_depth > 0 && !impl->in_pre) {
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
            }
        }
    }
    if (!impl->in_pre && impl->ansi_wrap_indent > 0 &&
        (!impl->quote_wrap_active || impl->ansi_wrap_indent_in_quote)) {
        if (quote_wrap_extra == 0) {
            if (ansi_write_spaces(impl, sink, (size_t)impl->ansi_wrap_indent) != 0) return -1;
        }
    }
    if (impl->heading_open && !impl->in_pre) {
        int heading_indent;

        heading_indent = impl->quote_wrap_active ? 0 : impl->heading_level + 1;
        if (heading_indent > 0) {
            if (ansi_write_spaces(impl, sink, (size_t)heading_indent) != 0) return -1;
        }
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

    if (ansi_close_quote_text(impl, sink) != 0) return -1;
    ansi_reset_line_output_state(impl);
    if (ansi_emit_pending_style_reset(impl, sink) != 0) return -1;
    if (ansi_emit_raw_newline(impl, sink) != 0) {
        return -1;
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
                                      mdf_text_view suffix, int terminal_url)
{
    const char *leading;
    const char *resume;
    int leading_reset;
    int quote;
    int reset_suffix;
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
    /* Only a complete styled URL can have an unstyled closing quote. */
    reset_suffix = style != NULL && suffix.len > 0;
    resume = NULL;
    if (reset_suffix) {
        if (impl->heading_open) resume = ansi_heading_style(impl, impl->heading_level);
        else if (ansi_quote_text_active(impl)) resume = mdf_theme_quote_text(impl);
    }
    file_backed = (first.parts[0].word != NULL && first.parts[0].word->file != NULL) ||
                  (second.parts[0].word != NULL && second.parts[0].word->file != NULL) ||
                  (suffix.parts[0].word != NULL && suffix.parts[0].word->file != NULL);
    if (file_backed && first.len + second.len + suffix.len > impl->word_memory_limit) {
        if ((first.len > 0 && ansi_emit_raw_source(impl, sink, leading_reset, leading, first) != 0) ||
            ansi_emit_raw_source(impl, sink, first.len == 0 && leading_reset,
                                 first.len == 0 ? leading : style, second) != 0 ||
            (suffix.len > 0 && ansi_emit_raw_source(impl, sink, reset_suffix, resume, suffix) != 0)) return -1;
    } else {
        if (mdf_emit_buffer_reset(impl) != 0 ||
            (leading_reset && mdf_emit_buffer_append_cstr(impl, "\033[0m") != 0) ||
            (leading != NULL && mdf_emit_buffer_append_cstr(impl, leading) != 0) ||
            ansi_append_text(impl, first) != 0 ||
            (style != NULL && mdf_emit_buffer_append_cstr(impl, style) != 0) ||
            ansi_append_text(impl, second) != 0 ||
            (reset_suffix && mdf_emit_buffer_append_cstr(impl, "\033[0m") != 0) ||
            (resume != NULL && mdf_emit_buffer_append_cstr(impl, resume) != 0) ||
            (suffix.len > 0 && ansi_append_text(impl, suffix) != 0)) {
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
        ansi_update_source_output_state(impl, suffix, 1);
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

static int ansi_emit_styled_source_reset_suffix(mdf_impl *impl, mdf_sink *sink, const char *style,
                                              mdf_text_view text,
                                              mdf_text_view suffix)
{
    size_t style_len;
    size_t prefix_reset_len;
    size_t reset_len;
    const char *quote_text;
    size_t quote_text_len;
    int url_suffix;

    url_suffix = suffix.len > 0 && ansi_terminal_link_wrap(impl) && ansi_source_is_url_like(impl, text);
    style_len = (style == NULL || !MDF_ANSI_STYLED(impl)) ? 0 : strlen(style);
    prefix_reset_len = (MDF_ANSI_STYLED(impl) && style_len > 0 && impl->quote_text_open) ? 4 : 0;
    reset_len = !MDF_ANSI_STYLED(impl) ? 0 : 4;
    quote_text = "";
    quote_text_len = 0;
    if (!url_suffix && suffix.len > 0 && ((char)ansi_source_byte(impl, suffix, 0)) != ' ' && reset_len > 0 && ansi_quote_text_active(impl)) {
        quote_text = mdf_theme_quote_text(impl);
        quote_text_len = strlen(quote_text);
    }
    if (text.len > 0 && ansi_ensure_left_margin(impl, sink) != 0) return -1;
    if ((text.len > 0 && text.parts[0].data == NULL) ||
        (suffix.len > 0 && suffix.parts[0].data == NULL)) {
        mdf_text_view joined;

        /* Style/reset/suffix decisions are the same as the memory path below.
         * Replay their bytes without reopening pending styles at chunk edges. */
        if (prefix_reset_len > 0 && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        if (style_len > 0) impl->heading_style_pending_prefix = 0;
        if (url_suffix) {
            if (mdf_text_join(&joined, text, suffix) != 0 ||
                ansi_emit_raw_source(impl, sink, 0, style_len > 0 ? style : NULL, joined) != 0) return -1;
        } else if (ansi_emit_raw_source(impl, sink, 0, style_len > 0 ? style : NULL, text) != 0) return -1;
        if (reset_len > 0 && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        if (!url_suffix && suffix.len > 0 && ansi_emit_raw_source(impl, sink, 0, quote_text, suffix) != 0) return -1;
        impl->quote_text_open = quote_text_len > 0;
        if (url_suffix) {
            ansi_update_source_output_state(impl, text, ansi_terminal_link_wrap(impl));
            ansi_update_source_output_state(impl, suffix, ansi_terminal_link_wrap(impl));
        } else {
            ansi_update_visible_source_state(impl, text);
            ansi_update_visible_source_state(impl, suffix);
        }
        return 0;
    }
    if (mdf_emit_buffer_reset(impl) != 0) return -1;
    if (prefix_reset_len > 0) {
        if (mdf_emit_buffer_append(impl, "\033[0m", prefix_reset_len) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        impl->quote_text_open = 0;
    }
    if (style_len > 0) {
        if (mdf_emit_buffer_append(impl, style, style_len) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        impl->heading_style_pending_prefix = 0;
    }
    if (ansi_append_text(impl, text) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (url_suffix && ansi_append_text(impl, suffix) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (reset_len > 0) {
        if (mdf_emit_buffer_append(impl, "\033[0m", reset_len) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
    }
    if (mdf_emit_buffer_append(impl, quote_text, quote_text_len) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (!url_suffix && ansi_append_text(impl, suffix) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    impl->quote_text_open = quote_text_len > 0;
    if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
    if (url_suffix) {
        ansi_update_source_output_state(impl, text, ansi_terminal_link_wrap(impl));
        ansi_update_source_output_state(impl, suffix, ansi_terminal_link_wrap(impl));
    } else {
        ansi_update_visible_source_state(impl, text);
        ansi_update_visible_source_state(impl, suffix);
    }
    return 0;
}


static int ansi_write_word_byte(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (!impl->ansi_flushing_word && !impl->in_pre && impl->opts.width > 0 && !utf8_continuation_byte(c) && impl->ansi_col > impl->opts.width) {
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
    impl->ansi_pending_link_close_len = 0;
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
                                   int kind,
                                   int close_len)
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
    impl->ansi_pending_link_close_len = close_len;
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

    if (!impl->ansi_pending_emit_valid || impl->ansi_pending_emit_len == 0) {
        ansi_pending_emit_clear(impl);
        return 0;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) {
        ansi_pending_emit_clear(impl);
        return -1;
    }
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
    int continuation_col;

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
    continuation_col = ansi_current_prefix_width(impl);
    if (impl->ansi_wrap_indent > continuation_col) {
        continuation_col = impl->ansi_wrap_indent;
    }
    return continuation_col + code_cols + 1 <= impl->opts.width ||
           code_cols + 1 <= impl->opts.width;
}

static int ansi_emit_pending_code_with_punct_on_continuation(mdf_impl *impl, mdf_sink *sink, char c, int code_cols)
{
    size_t start;
    int saved_reset;
    int emitted_newline;
    int pending_starts_newline;

    start = impl->ansi_pending_emit_leading_space ? 1 : 0;
    saved_reset = impl->ansi_pending_style_reset;
    pending_starts_newline = start < impl->ansi_pending_emit_len &&
                              impl->ansi_pending_emit[start] == '\n';
    emitted_newline = 0;
    impl->ansi_pending_style_reset = 0;
    if (!pending_starts_newline &&
        impl->ansi_col > ansi_current_prefix_width(impl) &&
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
    if (impl->opts.width > 0 &&
        (line_cols + 1 > impl->opts.width ||
         (impl->ansi_wrap_indent > 0 &&
          impl->ansi_wrap_indent + code_cols_without_leading_space + 1 > impl->opts.width) ||
         code_cols_without_leading_space + 1 > impl->opts.width - 2)) {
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

static int ansi_flush_pending_autolink_emit(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->ansi_pending_autolink_emit_valid) {
        return 0;
    }
    if (ansi_flush_pending_emit(impl, sink) != 0) {
        impl->ansi_pending_autolink_emit_valid = 0;
        return -1;
    }
    impl->ansi_pending_autolink_emit_valid = 0;
    ansi_pending_emit_clear(impl);
    return 0;
}

static int ansi_emit_pending_autolink_with_punct(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (!impl->ansi_pending_autolink_emit_valid) {
        return 0;
    }
    if (impl->ansi_pending_style_reset && MDF_ANSI_STYLED(impl)) {
        if (ansi_pending_emit_append_attached(impl, "\033[0m", 4) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        impl->ansi_pending_style_reset = 0;
    }
    if (ansi_pending_emit_append_attached(impl, &c, 1) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    if (ansi_ensure_left_margin(impl, sink) != 0) {
        impl->ansi_pending_autolink_emit_valid = 0;
        ansi_pending_emit_clear(impl);
        return -1;
    }
    impl->ansi_col++;
    impl->ansi_prev_char = c;
    impl->ansi_line_has_space = 1;
    if (ansi_flush_pending_emit(impl, sink) != 0) {
        impl->ansi_pending_autolink_emit_valid = 0;
        return -1;
    }
    impl->ansi_pending_autolink_emit_valid = 0;
    ansi_pending_emit_clear(impl);
    return 0;
}

static int ansi_flush_pending_fallback_emit(mdf_impl *impl, mdf_sink *sink)
{
    if (!impl->ansi_pending_fallback_emit_valid) {
        return 0;
    }
    if (ansi_flush_pending_emit(impl, sink) != 0) {
        impl->ansi_pending_fallback_emit_valid = 0;
        return -1;
    }
    impl->ansi_pending_fallback_emit_valid = 0;
    ansi_pending_emit_clear(impl);
    return 0;
}

static int ansi_emit_pending_fallback_with_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (!impl->ansi_pending_fallback_emit_valid) {
        return 0;
    }
    if (ansi_pending_emit_append_attached(impl, &c, 1) != 0) {
        mdf_impl_mark_oom(impl);
        return -1;
    }
    impl->ansi_col++;
    impl->ansi_prev_char = c;
    impl->ansi_line_has_space = 1;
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

static int ansi_can_wrap_after_space(mdf_impl *impl, mdf_text_view word, const mdf_text_view *tail)
{
    /* A following styled span may already have confirmed the scheme
     * even though this decision covers only the first slash. */
    return (impl->word.confirmed_url || ansi_source_has_url_scheme(impl, word)) &&
           !ansi_source_contains_byte(impl, word, '<') &&
           (!tail || !ansi_source_contains_byte(impl, *tail, '<')) &&
           ansi_source_has_break_before_cols(impl, word, tail, impl->opts.width - impl->ansi_col - 1);
}

static void ansi_clear_final_emphasis(mdf_impl *impl)
{
    impl->ansi_pending_final_emph_style = NULL;
    impl->ansi_pending_final_emph_suffix = 0;
    impl->ansi_pending_final_emph_word_suffix = 0;
    impl->ansi_pending_final_emph_base_len = 0;
}

static int ansi_flush_word_reserved(mdf_impl *impl, mdf_sink *sink, size_t trailing_reserve)
{
    const char *punct_prefix;
    size_t word_cols;
    int wrap;
    int has_utf8;
    int pending_uri_slash;
    int prefix_only_line;
    int preserve_prefix_line;
    const char *final_emph_style;

    punct_prefix = ansi_punct_prefix(impl->ansi_punct_pending);
    if (punct_prefix != NULL) {
        impl->ansi_punct_pending = ANSI_PUNCT_NONE;
        if (ansi_flush_word_reserved(impl, sink, 0) != 0 ||
            ansi_write_visible_cstr(impl, sink, punct_prefix) != 0) return -1;
    }
    pending_uri_slash = impl->ansi_uri_scheme_pending == ANSI_URI_SCHEME_PENDING_SLASH;
    impl->ansi_uri_scheme_pending = 0;
    if (pending_uri_slash) {
        /* An unfinished scheme-like token ended at :/. Flush the ordinary
         * colon boundary, then emit the retained slash as normal text. */
        if (ansi_flush_word_reserved(impl, sink, 0) != 0 ||
            ansi_write_visible_char(impl, sink, '/') != 0) {
            return -1;
        }
        return ansi_flush_word_reserved(impl, sink, trailing_reserve);
    }
    if (impl->word.len == 0) {
        if (impl->word.truncated || impl->word.url_prefix_len) mdf_word_clear(&impl->word);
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
    prefix_only_line = impl->opts.width > 0 &&
                       impl->ansi_col > 0 &&
                       !impl->ansi_pending_space &&
                       impl->ansi_col == ansi_current_prefix_width(impl);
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
                                ansi_word_in_url(impl) &&
                                impl->ansi_col + 1 == ansi_current_rendered_prefix_width(impl);
        if (wrap && !no_split_after_space && ansi_can_wrap_after_space(impl, mdf_text_word(&impl->word), NULL)) {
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
    } else if (wrap && !prefix_only_line && !(impl->word.url_prefix_len && ansi_terminal_link_wrap(impl))) {
        if (ansi_emit_newline(impl, sink) != 0) return -1;
    }
    if (impl->heading_open && impl->heading_style_suspended && MDF_ANSI_STYLED(impl)) {
        impl->ansi_pending_style_reset = 1;
        impl->heading_style_pending_prefix = 1;
        impl->heading_style_suspended = 0;
    }
    has_utf8 = impl->word.non_ascii;
    impl->ansi_flushing_word = has_utf8;
    preserve_prefix_line = impl->opts.width > 0 &&
                           impl->ansi_col > 0 &&
                           !impl->ansi_pending_space &&
                           impl->ansi_col == ansi_current_prefix_width(impl);
    if (final_emph_style != NULL && impl->ansi_pending_final_emph_suffix) {
        const char *emit_style;

        /* Defer an emphasis reset until the complete URI has been emitted. */
        if (impl->ansi_pending_final_emph_base_len > impl->word.len ||
            (ansi_terminal_link_wrap(impl) && ansi_word_in_url(impl))) {
            impl->ansi_pending_final_emph_base_len = impl->word.len;
        }
        emit_style = (MDF_ANSI_STYLED(impl) &&
                      impl->ansi_active_inline_style == final_emph_style &&
                      impl->ansi_pending_inline_style != final_emph_style) ? "" : final_emph_style;
        if (ansi_word_needs_split(impl, word_cols)) {
            impl->ansi_active_inline_style = NULL;
            impl->ansi_pending_inline_style = NULL;
            if (ansi_write_styled_split_source_reset_suffix(impl, sink, emit_style,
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
               ansi_word_in_url(impl)) {
        if (ansi_emit_text(impl, sink, mdf_text_word(&impl->word), NULL, 1) != 0) {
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
    } else if (ansi_word_needs_split(impl, word_cols)) {
        if (ansi_write_split_source_full_width(impl, sink, mdf_text_word(&impl->word)) != 0) {
            impl->ansi_flushing_word = 0;
            return -1;
        }
    } else if (!has_utf8 && impl->opts.width > 0 &&
        impl->ansi_col > 0 &&
        !ansi_word_fits_here(impl, word_cols, 0) &&
        ansi_source_word_split(impl, mdf_text_word(&impl->word), impl->opts.width - impl->ansi_col) > 0) {
        if (ansi_write_split_source_bytes(impl, sink, mdf_text_word(&impl->word)) != 0) {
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
        } else if ((ansi_source_has_url_scheme(impl, mdf_text_word(&impl->word)) ||
                    (impl->word.len >= 2 && ((char)mdf_word_byte(impl, &impl->word, 0)) == '/' && ((char)mdf_word_byte(impl, &impl->word, 1)) == '/')) &&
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

static int ansi_inline_boundary_ready(const mdf_impl *impl)
{
    return impl->inline_mode == 0 &&
           !impl->inline_outer_paren_candidate &&
           !impl->inline_outer_paren_pending &&
           !impl->inline_html_nbsp_pending &&
           !impl->pending_fallback_exact &&
           !impl->ansi_pending_emit_valid &&
           !impl->ansi_pending_autolink_emit_valid &&
           !impl->ansi_pending_fallback_emit_valid &&
           !impl->ansi_link_tail_pending &&
           !impl->ansi_escape_pending &&
           ansi_punct_prefix(impl->ansi_punct_pending) == NULL &&
           impl->ansi_uri_scheme_pending == 0;
}

int ansi_flush_ready(const mdf_impl *impl)
{
    return !impl->inline_emph_pending && ansi_inline_boundary_ready(impl);
}

int ansi_space_boundary_ready(const mdf_impl *impl)
{
    char last;

    if (!ansi_flush_ready(impl) || impl->word.len == 0) {
        return 0;
    }
    last = impl->word.file != NULL ? (char)impl->word.tail[3] : impl->word.data[impl->word.len - 1];
    return last != ' ' && last != '\t';
}

/* Keep the colon in its original word until two visible slashes prove a
 * scheme. On rejection emit the colon first, then parse the intervening
 * markup with exactly the same state as ordinary post-colon text. */
static int ansi_finish_scheme_markup(mdf_impl *impl, mdf_sink *sink, int confirmed)
{
    size_t len;
    int slash;

    len = impl->ansi_scheme_markup_len;
    if (len == 0) return 0;
    slash = impl->ansi_uri_scheme_pending == ANSI_URI_SCHEME_PENDING_SLASH;
    impl->ansi_scheme_markup_len = 0;
    impl->ansi_uri_scheme_pending = 0;
    if (!confirmed && ansi_flush_word(impl, sink) != 0) return -1;
    if (confirmed) impl->word.confirmed_url = 1;
    if (slash && ansi_write_visible_char(impl, sink, '/') != 0) return -1;
    return ansi_process_text(impl, sink, impl->ansi_scheme_markup, len, 0);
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
    if (ansi_process_escaped_char(impl, sink, '[') != 0) return -1;
    if (len && ansi_process_text(impl, sink, impl->inline_text, len, 1) != 0) return -1;
    return closed ? ansi_process_text(impl, sink, "]", 1, 0) : 0;
}

/* Resolve retained text in source order before a structural boundary can
 * flush the word or change the inline context used to interpret it. */
static int ansi_resolve_inline_probes(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_url_bracket_pending(impl) && ansi_restore_url_bracket(impl, sink) != 0) return -1;
    if (ansi_finish_url_probe(impl, sink, 0) != 0) return -1;
    if (impl->inline_mode == 5 && impl->inline_emph_close_count &&
        ansi_resolve_url_run(impl, sink) != 0) return -1;
    return ansi_finish_scheme_markup(impl, sink, 0);
}

/* Only the first styled word needs separate storage for a potential
 * attachment. Subsequent words use the ordinary pending word. */
static mdf_word_storage *ansi_emphasis_payload(mdf_impl *impl)
{
    return impl->inline_emph_streaming < 2 ? &impl->emph_word : &impl->word;
}

static int ansi_emphasis_in_url(mdf_impl *impl)
{
    mdf_word_storage *word;

    if (impl->inline_emph_after_word && impl->inline_emph_streaming < 2) return ansi_word_in_url(impl);
    if (!impl->inline_emph_streaming || impl->inline_emph_nested_count) return 0;
    word = ansi_emphasis_payload(impl);
    /* A following marker makes a final slash internal. */
    return ansi_source_is_url_like(impl, mdf_text_word(word)) ||
           (ansi_word_has_dot(word) && ansi_word_has_slash(word));
}

/* Emphasis started inside a URL must close within that word. Resolve
 * unmatched markers at its boundary before emitting any following prose. */
static int ansi_literal_attached_marker(mdf_impl *impl, int committed_space)
{
    if (impl->inline_mode != 5 || !impl->inline_emph_after_word || impl->ansi_escape_pending) return 0;
    /* The parser can still discard a trailing space. Once it delivers
     * that space, a trailing asterisk run in plain text is literal too. */
    if (committed_space && !impl->inline_emph_streaming && impl->inline_emph_delim == '*' &&
        !impl->ansi_pending_final_emph_style) return 1;
    return impl->inline_emph_streaming < 2 && ansi_word_in_url(impl);
}

int ansi_resolve_before_block(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_resolve_inline_probes(impl, sink) != 0) return -1;
    if ((impl->inline_emph_pending && impl->inline_emph_after_word) ||
        ansi_literal_attached_marker(impl, 0)) {
        if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
        return ansi_flush_word(impl, sink);
    }
    return 0;
}

int ansi_emit_space_boundary_word(mdf_impl *impl, mdf_sink *sink)
{
    int consumed;
    int probing;

    /* Replay can leave the last span pending after emitting its prefix. */
    probing = impl->url_probe.len != 0;
    if (ansi_resolve_inline_probes(impl, sink) != 0) return -1;
    /* A real space rejects an incomplete entity or autolink. A geometry
     * change alone cannot make that decision. */
    if ((impl->inline_mode == 6 || impl->inline_mode == 7 || ansi_literal_attached_marker(impl, 0)) &&
        ansi_inline_flush_literal(impl, sink) != 0) return -1;
    /* The space decides a styled word even while the parser still owns
     * the separator. An open span is not a reason to hold the word. */
    if (impl->inline_mode == 5 && !impl->ansi_escape_pending &&
        ((probing && impl->emph_word.len) ||
         (impl->inline_emph_streaming && !impl->inline_emph_after_word &&
          !impl->inline_emph_close_count && !impl->inline_emph_nested_count &&
          (!impl->inline_emph_nested_delim || impl->inline_emph_url_inner_offset) &&
          ansi_emphasis_payload(impl)->len)))
        return ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) == 0 ? 1 : -1;
    if (impl->inline_emph_pending && ansi_inline_boundary_ready(impl) &&
        (impl->inline_emph_after_word || probing || impl->word.len || impl->word.truncated ||
         (!impl->ansi_pending_space && impl->ansi_col > ansi_current_rendered_prefix_width(impl)) ||
         impl->emph_word.truncated || ansi_source_is_url_like(impl, mdf_text_word(&impl->emph_word)))) {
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
        if (list_prefix_only_line) {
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
    impl->ansi_pending_space_plain = 0;
    return 0;
}

static int ansi_flush_pending_final_emph_word(mdf_impl *impl, mdf_sink *sink, char next, int *consumed)
{
    const char *style;
    unsigned char u;
    size_t total_cols;

    *consumed = 0;
    if (impl->ansi_pending_final_emph_style == NULL) {
        return 0;
    }
    style = impl->ansi_pending_final_emph_style;
    if (impl->ansi_pending_final_emph_suffix &&
        next != '\0' && next != ' ' && next != '\n') {
        if (ansi_inline_append(impl, &impl->word.data, &impl->word.len, &impl->word.cap, &next, 1) != 0) return -1;
        *consumed = 1;
        return 0;
    }
    if (next != '\0' && next != ' ' && next != '\n') {
        u = (unsigned char)next;
        /* Keep a closing parenthesis and its following sentence mark together. */
        if ((ansi_terminal_link_wrap(impl) && ansi_word_in_url(impl)) ||
            (!isalnum(u) &&
             ((next == ')' && impl->ansi_pending_final_emph_word_suffix) ||
              !ansi_emphasis_suffix_trailing_only(&next, 1)))) {
            impl->ansi_pending_final_emph_suffix = 1;
            impl->ansi_pending_final_emph_word_suffix = 0;
            impl->ansi_pending_final_emph_base_len = impl->word.len;
            if (ansi_inline_append(impl, &impl->word.data, &impl->word.len, &impl->word.cap, &next, 1) != 0) return -1;
            *consumed = 1;
            return 0;
        }
        if (!isalnum(u)) {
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
            if (ansi_emit_styled_source_reset_suffix(impl, sink, emit_style,
                    mdf_text_word(&impl->word), mdf_text_memory(&next, 1)) != 0) return -1;
            mdf_word_clear(&impl->word);
            ansi_clear_final_emphasis(impl);
            impl->ansi_active_inline_style = NULL;
            impl->ansi_pending_inline_style = NULL;
            *consumed = 1;
            return 0;
        }
    }
    if (impl->ansi_pending_final_emph_suffix) {
        const char *emit_style;

        /* Defer an emphasis reset until the complete URI has been emitted. */
        if (impl->ansi_pending_final_emph_base_len > impl->word.len ||
            (ansi_terminal_link_wrap(impl) && ansi_word_in_url(impl))) {
            impl->ansi_pending_final_emph_base_len = impl->word.len;
        }
        total_cols = ansi_pending_word_columns(impl);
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
        if (ansi_word_needs_split(impl, total_cols)) {
            impl->ansi_active_inline_style = NULL;
            impl->ansi_pending_inline_style = NULL;
            if (ansi_write_styled_split_source_reset_suffix(impl, sink, emit_style,
                    mdf_text_slice(mdf_text_word(&impl->word), 0, impl->ansi_pending_final_emph_base_len),
                    mdf_text_slice(mdf_text_word(&impl->word), impl->ansi_pending_final_emph_base_len, impl->word.len - impl->ansi_pending_final_emph_base_len)) != 0) return -1;
        } else if (ansi_emit_styled_source_reset_suffix(impl, sink, emit_style,
                mdf_text_slice(mdf_text_word(&impl->word), 0, impl->ansi_pending_final_emph_base_len),
                mdf_text_slice(mdf_text_word(&impl->word), impl->ansi_pending_final_emph_base_len, impl->word.len - impl->ansi_pending_final_emph_base_len)) != 0) return -1;
        mdf_word_clear(&impl->word);
        ansi_clear_final_emphasis(impl);
        impl->ansi_active_inline_style = NULL;
        impl->ansi_pending_inline_style = NULL;
        return 0;
    }
    ansi_clear_final_emphasis(impl);
    if (MDF_ANSI_STYLED(impl) &&
        impl->ansi_active_inline_style != style &&
        impl->ansi_pending_inline_style != style) {
        impl->ansi_pending_attached_style = style;
    }
    if (ansi_flush_word(impl, sink) != 0) return -1;
    impl->ansi_active_inline_style = NULL;
    impl->ansi_pending_inline_style = NULL;
    impl->ansi_pending_style_reset = 1;
    return 0;
}

static void ansi_begin_attached_url_suffix(mdf_impl *impl)
{
    if (impl->inline_emph_url_suffix_start == 0) {
        /* The URL now owns the prefix. A preceding emphasis must not
         * flush or extend it independently when the suffix arrives. */
        ansi_clear_final_emphasis(impl);
        impl->inline_emph_url_suffix_start = impl->emph_word.len + 1;
    }
}

static int ansi_append_attached_url_suffix(mdf_impl *impl, char c)
{
    if (ansi_inline_append(impl, &impl->emph_word.data, &impl->emph_word.len,
                           &impl->emph_word.cap, &c, 1) != 0) return -1;
    impl->ansi_prev_char = c;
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
        if (impl->inline_emph_url_suffix_start != 0 && c != ' ' && c != '\n') {
            return ansi_append_attached_url_suffix(impl, c);
        }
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
    if (impl->inline_emph_url_suffix_start != 0) {
        return ansi_append_attached_url_suffix(impl, c);
    }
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
    int width;
    int quote_depth;

    quote_depth = impl->quote_depth > 0 ? impl->quote_depth : (impl->quote_wrap_active ? 1 : 0);
    if (quote_depth > 0 && !impl->in_pre) {
        /* Match the bytes ansi_emit_newline already committed.  A quoted
         * list adds its continuation indent after the quote markers, so
         * those columns are structural prefix, not text to wrap away. */
        width = ansi_line_start_quote_prefix_indent(impl) + quote_depth * 2;
        if (impl->ansi_wrap_indent > 0 &&
            (impl->ansi_wrap_indent_in_quote || !impl->quote_wrap_active)) {
            width += impl->ansi_wrap_indent;
        }
        if (impl->heading_open && !impl->quote_wrap_active) {
            width += impl->heading_level + 1;
        }
    } else {
        width = ansi_current_prefix_width(impl);
    }
    return width;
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
    impl->pre_code_scanned = 0;
    impl->pre_code_columns = 0;
    impl->pre_code_overlong = 0;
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

static int ansi_pre_code_line_has_only_whitespace_prefix(mdf_impl *impl, int prefix_width)
{
    return impl->pre_code_prefix_state == 0 && impl->ansi_col > prefix_width;
}

static const char ansi_pre_code_reopen_prefix_marker[] = "";

static void ansi_pre_code_note_segment(mdf_impl *impl, const char *segment, size_t len)
{
    size_t i;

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
        (ansi_pre_code_space_starts_wrap_prefix(impl) ||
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

static int ansi_emit_pre_wrap_newline(mdf_impl *impl, mdf_sink *sink)
{
    ansi_pre_wrap_state state;

    if (impl->code_style_open && MDF_ANSI_STYLED(impl)) {
        if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        impl->code_style_open = 0;
    }
    ansi_pre_wrap_state_capture(&state, impl);
    ansi_pre_wrap_state_suspend(impl);
    if (ansi_emit_newline(impl, sink) != 0) {
        ansi_pre_wrap_state_restore(impl, &state);
        return -1;
    }
    ansi_pre_wrap_state_restore(impl, &state);
    if (impl->opts.margin_left > 0) {
        ansi_reset_line_output_state(impl);
    }
    if (impl->pre_code_wrap_indent > 0) {
        if (ansi_write_spaces(impl, sink, (size_t)impl->pre_code_wrap_indent) != 0) return -1;
        impl->ansi_prev_char = ' ';
        impl->pre_code_prefix_state = 2;
        impl->pre_code_leading_cols = 0;
        impl->pre_code_marker_len = 0;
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

static const char *ansi_inline_code_style_prefix(mdf_impl *impl, int *style_open)
{
    if (!*style_open && MDF_ANSI_STYLED(impl)) {
        *style_open = 1;
        return mdf_theme_code_inline(impl);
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
           impl->ansi_col + (impl->ansi_pending_space ? 1 : 0) == impl->ansi_wrap_indent;
}

static int ansi_write_inline_code_wrapped(mdf_impl *impl, mdf_sink *sink, const char *text, size_t len)
{
    size_t seg_start;
    size_t i;
    int limit;
    int prefix_width;
    int allow_prefix_overflow;
    int preserve_prefix_line;
    int style_open;

    limit = impl->opts.width > 0 ? impl->opts.width : 0;
    prefix_width = ansi_pre_prefix_width(impl);
    allow_prefix_overflow = limit > 0 && impl->ansi_col > 0 && impl->ansi_col == prefix_width;
    preserve_prefix_line = allow_prefix_overflow && prefix_width > 2 &&
                           len > 0 && (text[0] == '(' || text[0] == '[' || text[0] == '{');
    style_open = 0;
    if (limit <= 0 || impl->ansi_col == 0 || preserve_prefix_line ||
        impl->ansi_col + (int)visible_cols(text, len) <= limit) {
        if (ansi_write_code_segment_with_prefix(impl,
                                                sink,
                                                ansi_inline_code_style_prefix(impl, &style_open),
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
                                                       ansi_inline_code_style_prefix(impl, &style_open),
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
                                                       ansi_inline_code_style_prefix(impl, &style_open),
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
    if (impl->quote_text_open) {
        if (mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) {
            return -1;
        }
        impl->quote_text_open = 0;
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

static int ansi_preformatted_segment_limit(mdf_impl *impl, int limit, int overlong_line)
{
    int reserved;

    if (!overlong_line || limit <= 0 ||
        (impl->opts.margin_left <= 0 && impl->opts.margin_right <= 0)) {
        return limit;
    }
    reserved = impl->opts.margin_left;
    if (limit > reserved) {
        return limit - reserved;
    }
    return 1;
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

        if (effective_limit > 0 && width > (size_t)effective_limit && emitted >= effective_limit - 1) {
            return ansi_write_code_rune_utf8(impl, sink, 0x2026UL);
        }
        adv = utf8_decode_codepoint(segment + off, len - off, &cp);
        if (adv == 0) break;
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
        emitted += (int)utf8_display_width(cp);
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
    while (off < source.len && emitted < effective_limit - 1) {
        unsigned long cp;
        size_t adv;

        adv = ansi_source_decode(impl, source, off, &cp);
        if (adv == 0) break;
        if (ansi_write_code_rune_utf8(impl, sink, cp) != 0) return -1;
        emitted += (int)utf8_display_width(cp);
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
    int prefix_width;
    int overlong_line;

    prefix_width = ansi_pre_prefix_width(impl);
    limit = impl->opts.width > 0 ? impl->opts.width : 0;
    overlong_line = impl->pre_code_overlong || (limit > 0 && visible_cols(text, len) > (size_t)limit);
    if (!overlong_line && len > 0 && (limit <= 0 || impl->ansi_col + (int)visible_cols(text, len) <= limit)) {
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
        int is_delim;
        int segment_limit;
        int overflow;
        int keep_prefix_segment;
        int whitespace_prefix_line;
        const char *prefix;
        size_t end;

        adv = utf8_decode_codepoint(text + i, len - i, &cp);
        if (adv == 0) break;
        is_delim = ansi_pre_code_delimiter(cp);
        if (!is_delim) {
            i += adv;
            continue;
        }
        end = i + adv;
        segment_limit = ansi_preformatted_segment_limit(impl, limit, overlong_line);
        overflow = impl->opts.width > 0 && impl->ansi_col > prefix_width &&
                   impl->ansi_col + (int)visible_cols(text + seg_start, end - seg_start) > impl->opts.width;
        keep_prefix_segment = text[seg_start] == ' ' && ansi_pre_code_space_starts_wrap_prefix(impl);
        whitespace_prefix_line = ansi_pre_code_line_has_only_whitespace_prefix(impl, prefix_width);
        if (overflow && !keep_prefix_segment && !whitespace_prefix_line) {
            if (ansi_emit_pre_wrap_newline(impl, sink) != 0) return -1;
        } else if (overflow && keep_prefix_segment && !whitespace_prefix_line) {
            segment_limit = impl->opts.width - (impl->ansi_col - prefix_width);
            if (segment_limit < 1) {
                segment_limit = 1;
            }
        }
        if (ansi_pre_code_prepare_segment(impl, sink, text + seg_start, end - seg_start, &prefix) != 0) return -1;
        if (overlong_line) {
            if (ansi_write_inline_code_segment_with_prefix(impl, sink, prefix, text + seg_start, end - seg_start, segment_limit) != 0) return -1;
        } else if (ansi_write_code_segment_with_prefix(impl, sink, prefix, text + seg_start, end - seg_start, segment_limit) != 0) return -1;
        ansi_pre_code_note_segment(impl, text + seg_start, end - seg_start);
        seg_start = end;
        i = end;
    }
    if (seg_start < len) {
        int segment_limit;
        int overflow;
        int keep_prefix_segment;
        int whitespace_prefix_line;
        const char *prefix;

        segment_limit = ansi_preformatted_segment_limit(impl, limit, overlong_line);
        overflow = impl->opts.width > 0 && impl->ansi_col > prefix_width &&
                   impl->ansi_col + (int)visible_cols(text + seg_start, len - seg_start) > impl->opts.width;
        keep_prefix_segment = text[seg_start] == ' ' && ansi_pre_code_space_starts_wrap_prefix(impl);
        whitespace_prefix_line = ansi_pre_code_line_has_only_whitespace_prefix(impl, prefix_width);
        if (overflow && !keep_prefix_segment && !whitespace_prefix_line) {
            if (ansi_emit_pre_wrap_newline(impl, sink) != 0) return -1;
        } else if (overflow && keep_prefix_segment && !whitespace_prefix_line) {
            segment_limit = impl->opts.width - (impl->ansi_col - prefix_width);
            if (segment_limit < 1) {
                segment_limit = 1;
            }
        }
        if (ansi_pre_code_prepare_segment(impl, sink, text + seg_start, len - seg_start, &prefix) != 0) return -1;
        if (overlong_line) {
            if (ansi_write_inline_code_segment_with_prefix(impl, sink, prefix, text + seg_start, len - seg_start, segment_limit) != 0) return -1;
        } else if (ansi_write_code_segment_with_prefix(impl, sink, prefix, text + seg_start, len - seg_start, segment_limit) != 0) return -1;
        ansi_pre_code_note_segment(impl, text + seg_start, len - seg_start);
    }
    return 0;
}

static int ansi_emit_pre_code_prefix(mdf_impl *impl, mdf_sink *sink, size_t len)
{
    int i;

    if (len == 0) {
        return 0;
    }
    if (ansi_flush_pending_space(impl, sink) != 0) return -1;
    if (impl->list_item_open && impl->ansi_col == 0 && impl->ansi_wrap_indent > 0) {
        for (i = 0; i < impl->ansi_wrap_indent; i++) {
            if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
            impl->ansi_col++;
        }
    }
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

/* A fitting code line is one emission. Once it overflows, each delimiter
 * decides a segment. A segment wider than the line already has a final
 * ellipsis, so consume its hidden tail without retaining it. */
static int ansi_feed_pre_code(mdf_impl *impl, mdf_sink *sink, const char *text, size_t len)
{
    size_t i;
    size_t limit;

    limit = (size_t)impl->opts.width;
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
            unsigned char lead;
            unsigned long cp;

            unit = impl->pre_code_buf + impl->pre_code_scanned;
            left = impl->pre_code_len - impl->pre_code_scanned;
            lead = (unsigned char)*unit;
            need = lead < 0xc2 || lead > 0xf4 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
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
                    continue;
                }
            }
            if (ansi_pre_code_delimiter(cp) || impl->pre_code_columns > limit) {
                impl->pre_code_elided = !ansi_pre_code_delimiter(cp);
                if (ansi_emit_pre_code_prefix(impl, sink, impl->pre_code_scanned) != 0) return -1;
            }
        }
    }
    return 0;
}

static int ansi_finish_streamed_emphasis(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->inline_emph_streaming) {
        if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
        if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 1) != 0) return -1;
        if (MDF_ANSI_STYLED(impl)) impl->ansi_pending_style_reset = 1;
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

/* A rejected label can be a bracketed query parameter. Put its bytes
 * back into the pending word before resolving any surrounding style. */
static int ansi_restore_literal_link(mdf_impl *impl, mdf_sink *sink)
{
    int mode;

    mode = impl->inline_mode;
    impl->inline_mode = 0;
    if (impl->inline_outer_paren_pending) {
        if (ansi_write_visible_cstr(impl, sink, "(") != 0) return -1;
        impl->inline_outer_paren_pending = 0;
    }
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

static int ansi_recover_inline_literal(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_resolve_inline_probes(impl, sink) != 0) return -1;
    if (impl->ansi_escape_pending) {
        impl->ansi_escape_pending = 0;
        if (ansi_process_escaped_char(impl, sink, '\\') != 0) return -1;
    }
    if (impl->inline_url_bracket && ansi_restore_url_bracket(impl, sink) != 0) return -1;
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
        if (impl->inline_mode == 4) {
            if (ansi_write_backticks(impl, sink, impl->inline_code_delim_len) != 0) return -1;
            if (impl->inline_code_len > 0 && ansi_write_visible(impl, sink, impl->inline_code, impl->inline_code_len) != 0) return -1;
            impl->inline_mode = 0;
            impl->inline_code_len = 0;
        impl->inline_code_delim_len = 0;
        impl->inline_code_pending_ticks = 0;
        return 0;
    }
    if (impl->inline_mode == 8) {
        if (ansi_write_backticks(impl, sink, impl->inline_code_delim_len) != 0) return -1;
        impl->inline_mode = 0;
        impl->inline_code_delim_len = 0;
        impl->inline_code_pending_ticks = 0;
        return 0;
    }
    if (impl->inline_mode == 9) {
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

        /* A delimiter run immediately after a streamed span's final
         * word belongs to its closer until new span content arrives.
         * Do not restore an opener after earlier words were emitted. */
        if (!impl->inline_emph_streaming && impl->ansi_pending_final_emph_style != NULL) {
            if (ansi_flush_word(impl, sink) != 0) return -1;
            ansi_inline_clear_emphasis_state(impl);
            return 0;
        }
        if (impl->inline_emph_streaming && !ansi_literal_attached_marker(impl, 0))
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
        impl->inline_emph_nested_delim = 0;
        impl->inline_emph_nested_count = 0;
        impl->inline_emph_nested_close_count = 0;
        impl->inline_emph_nested_saw_space = 0;
        return 0;
    }
    if (impl->inline_mode == 10 || impl->inline_mode == 11 || impl->inline_mode == 12) {
        if (ansi_write_visible_char(impl, sink, '[') != 0) return -1;
        if (impl->inline_text_len > 0 && ansi_write_visible(impl, sink, impl->inline_text, impl->inline_text_len) != 0) return -1;
        if (impl->inline_mode >= 11 && ansi_write_visible_char(impl, sink, ']') != 0) return -1;
        if (impl->inline_mode == 12) {
            if (ansi_write_visible_char(impl, sink, '(') != 0) return -1;
            if (impl->inline_url_len > 0 && ansi_write_visible(impl, sink, impl->inline_url, impl->inline_url_len) != 0) return -1;
        }
        impl->inline_mode = 5;
        impl->inline_text_len = 0;
        impl->inline_url_len = 0;
        return 0;
    }
    if (impl->inline_mode == 13) {
        if (ansi_write_visible_char(impl, sink, '<') != 0) return -1;
        if (impl->inline_url_len > 0 && ansi_write_visible(impl, sink, impl->inline_url, impl->inline_url_len) != 0) return -1;
        impl->inline_mode = 5;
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
    impl->inline_emph_nested_delim = 0;
    impl->inline_emph_nested_count = 0;
    impl->inline_emph_nested_close_count = 0;
    impl->inline_emph_nested_saw_space = 0;
    impl->inline_entity_len = 0;
    return 0;
}

int ansi_inline_flush_literal(mdf_impl *impl, mdf_sink *sink)
{
    if (ansi_recover_inline_literal(impl, sink) != 0) return -1;
    /* A rejected link resumes its enclosing emphasis. At a structural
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

        adv = ansi_source_decode(impl, text, i, &cp);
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

static int ansi_write_url_fit(mdf_impl *impl, mdf_sink *sink, const char *s, size_t len, int limit)
{
    size_t start;
    size_t i;
    int cols;

    if (limit <= 0) {
        return 0;
    }
    start = url_visible_fit_start(s, len, limit);
    if (start > 0) {
        size_t q;

        for (q = start; q < len; q++) {
            if (s[q] == '?') {
                if (ansi_emit_visible_chunk(impl, sink, s + start, q - start + 1) != 0) return -1;
                if (q + 1 < len) {
                    return ansi_emit_visible_chunk(impl, sink, s + q + 1, len - q - 1);
                }
                return 0;
            }
        }
        return ansi_write_visible(impl, sink, s + start, len - start);
    }
    if ((int)visible_cols(s, len) <= limit) {
        return ansi_write_visible(impl, sink, s, len);
    }
    if (limit == 1) {
        return ansi_write_visible_cstr(impl, sink, "\342\200\246");
    }
    cols = 0;
    for (i = 0; i < len && cols < limit - 1; i++) {
        if (ansi_write_visible_char(impl, sink, s[i]) != 0) return -1;
        if (!utf8_continuation_byte(s[i])) {
            cols++;
        }
    }
    return ansi_write_visible_cstr(impl, sink, "\342\200\246");
}

static int ansi_emit_buffer_append_url_fit(mdf_impl *impl, const char *s, size_t len, int limit)
{
    size_t start;
    size_t off;
    int cols;

    if (limit <= 0 || (int)visible_cols(s, len) <= limit) {
        return mdf_emit_buffer_append(impl, s, len);
    }
    start = url_visible_fit_start(s, len, limit);
    if (start > 0) {
        return mdf_emit_buffer_append(impl, s + start, len - start);
    }
    if (limit == 1) {
        return mdf_emit_buffer_append_cstr(impl, "\342\200\246");
    }
    off = 0;
    cols = 0;
    while (off < len && cols < limit - 1) {
        unsigned long cp;
        size_t adv;
        int width;

        adv = utf8_decode_codepoint(s + off, len - off, &cp);
        if (adv == 0) {
            break;
        }
        width = (int)utf8_display_width(cp);
        if (cols + width > limit - 1) {
            break;
        }
        if (mdf_emit_buffer_append(impl, s + off, adv) != 0) {
            return -1;
        }
        cols += width;
        off += adv;
    }
    return mdf_emit_buffer_append_cstr(impl, "\342\200\246");
}

static void ansi_update_visible_url_fit(mdf_impl *impl, const char *s, size_t len, int limit)
{
    size_t start;
    size_t off;
    int cols;

    if (limit <= 0 || (int)visible_cols(s, len) <= limit) {
        ansi_update_visible_output_state(impl, s, len);
        return;
    }
    start = url_visible_fit_start(s, len, limit);
    if (start > 0) {
        ansi_update_visible_output_state(impl, s + start, len - start);
        return;
    }
    if (limit == 1) {
        ansi_update_visible_output_state(impl, "\342\200\246", 3);
        return;
    }
    off = 0;
    cols = 0;
    while (off < len && cols < limit - 1) {
        unsigned long cp;
        size_t adv;
        int width;

        adv = utf8_decode_codepoint(s + off, len - off, &cp);
        if (adv == 0) {
            break;
        }
        width = (int)utf8_display_width(cp);
        if (cols + width > limit - 1) {
            break;
        }
        ansi_update_visible_output_state(impl, s + off, adv);
        cols += width;
        off += adv;
    }
    ansi_update_visible_output_state(impl, "\342\200\246", 3);
}

static int ansi_capture_autolink_reflow(mdf_impl *impl, mdf_sink *sink,
                                        const char *text, size_t text_len)
{
    const char *saved_pending_inline_style;
    const char *saved_active_inline_style;
    int limit;

    saved_pending_inline_style = impl->ansi_pending_inline_style;
    saved_active_inline_style = impl->ansi_active_inline_style;
    limit = ansi_content_limit(impl);
    if (ansi_terminal_link_wrap(impl)) limit = 0;
    if (ansi_ensure_left_margin(impl, sink) != 0 ||
        mdf_emit_buffer_reset(impl) != 0 ||
        (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append_cstr(impl, mdf_theme_link_text(impl)) != 0) ||
        ansi_emit_buffer_append_url_fit(impl, text, text_len, limit) != 0 ||
        ansi_pending_emit_append(impl, impl->emit_buf, impl->emit_len) != 0 ||
        mdf_emit_buffer_reset(impl) != 0) {
        impl->ansi_pending_inline_style = saved_pending_inline_style;
        impl->ansi_active_inline_style = saved_active_inline_style;
        mdf_impl_mark_oom(impl);
        return -1;
    }
    ansi_update_visible_url_fit(impl, text, text_len, limit);
    impl->ansi_pending_inline_style = saved_pending_inline_style != NULL ?
                                      saved_pending_inline_style : saved_active_inline_style;
    impl->ansi_active_inline_style = NULL;
    if (MDF_ANSI_STYLED(impl)) {
        impl->ansi_pending_style_reset = 1;
    }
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


static int inline_full_emphasis(mdf_impl *impl, const char *text, size_t text_len, const char **inner, size_t *inner_len, const char **style)
{
    char delim;

    if (text_len < 3) {
        return 0;
    }
    delim = text[0];
    if ((delim != '*' && delim != '_') || text[text_len - 1] != delim) {
        return 0;
    }
    if (text_len >= 4 && text[1] == delim && text[text_len - 2] == delim) {
        *inner = text + 2;
        *inner_len = text_len - 4;
        *style = mdf_theme_strong(impl);
        return *inner_len > 0;
    }
    *inner = text + 1;
    *inner_len = text_len - 2;
    *style = mdf_theme_emphasis(impl);
    return *inner_len > 0;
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

static size_t inline_link_label_first_word_cols(mdf_impl *impl, const char *text, size_t text_len)
{
    const char *inner;
    const char *code_rest;
    const char *style;
    size_t inner_len;
    size_t code_rest_len;
    size_t code_cols;

    if (inline_code_span_prefix(text, text_len, &inner, &inner_len, &code_rest, &code_rest_len)) {
        code_cols = visible_first_word_cols(inner, inner_len);
        if (code_cols < visible_cols(inner, inner_len) || code_rest_len == 0) return code_cols;
        return code_cols + visible_first_word_cols(code_rest, code_rest_len);
    }

    if (inline_full_emphasis(impl, text, text_len, &inner, &inner_len, &style)) {
        (void)style;
        return visible_first_word_cols(inner, inner_len);
    }
    return visible_first_word_cols(text, text_len);
}

static size_t inline_link_label_wrap_cols(mdf_impl *impl, const char *text, size_t text_len)
{
    return inline_link_label_first_word_cols(impl, text, text_len);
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
            if (word->uri_scheme_pending == ANSI_URI_SCHEME_PENDING_COLON &&
                cp == '/' && (next_cp == '/' || next_cp == 0)) {
                word->punctuation_pending = next_cp == 0;
                word->uri_scheme_pending = next_cp == 0 ? ANSI_URI_SCHEME_PENDING_SLASH : 0;
                word->uri_slash_start = impl->ansi_pending_emit_len;
                append_style = 1;
            } else if (word->uri_scheme_pending == ANSI_URI_SCHEME_PENDING_SLASH) {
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
                    word->uri_scheme_pending = ANSI_URI_SCHEME_PENDING_COLON;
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
            inline_link_label_first_word_cols(impl, text, text_len) + 1 <= (size_t)impl->opts.width) {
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
    previous_punctuation = mdf_unicode_is_punctuation(previous);
    next_punctuation = mdf_unicode_is_punctuation(next);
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
    previous_punctuation = mdf_unicode_is_punctuation(previous);
    next_punctuation = mdf_unicode_is_punctuation(next);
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

static int ansi_emit_link_label_input_styled_kind(mdf_impl *impl, mdf_sink *sink,
                                                   const char *text, size_t text_len,
                                                   const ansi_link_label_style *style,
                                                   int reset_styles, ansi_sim_kind kind,
                                                   ansi_link_label_word *word)
{
    ansi_sim_style sim_style;

    sim_style = ansi_sim_empty_style;
    if (MDF_ANSI_STYLED(impl) && style != NULL) {
        sim_style.link_label = style;
        sim_style.reset_styles = reset_styles;
    }
    return ansi_emit_link_label_input_kind(impl, sink, text, text_len, &sim_style, kind, word);
}

static int ansi_emit_link_label_input_styled(mdf_impl *impl, mdf_sink *sink,
                                              const char *text, size_t text_len,
                                              const ansi_link_label_style *style,
                                              int reset_styles, ansi_link_label_word *word)
{
    return ansi_emit_link_label_input_styled_kind(impl, sink, text, text_len,
                                                   style, reset_styles, ANSI_SIM_TEXT, word);
}

static int ansi_emit_link_label_literal(mdf_impl *impl, mdf_sink *sink,
                                        const char *text, size_t text_len,
                                        const ansi_link_label_style *style,
                                        int *emitted_segment, ansi_link_label_word *word)
{
    if (text_len == 0) {
        return 0;
    }
    if (ansi_emit_link_label_input_styled(impl, sink, text, text_len,
                                           style, *emitted_segment, word) != 0) {
        return -1;
    }
    *emitted_segment = 1;
    return 0;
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
        impl->ansi_col > ansi_current_prefix_width(impl) &&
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
            avail = impl->opts.width - impl->ansi_col;
            if (avail <= 0) {
                if (ansi_emit_newline(impl, sink) != 0) return -1;
                /* ansi_emit_newline resets terminal styles.  This label can
                 * continue on the next row, so its link styling must be
                 * emitted again with the next visible decision. */
                emitted_style = 0;
                continue;
            }
            if ((int)visible_cols(text + off, rem_len) <= avail) {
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
        off += split;
        if (off < text_len && wrapped) {
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            /* The line break resets SGR, including the link label style. */
            emitted_style = 0;
        }
    }
    return 0;
}

static int ansi_emit_link_label_remainder(mdf_impl *impl, mdf_sink *sink,
                                          const char *text, size_t text_len,
                                          const ansi_link_label_style *link_style,
                                          int *emitted_segment, size_t nesting,
                                          ansi_link_label_word *word)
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
    if (nesting >= ANSI_LINK_LABEL_MAX_NESTING) {
        return ansi_emit_link_label_literal(impl, sink, text, text_len,
                                            link_style, emitted_segment, word);
    }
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
        if (offset > plain_start &&
            ansi_emit_link_label_input_styled(impl, sink, text + plain_start, offset - plain_start,
                                               link_style, *emitted_segment, word) != 0) {
            return -1;
        }
        if (offset > plain_start) {
            *emitted_segment = 1;
        }
        if (!code_span && literal_prefix_len > 0) {
            if (ansi_emit_link_label_input_styled(impl, sink, text + offset, literal_prefix_len,
                                                   link_style, *emitted_segment, word) != 0) {
                return -1;
            }
            *emitted_segment = 1;
        }
        span_style.parent = link_style;
        span_style.style = inline_style;
        if (code_span) {
            /* Inline code owns its foreground, while the surrounding link
             * remains active through OSC8. Keep the link style as a parent. */
            if (ansi_emit_link_label_input_styled_kind(impl, sink, inner, inner_len,
                                                        &span_style, *emitted_segment,
                                                        ANSI_SIM_CODE, word) != 0) return -1;
            *emitted_segment = 1;
        } else {
            if (ansi_emit_link_label_remainder(impl, sink, inner, inner_len, &span_style,
                                               emitted_segment, nesting + 1, word) != 0) return -1;
        }
        offset = (size_t)(rest - text);
        plain_start = offset;
        (void)rest_len;
    }
    if (plain_start < text_len &&
        ansi_emit_link_label_input_styled(impl, sink, text + plain_start, text_len - plain_start,
                                           link_style, *emitted_segment, word) != 0) {
        return -1;
    }
    if (plain_start < text_len) {
        *emitted_segment = 1;
    }
    return 0;
}

static int ansi_emit_link_label(mdf_impl *impl, mdf_sink *sink, const char *text, size_t text_len,
                                const char *prefix_style, int defer_tail)
{
    ansi_link_label_style prefix;
    ansi_link_label_style link;
    ansi_link_label_word word;
    int emitted_segment;
    int rc;

    prefix.parent = NULL;
    prefix.style = prefix_style;
    link.parent = &prefix;
    link.style = mdf_theme_link_text(impl);
    if (ansi_link_label_plain_url(text, text_len)) {
        return ansi_emit_plain_url_link_label(impl, sink, text, text_len,
                                              !MDF_ANSI_STYLED(impl) ? NULL : &link);
    }
    emitted_segment = 0;
    word.punctuation_pending = 0;
    word.leading = 1;
    word.uri_scheme_pending = 0;
    word.uri_slash_start = 0;
    if (defer_tail) {
        impl->ansi_link_tail_cols = 0;
        impl->ansi_link_tail_literal_prefix_len = 0;
        impl->ansi_link_tail_redundant_style_len = 0;
    }
    rc = ansi_emit_link_label_remainder(impl, sink, text, text_len,
                                        MDF_ANSI_STYLED(impl) ? &link : NULL,
                                        &emitted_segment, 0, defer_tail ? &word : NULL);
    if (rc != 0) return rc;
    if (defer_tail && word.uri_scheme_pending == ANSI_URI_SCHEME_PENDING_SLASH &&
        ansi_link_label_flush_unconfirmed_uri(impl, sink, &word) != 0) return -1;
    return defer_tail ? ansi_link_label_finish_word(impl, 1) : 0;
}

static int ansi_emit_link_parts_ex(mdf_impl *impl, mdf_sink *sink,
                                   const char *text, size_t text_len,
                                   const char *url, size_t url_len,
                                   const char *prefix_style,
                                   const char *resume_style)
{
    size_t first_word_cols;
    size_t label_wrap_cols;
    size_t open_prefix_cols;
    size_t wrapped_fallback_cols;
    int outer_paren_context;
    int defer_tail;
    const char *after_link_style;

    after_link_style = resume_style != NULL ? resume_style : prefix_style;
    first_word_cols = inline_link_label_first_word_cols(impl, text, text_len);
    label_wrap_cols = inline_link_label_wrap_cols(impl, text, text_len);
    outer_paren_context = impl->inline_outer_paren_pending;
    open_prefix_cols = outer_paren_context ? 1 : 0;
    wrapped_fallback_cols = visible_cols(url, url_len) + 2;
    if (impl->opts.osc8) {
        defer_tail = impl->format == MDF_FORMAT_ANSI && !impl->table_cell_mode && text_len > 0;
        if (ansi_flush_word(impl, sink) != 0) return -1;
        if (ansi_emit_pending_style_reset(impl, sink) != 0) return -1;
        if (!defer_tail || ansi_link_label_plain_url(text, text_len)) {
            if (ansi_flush_pending_space_for(impl, sink, label_wrap_cols + open_prefix_cols) != 0) return -1;
        }
        if (!defer_tail) {
            if (impl->inline_outer_paren_pending) {
                if (ansi_write_visible_cstr(impl, sink, "(") != 0) return -1;
                if (ansi_flush_word(impl, sink) != 0) return -1;
                impl->inline_outer_paren_pending = 0;
            }
            if (impl->opts.width > 0 &&
                impl->ansi_col > ansi_current_prefix_width(impl) &&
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
        if (ansi_flush_pending_space_for(impl, sink, label_wrap_cols + open_prefix_cols) != 0) return -1;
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
        fallback_cols = 2 + visible_cols(url, url_len) + 1;
        if (outer_paren_context &&
            impl->opts.width > 0 &&
            impl->ansi_col > 0 &&
            impl->ansi_col + (int)fallback_cols + 1 > impl->opts.width) {
            if (label_reset_pending && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            label_reset_pending = 0;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            wrapped_fallback = 1;
        }
        if (outer_paren_context &&
            wrapped_fallback &&
            impl->opts.width > 0 &&
            wrapped_fallback_cols + 1 <= (size_t)impl->opts.width) {
            if (mdf_emit_buffer_reset(impl) != 0 ||
                mdf_emit_buffer_append(impl, "(", 1) != 0 ||
                (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append_cstr(impl, mdf_theme_link_url(impl)) != 0) ||
                mdf_emit_buffer_append(impl, url, url_len) != 0 ||
                (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
                mdf_emit_buffer_append(impl, "))", 2) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (mdf_emit_buffer_commit(impl, sink) != 0) return -1;
            ansi_update_visible_output_state(impl, "(", 1);
            ansi_update_url_output_state(impl, url, url_len);
            ansi_update_visible_output_state(impl, "))", 2);
            impl->pending_wrapped_link_outer_close = 1;
            return 0;
        }
        if (!outer_paren_context &&
            impl->opts.width > 0 &&
            impl->ansi_col > 0 &&
            impl->ansi_col + 1 + (int)wrapped_fallback_cols > impl->opts.width &&
            wrapped_fallback_cols <= (size_t)impl->opts.width) {
            if (label_reset_pending && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            label_reset_pending = 0;
            if (ansi_emit_newline(impl, sink) != 0) return -1;
            /* Emphasis is syntax even when its theme string is suppressed.
             * Resolve this fallback before resuming emphasized text. */
            if (impl->inline_emph_count > 0 ||
                (prefix_style != NULL && prefix_style[0] != '\0')) {
                if (ansi_emit_link_fallback_only(impl, sink, url, url_len, 0) != 0) return -1;
                if (impl->ansi_pending_fallback_emit_valid &&
                    ansi_flush_pending_fallback_emit(impl, sink) != 0) return -1;
                if (impl->pending_fallback_exact &&
                    ansi_flush_pending_exact_fallback(impl, sink, '\0') != 0) return -1;
                return 0;
            }
            return ansi_set_pending_exact_fallback(impl, url, url_len);
        }
        if (!outer_paren_context && impl->opts.width > 0 && url_len > 0 && url[0] == '#') {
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
            if (mdf_emit_buffer_reset(impl) != 0 ||
                mdf_emit_buffer_append(impl, "(", 1) != 0 ||
                (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append_cstr(impl, mdf_theme_link_url(impl)) != 0) ||
                mdf_emit_buffer_append(impl, url, url_len) != 0 ||
                (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
                mdf_emit_buffer_append(impl, ")", 1) != 0 ||
                ansi_flush_pending_fallback_emit(impl, sink) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (ansi_pending_emit_append(impl, impl->emit_buf, impl->emit_len) != 0 ||
                mdf_emit_buffer_reset(impl) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (ansi_pending_link_store(impl, url, url_len, 2, 1) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            impl->ansi_pending_fallback_emit_valid = 1;
            ansi_update_visible_output_state(impl, "(", 1);
            ansi_update_url_output_state(impl, url, url_len);
            ansi_update_visible_output_state(impl, ")", 1);
            return 0;
        }
        if (impl->opts.width > 0 &&
            impl->ansi_col > 0 &&
            impl->ansi_col + 1 + (int)wrapped_fallback_cols <= impl->opts.width) {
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
            if (mdf_emit_buffer_reset(impl) != 0 ||
                mdf_emit_buffer_append(impl, "(", 1) != 0 ||
                (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append_cstr(impl, mdf_theme_link_url(impl)) != 0) ||
                mdf_emit_buffer_append(impl, url, url_len) != 0 ||
                (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
                mdf_emit_buffer_append(impl, ")", 1) != 0 ||
                ansi_flush_pending_fallback_emit(impl, sink) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (ansi_pending_emit_append(impl, impl->emit_buf, impl->emit_len) != 0 ||
                mdf_emit_buffer_reset(impl) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (ansi_pending_link_store(impl, url, url_len, 2, 1) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            impl->ansi_pending_fallback_emit_valid = 1;
            ansi_update_visible_output_state(impl, "(", 1);
            ansi_update_url_output_state(impl, url, url_len);
            ansi_update_visible_output_state(impl, ")", 1);
            return 0;
        }
        if (label_reset_pending) {
            if (mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
            label_reset_pending = 0;
        }
        if (impl->ansi_col <= ansi_current_prefix_width(impl) &&
            impl->opts.width > 0 &&
            wrapped_fallback_cols <= (size_t)impl->opts.width) {
            if (mdf_emit_buffer_reset(impl) != 0 ||
                mdf_emit_buffer_append(impl, "(", 1) != 0 ||
                (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append_cstr(impl, mdf_theme_link_url(impl)) != 0) ||
                mdf_emit_buffer_append(impl, url, url_len) != 0 ||
                (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
                mdf_emit_buffer_append(impl, ")", 1) != 0 ||
                ansi_flush_pending_fallback_emit(impl, sink) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (ansi_pending_emit_append(impl, impl->emit_buf, impl->emit_len) != 0 ||
                mdf_emit_buffer_reset(impl) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            if (ansi_pending_link_store(impl, url, url_len, 2, 1) != 0) {
                mdf_impl_mark_oom(impl);
                return -1;
            }
            impl->ansi_pending_fallback_emit_valid = 1;
            ansi_update_visible_output_state(impl, "(", 1);
            ansi_update_url_output_state(impl, url, url_len);
            ansi_update_visible_output_state(impl, ")", 1);
            return 0;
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
    fallback_cols = 2 + visible_cols(url, url_len) + 1;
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
    if (impl->ansi_col <= ansi_current_prefix_width(impl) &&
        impl->opts.width > 0 &&
        wrapped_fallback_cols <= (size_t)impl->opts.width) {
        if (mdf_emit_buffer_reset(impl) != 0 ||
            mdf_emit_buffer_append(impl, "(", 1) != 0 ||
            (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append_cstr(impl, mdf_theme_link_url(impl)) != 0) ||
            mdf_emit_buffer_append(impl, url, url_len) != 0 ||
            (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append(impl, "\033[0m", 4) != 0) ||
            mdf_emit_buffer_append(impl, outer_paren_context ? "))" : ")", outer_paren_context ? 2 : 1) != 0 ||
            ansi_flush_pending_fallback_emit(impl, sink) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        if (ansi_pending_emit_append(impl, impl->emit_buf, impl->emit_len) != 0 ||
            mdf_emit_buffer_reset(impl) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        if (ansi_pending_link_store(impl, url, url_len, 2,
                                    outer_paren_context ? 2 : 1) != 0) {
            mdf_impl_mark_oom(impl);
            return -1;
        }
        impl->ansi_pending_fallback_emit_valid = 1;
        ansi_update_visible_output_state(impl, "(", 1);
        ansi_update_url_output_state(impl, url, url_len);
        ansi_update_visible_output_state(impl, outer_paren_context ? "))" : ")", outer_paren_context ? 2 : 1);
        if (outer_paren_context) {
            impl->pending_wrapped_link_outer_close = 1;
        }
        impl->ansi_pending_style_reset = 0;
        return 0;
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
                                   int reset_before_link_style)
{
    int limit;
    size_t fitted_len;
    size_t start;
    size_t total_cols;
    int is_email;
    const char *saved_pending_inline_style;
    const char *saved_active_inline_style;

    start = 0;
    fitted_len = text_len;
    limit = ansi_content_limit(impl);
    total_cols = visible_cols(text, text_len);
    is_email = autolink_is_email(text, text_len);
    if (ansi_terminal_link_wrap(impl)) limit = 0;
    if (limit > 0) {
        if ((int)total_cols > limit) {
            start = url_visible_fit_start(text, text_len, limit);
        }
        if (start > 0) {
            fitted_len = text_len - start;
        } else if ((int)total_cols > limit) {
            fitted_len = (size_t)limit;
        }
    }
    if (impl->opts.osc8) {
        if (ansi_flush_word(impl, sink) != 0) return -1;
        if (ansi_flush_pending_space_for(impl, sink, fitted_len) != 0) return -1;
        if (impl->opts.width > 0 && impl->ansi_col > 0 &&
            impl->ansi_col + (int)fitted_len > impl->opts.width &&
            ansi_emit_newline(impl, sink) != 0) return -1;
        if (text_len > 0 && ansi_ensure_left_margin(impl, sink) != 0) return -1;
        if (ansi_begin_osc8_link(impl, sink, is_email ? "mailto:" : "", text, text_len) != 0) return -1;
    } else {
        if (ansi_flush_pending_space_for(impl, sink, fitted_len) != 0) return -1;
        if (text_len > 0 && ansi_ensure_left_margin(impl, sink) != 0) return -1;
    }
    if (reset_before_link_style &&
        MDF_ANSI_STYLED(impl) &&
        impl->ansi_col > ansi_current_prefix_width(impl)) {
        impl->ansi_pending_style_reset = 1;
    }
    saved_pending_inline_style = impl->ansi_pending_inline_style;
    saved_active_inline_style = impl->ansi_active_inline_style;
    if (limit > 0 &&
        start > 0 &&
        (ansi_word_contains_byte(text + start, text_len - start, '/') ||
         ansi_word_contains_byte(text + start, text_len - start, '?'))) {
        size_t off;
        int first;
        const char *link_style;

        impl->ansi_pending_inline_style = NULL;
        impl->ansi_active_inline_style = NULL;
        link_style = !MDF_ANSI_STYLED(impl) ? "" : mdf_theme_link_text(impl);
        off = start;
        first = 1;
        while (off < text_len) {
            unsigned long cp;
            size_t adv;

            adv = utf8_decode_codepoint(text + off, text_len - off, &cp);
            if (adv == 0) {
                break;
            }
            (void)cp;
            if (first && link_style[0] != '\0') {
                if (ansi_emit_styled_visible_chunk(impl, sink, link_style, text + off, adv) != 0) {
                    impl->ansi_pending_inline_style = saved_pending_inline_style;
                    impl->ansi_active_inline_style = saved_active_inline_style;
                    return -1;
                }
                first = 0;
            } else if (ansi_emit_visible_chunk(impl, sink, text + off, adv) != 0) {
                impl->ansi_pending_inline_style = saved_pending_inline_style;
                impl->ansi_active_inline_style = saved_active_inline_style;
                return -1;
            }
            off += adv;
        }
        impl->ansi_pending_inline_style = saved_pending_inline_style != NULL ? saved_pending_inline_style : saved_active_inline_style;
        impl->ansi_active_inline_style = NULL;
        if (impl->opts.osc8) {
            if (ansi_close_osc8_link(impl, sink) != 0) return -1;
        }
        if (MDF_ANSI_STYLED(impl)) {
            impl->ansi_pending_style_reset = 1;
        }
        return 0;
    }
    impl->ansi_pending_inline_style = !MDF_ANSI_STYLED(impl) ? NULL : mdf_theme_link_text(impl);
    impl->ansi_active_inline_style = NULL;
    if (impl->opts.osc8 && start == 0 && (limit <= 0 || (int)total_cols <= limit)) {
        if (ansi_emit_visible_chunk(impl, sink, text, text_len) != 0) {
            impl->ansi_pending_inline_style = saved_pending_inline_style;
            impl->ansi_active_inline_style = saved_active_inline_style;
            return -1;
        }
    } else if (limit > 0 && ((int)total_cols > limit || start > 0)) {
        if (ansi_write_url_fit(impl, sink, text, text_len, limit) != 0) {
            impl->ansi_pending_inline_style = saved_pending_inline_style;
            impl->ansi_active_inline_style = saved_active_inline_style;
            return -1;
        }
    } else if (!impl->opts.osc8 && ansi_autolink_can_attach_trailing_punct(text, text_len, is_email)) {
        if (ansi_flush_pending_code_emit(impl, sink) != 0) {
            impl->ansi_pending_inline_style = saved_pending_inline_style;
            impl->ansi_active_inline_style = saved_active_inline_style;
            return -1;
        }
        ansi_pending_emit_clear(impl);
        impl->ansi_pending_emit_start_col = impl->ansi_col;
        impl->ansi_pending_autolink_emit_valid = 0;
        if (mdf_emit_buffer_reset(impl) != 0 ||
            (MDF_ANSI_STYLED(impl) && mdf_emit_buffer_append_cstr(impl, mdf_theme_link_text(impl)) != 0) ||
            mdf_emit_buffer_append(impl, text, text_len) != 0 ||
            ansi_pending_emit_append(impl, impl->emit_buf, impl->emit_len) != 0 ||
            mdf_emit_buffer_reset(impl) != 0) {
            impl->ansi_pending_inline_style = saved_pending_inline_style;
            impl->ansi_active_inline_style = saved_active_inline_style;
            mdf_impl_mark_oom(impl);
            return -1;
        }
        if (ansi_pending_link_store(impl, text, text_len, 1, 0) != 0) {
            impl->ansi_pending_inline_style = saved_pending_inline_style;
            impl->ansi_active_inline_style = saved_active_inline_style;
            mdf_impl_mark_oom(impl);
            return -1;
        }
        /* The active link style is part of the deferred decision, not the
         * surrounding state that must be restored after a later reflow. */
        impl->ansi_pending_link_state.inline_style =
            saved_pending_inline_style != NULL ? saved_pending_inline_style : saved_active_inline_style;
        impl->ansi_pending_autolink_emit_valid = 1;
        ansi_update_visible_output_state(impl, text, text_len);
    } else if (ansi_write_visible(impl, sink, text, text_len) != 0) {
        impl->ansi_pending_inline_style = saved_pending_inline_style;
        impl->ansi_active_inline_style = saved_active_inline_style;
        return -1;
    }
    if (!impl->ansi_pending_emit_valid && ansi_flush_word(impl, sink) != 0) {
        impl->ansi_pending_inline_style = saved_pending_inline_style;
        impl->ansi_active_inline_style = saved_active_inline_style;
        return -1;
    }
    impl->ansi_pending_inline_style = saved_pending_inline_style != NULL ? saved_pending_inline_style : saved_active_inline_style;
    impl->ansi_active_inline_style = NULL;
    if (impl->opts.osc8) {
        if (ansi_close_osc8_link(impl, sink) != 0) return -1;
    }
    if (MDF_ANSI_STYLED(impl)) {
        impl->ansi_pending_style_reset = 1;
    }
    return 0;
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
        impl->inline_emph_streaming = 2;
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
    impl->ansi_pending_emit_start_col = impl->ansi_col;
    if (impl->ansi_pending_emit_start_col < ansi_current_prefix_width(impl)) {
        impl->ansi_pending_emit_start_col = ansi_current_prefix_width(impl);
    }
    if (impl->ansi_pending_emit_start_col < impl->ansi_wrap_indent) {
        impl->ansi_pending_emit_start_col = impl->ansi_wrap_indent;
    }
    pending.impl = impl;
    pending.oom = 0;
    capture_sink.userdata = &pending;
    capture_sink.write = ansi_pending_emit_write;
    saved_trace = impl->opts.write_trace;
    impl->opts.write_trace.userdata = NULL;
    impl->opts.write_trace.emit = NULL;
    if (recompute_placement && impl->ansi_pending_space) {
        leading_space = 0;
        if (!ansi_line_has_only_list_prefix(impl) &&
            (impl->ansi_active_inline_style == NULL || ansi_active_inline_style_is_code(impl)) &&
            !ansi_word_contains_byte(code, code_len, ' ') &&
            visible_cols(code, code_len) >= 8 &&
            impl->opts.width > 0 &&
            impl->ansi_col > 0 &&
            impl->ansi_col + 1 + (int)visible_cols(code, code_len) <= impl->opts.width) {
            leading_space = 1;
            impl->ansi_pending_space = 0;
            impl->ansi_pending_space_no_split = 0;
            impl->ansi_pending_space_plain = 0;
        } else if (ansi_line_has_only_list_prefix(impl)) {
            size_t first_segment_len;

            first_segment_len = 0;
            while (first_segment_len < code_len) {
                unsigned long cp;
                size_t adv;

                adv = utf8_decode_codepoint(code + first_segment_len,
                                            code_len - first_segment_len,
                                            &cp);
                if (adv == 0) {
                    break;
                }
                first_segment_len += adv;
                if (ansi_inline_code_delim(cp)) {
                    break;
                }
            }
            if (ansi_flush_pending_space_only_for(impl,
                                                  &capture_sink,
                                                  visible_cols(code, first_segment_len)) != 0) {
                impl->opts.write_trace = saved_trace;
                if (pending.oom) {
                    mdf_impl_mark_oom(impl);
                }
                ansi_pending_emit_clear(impl);
                return -1;
            }
        } else if (ansi_flush_pending_space_for(impl, &capture_sink, code_len) != 0) {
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
        if (ansi_pending_emit_append(impl, "(", 1) != 0) {
            impl->opts.write_trace = saved_trace;
            mdf_impl_mark_oom(impl);
            ansi_pending_emit_clear(impl);
            return -1;
        }
        if (!leading_space) {
            impl->ansi_pending_emit_offsets_len = 0;
        }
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

int ansi_reflow_pending_link(mdf_impl *impl)
{
    ansi_pending_emit_sink pending;
    mdf_sink capture_sink;
    mdf_write_trace saved_trace;
    mdf_ansi_pending_state link_state;
    size_t link_len;
    int close_len;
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
    if (impl->ansi_pending_link_kind == 2 &&
        impl->ansi_pending_link_len > 0 && impl->ansi_pending_link[0] == '#') {
        return 0;
    }
    kind = impl->ansi_pending_link_kind;
    link_len = impl->ansi_pending_link_len;
    close_len = impl->ansi_pending_link_close_len;
    link_state = impl->ansi_pending_link_state;
    start_col = link_state.col;
    ansi_restore_pending_state(impl, &link_state);
    ansi_pending_emit_clear_output(impl);
    impl->ansi_pending_autolink_emit_valid = 0;
    impl->ansi_pending_fallback_emit_valid = 0;
    pending.impl = impl;
    pending.oom = 0;
    capture_sink.userdata = &pending;
    capture_sink.write = ansi_pending_emit_write;
    saved_trace = impl->opts.write_trace;
    impl->opts.write_trace.userdata = NULL;
    impl->opts.write_trace.emit = NULL;
    if (kind == 1) {
        size_t display_cols;
        int limit;

        /* The separator before this deferred link may already be committed.
         * Re-evaluate the link at that cursor, but do not replay the
         * separator merely to ask the normal pending-space path to wrap. */
        display_cols = visible_cols(impl->ansi_pending_link, link_len);
        limit = ansi_content_limit(impl);
        if (ansi_terminal_link_wrap(impl)) limit = 0;
        if (limit > 0 && display_cols > (size_t)limit) {
            size_t fit_start;

            fit_start = url_visible_fit_start(impl->ansi_pending_link, link_len, limit);
            display_cols = fit_start > 0 ?
                           visible_cols(impl->ansi_pending_link + fit_start, link_len - fit_start) :
                           (size_t)limit;
        }
        wrapped = impl->opts.width > 0 &&
                  impl->ansi_col > ansi_current_rendered_prefix_width(impl) &&
                  impl->ansi_col + (int)display_cols > impl->opts.width;
        if (wrapped && ansi_emit_newline(impl, &capture_sink) != 0) {
            rc = -1;
        } else {
            rc = ansi_capture_autolink_reflow(impl, &capture_sink,
                                               impl->ansi_pending_link,
                                               link_len);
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
        inputs[2].text = close_len == 2 ? "))" : ")";
        inputs[2].len = close_len;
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
    impl->ansi_pending_link_close_len = close_len;
    impl->ansi_pending_link_state = link_state;
    impl->ansi_pending_emit_start_col = start_col;
    if (kind == 1) {
        impl->ansi_pending_autolink_emit_valid = 1;
    } else {
        impl->ansi_pending_fallback_emit_valid = 1;
    }
    return 0;
}

static int ansi_inline_emit_code(mdf_impl *impl, mdf_sink *sink)
{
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
        if (impl->ansi_pending_space &&
            !ansi_line_has_only_list_prefix(impl) &&
            (impl->ansi_active_inline_style == NULL || ansi_active_inline_style_is_code(impl)) &&
            !ansi_word_contains_byte(code, code_len, ' ') &&
            visible_cols(code, code_len) >= 8 &&
            impl->opts.width > 0 &&
            impl->ansi_col > 0 &&
            impl->ansi_col + 1 + (int)visible_cols(code, code_len) <= impl->opts.width) {
            capture_leading_space = 1;
            impl->ansi_pending_space = 0;
            impl->ansi_pending_space_no_split = 0;
            impl->ansi_pending_space_plain = 0;
        } else if (ansi_line_has_only_list_prefix(impl)) {
            size_t first_segment_len;

            first_segment_len = 0;
            while (first_segment_len < code_len) {
                unsigned long cp;
                size_t adv;

                adv = utf8_decode_codepoint(code + first_segment_len,
                                            code_len - first_segment_len,
                                            &cp);
                if (adv == 0) {
                    break;
                }
                first_segment_len += adv;
                if (ansi_inline_code_delim(cp)) {
                    break;
                }
            }
            if (ansi_flush_pending_space_only_for(impl, sink,
                                                  visible_cols(code, first_segment_len)) != 0) {
                return -1;
            }
        } else if (ansi_flush_pending_space_for(impl, sink, code_len) != 0) {
            return -1;
        }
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
    if (impl->format == MDF_FORMAT_HTML) {
        if (code_len > 0 &&
            ansi_emit_styled_visible_chunk(impl, sink, !MDF_ANSI_STYLED(impl) ? "" : mdf_theme_code_inline(impl), code, code_len) != 0) {
            return -1;
        }
        if (MDF_ANSI_STYLED(impl) && mdf_emit_cstr(impl, sink, "\033[0m") != 0) return -1;
        impl->inline_mode = 0;
        impl->inline_code_len = 0;
        impl->inline_code_delim_len = 0;
        impl->inline_code_pending_ticks = 0;
        return 0;
    }
    if (MDF_ANSI_STYLED(impl) && ansi_emit_styled_prefix(impl, sink, mdf_theme_code_inline(impl)) != 0) return -1;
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
                                       mdf_text_view first, mdf_text_view second,
                                       const mdf_text_view *tail)
{
    mdf_text_view word;

    if (!impl->ansi_pending_space) return 0;
    if (!ansi_word_fits_here(impl, columns, 1) &&
        (impl->ansi_col + 1 == ansi_current_rendered_prefix_width(impl) ||
         (!impl->ansi_pending_space_no_split && mdf_text_join(&word, first, second) == 0 &&
          ansi_can_wrap_after_space(impl, word, tail)))) columns = 0;
    return ansi_flush_pending_space_only_for(impl, sink, columns);
}

/* Punctuation outside an address may surround a styled URL. A path
 * extending beyond the span must stay free of internal style changes. */
static int ansi_style_covers_url(mdf_impl *impl, mdf_text_view plain,
                                 mdf_text_view text, mdf_text_view suffix)
{
    unsigned long before;
    unsigned long after;

    if (!plain.len || ansi_word_in_url(impl) || !ansi_source_is_url_like(impl, text)) return 0;
    before = ansi_source_previous_codepoint(impl, plain, plain.len);
    if (!ansi_is_quote_codepoint(before)) return !suffix.len && (before == '?' || before == '!');
    return !suffix.len || (ansi_source_decode(impl, suffix, 0, &after) && ansi_is_quote_codepoint(after));
}

enum { ANSI_ATTACHED_STYLED = 1, ANSI_ATTACHED_URL };

/* Both completed and still-open emphasis use the same word decision.
 * Return zero without writing if the pieces need separate layout. */
static int ansi_try_attached_word(mdf_impl *impl, mdf_sink *sink, const char *style,
                                  mdf_text_view text, mdf_text_view suffix, size_t columns)
{
    mdf_text_view plain;
    int terminal_url;

    plain = mdf_text_word(&impl->word);
    columns += ansi_pending_word_columns(impl);
    terminal_url = suffix.len > 0 || ansi_attached_word_is_terminal_url(impl, plain, text);
    if (!terminal_url && !ansi_word_fits_here(impl, columns, impl->ansi_pending_space)) {
        if (ansi_word_needs_split(impl, columns)) return 0;
        if (!impl->ansi_pending_space && ansi_emit_newline(impl, sink) != 0) return -1;
    }
    if (terminal_url) {
        if (!ansi_style_covers_url(impl, plain, text, suffix)) style = NULL;
        ansi_clear_final_emphasis(impl);
        /* The suffix already occupies the end of the emphasis store. */
        if (ansi_flush_space_before_url(impl, sink, columns, plain,
                suffix.len ? mdf_text_word(&impl->emph_word) : text, NULL) != 0) return -1;
    } else if (ansi_flush_pending_space_only_for(impl, sink, columns) != 0) return -1;
    if (ansi_emit_attached_sources(impl, sink, plain, style, text, suffix, terminal_url) != 0) return -1;
    if (!terminal_url) {
        ansi_update_visible_source_state(impl, plain);
        ansi_update_visible_source_state(impl, text);
        ansi_update_visible_source_state(impl, suffix);
    }
    mdf_word_clear(&impl->word);
    return style == NULL ? ANSI_ATTACHED_URL : ANSI_ATTACHED_STYLED;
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
    mdf_text_view suffix;
    size_t deferred_suffix;
    size_t emitted;
    size_t text_len;
    size_t first_word_cols;
    size_t first_word_reserve;
    size_t attached_word_cols;
    int single_word;
    int merge_attached_suffix;
    int consumed_trailing_suffix;
    char heading_style_buf[160];

    impl->inline_emph_pending = 0;
    deferred_suffix = 0;
    emitted = 0;
    consumed_trailing_suffix = 0;
    text = mdf_text_word(&impl->emph_word);
    if (impl->inline_emph_url_suffix_start != 0) {
        size_t start;

        start = impl->inline_emph_url_suffix_start - 1;
        /* A new right margin makes the suffix an ordinary pending word.
         * Decide the styled prefix alone, as in a fresh hard-wrapped render. */
        if (ansi_terminal_link_wrap(impl)) {
            suffix = mdf_text_slice(text, start, text.len - start);
        } else {
            impl->emph_word.url_bracket = (unsigned char)ansi_url_bracket_context(impl);
            deferred_suffix = text.len - start;
            emitted = impl->word.url_prefix_len + impl->word.len + start;
            suffix = mdf_text_memory(NULL, 0);
        }
        text = mdf_text_slice(text, 0, start);
        impl->inline_emph_url_suffix_start = 0;
    } else {
        suffix = mdf_text_memory(NULL, 0);
    }
    text_len = text.len;
    if (text_len == 0 && impl->inline_emph_after_word && impl->emph_word.truncated) {
        impl->ansi_pending_attached_style = NULL;
        ansi_inline_clear_emphasis_state(impl);
        return ansi_flush_word(impl, sink);
    }
    /* URL inner markers were resolved from the full input. A truncated
     * visible prefix can itself look like a matched pair. */
    if (impl->inline_emph_count == 2 && text_len >= 2 &&
        !(impl->inline_emph_after_word && ansi_word_in_url(impl)) &&
        ((((char)ansi_source_byte(impl, text, 0)) == '_' && ((char)ansi_source_byte(impl, text, text_len - 1)) == '_') || (((char)ansi_source_byte(impl, text, 0)) == '*' && ((char)ansi_source_byte(impl, text, text_len - 1)) == '*'))) {
        prefix = mdf_theme_emphasis_strong(impl);
        text = mdf_text_slice(text, 1, text.len - 2);
        text_len -= 2;
    } else if (impl->inline_emph_nested_close_count < 0) {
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
        (impl->word.len > 0 || impl->word.url_prefix_len != 0) &&
        single_word) {
        int emitted;

        emitted = ansi_try_attached_word(impl, sink, effective_prefix, text, suffix,
                                         ansi_source_columns(impl, text) + ansi_source_columns(impl, suffix) + reserve_cols);
        if (emitted < 0) return -1;
        if (emitted) {
            if (MDF_ANSI_STYLED(impl)) {
                impl->ansi_pending_style_reset = emitted == ANSI_ATTACHED_STYLED && !suffix.len;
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
        ansi_attached_word_is_terminal_url(impl, text, mdf_text_word(&impl->word))) {
        if (ansi_flush_space_before_url(impl, sink, attached_word_cols, text, mdf_text_word(&impl->word), NULL) != 0)
            return -1;
        /* A leading styled address can carry its style to the end of
         * the word only when no further URL span is pending. */
        if (impl->word.confirmed_url || (impl->word.len && !ansi_source_is_url_like(impl, text))) {
            if (ansi_emit_attached_sources(impl, sink, mdf_text_memory(NULL, 0), NULL,
                                           text, mdf_text_word(&impl->word), 1) != 0) return -1;
        } else {
            if (ansi_emit_styled_source_reset_suffix(impl, sink, effective_prefix,
                    text, mdf_text_word(&impl->word)) != 0) return -1;
            if (impl->heading_open) impl->heading_style_suspended = 1;
        }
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
        if (ansi_emit_styled_source_reset_suffix(impl, sink, style, text, mdf_text_word(&impl->word)) != 0) return -1;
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
    if (deferred_suffix) {
        mdf_word_storage empty;

        /* Keep the decoded tail pending in its existing storage, including
         * its backing file and escape state. Later input can extend it. */
        if (mdf_word_erase(impl, &impl->emph_word, 0,
                           impl->emph_word.len - deferred_suffix) != 0) return -1;
        empty = impl->word;
        impl->word = impl->emph_word;
        impl->emph_word = empty;
        impl->word.url_prefix_len = emitted;
        impl->ansi_prev_char = (char)impl->word.tail[3];
    }
    impl->ansi_pending_attached_style = NULL;
    impl->inline_emph_url_closers = 0;
    impl->inline_mode = 0;
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_count = 0;
    impl->inline_emph_close_count = 0;
    impl->inline_emph_pending = 0;
    impl->inline_emph_after_word = 0;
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
    impl->inline_emph_url_suffix_start = 0;
    impl->inline_emph_url_closers = 0;
    impl->inline_emph_url_inner_offset = 0;
    impl->inline_emph_url_short_count = 0;
    impl->inline_emph_url_opening = 0;
    impl->inline_emph_after_word = 0;
    impl->inline_emph_streaming = 0;
    impl->inline_emph_skip_spaces = 0;
    impl->inline_emph_nested_delim = 0;
    impl->inline_emph_nested_count = 0;
    impl->inline_emph_nested_close_count = 0;
    impl->inline_emph_nested_saw_space = 0;
    ansi_clear_final_emphasis(impl);
}

int ansi_inline_emit_streamed_emphasis_word(mdf_impl *impl, mdf_sink *sink, int closing)
{
    const char *prefix;
    const char *active_prefix;
    size_t word_cols;
    char heading_style_buf[160];

    if ((impl->inline_emph_url_inner_offset || impl->inline_emph_url_short_count) &&
        ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
    if (impl->inline_emph_streaming >= 2) return ansi_flush_word(impl, sink);
    if (impl->emph_word.len == 0) {
        if (impl->emph_word.truncated && impl->inline_emph_after_word) {
            if (ansi_flush_word(impl, sink) != 0) return -1;
            impl->inline_emph_after_word = 0;
            mdf_word_clear(&impl->emph_word);
        }
        return 0;
    }
    if (impl->inline_emph_streaming == 1 &&
        impl->inline_emph_nested_delim == 0 &&
        impl->inline_emph_count == 2 &&
        !(impl->inline_emph_after_word && ansi_word_in_url(impl)) &&
        impl->emph_word.len > 0 &&
        (((char)mdf_word_byte(impl, &impl->emph_word, 0)) == '_' || ((char)mdf_word_byte(impl, &impl->emph_word, 0)) == '*') &&
        ((char)mdf_word_byte(impl, &impl->emph_word, 0)) != impl->inline_emph_delim) {
        impl->inline_emph_nested_delim = ((char)mdf_word_byte(impl, &impl->emph_word, 0));
        if (mdf_word_erase(impl, &impl->emph_word, 0, 1) != 0) return -1;
        if (impl->emph_word.len == 0) {
            return 0;
        }
    }
    word_cols = ansi_source_columns(impl, mdf_text_word(&impl->emph_word));
    prefix = ansi_inline_emphasis_prefix(impl, closing ? 1 : 0, heading_style_buf, sizeof(heading_style_buf));
    active_prefix = ansi_inline_emphasis_prefix(impl, 1, NULL, 0);
    if (impl->inline_emph_after_word &&
        (impl->word.len > 0 || impl->word.url_prefix_len != 0) &&
        impl->emph_word.len > 0 &&
        !ansi_source_contains_space(impl, mdf_text_word(&impl->emph_word))) {
        int emitted;

        emitted = ansi_try_attached_word(impl, sink, prefix, mdf_text_word(&impl->emph_word),
                                         mdf_text_memory(NULL, 0), word_cols);
        if (emitted < 0) return -1;
        if (emitted) {
            if (MDF_ANSI_STYLED(impl)) {
                if (emitted == ANSI_ATTACHED_URL) impl->ansi_pending_inline_style = active_prefix;
                else impl->ansi_active_inline_style = active_prefix;
            }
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

/* Adjacent nested markers require a matching outer delimiter. A pair
 * starting later in the payload resolves independently of the outer one. */
static int ansi_resolve_url_closers(mdf_impl *impl, mdf_sink *sink, int outer)
{
    if (outer && impl->inline_emph_url_closers == impl->inline_emph_nested_close_count) {
        impl->inline_emph_nested_close_count = -1;
        impl->inline_emph_url_closers = 0;
    }
    while (impl->inline_emph_url_closers) {
        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, impl->inline_emph_nested_delim) != 0)
            return -1;
        impl->inline_emph_url_closers--;
    }
    return 0;
}

static int ansi_restore_url_short_run(mdf_impl *impl)
{
    int rc;

    rc = mdf_word_insert_markers(impl, ansi_emphasis_payload(impl), 0,
            impl->inline_emph_url_short_offset, impl->inline_emph_delim, impl->inline_emph_url_short_count);
    impl->inline_emph_url_short_count = 0;
    return rc;
}

static int ansi_inline_flush_unmatched_nested_emphasis(mdf_impl *impl, mdf_sink *sink)
{
    int i;

    /* Restore later markers first so earlier offsets remain valid. */
    if (impl->inline_emph_url_short_count &&
        (!impl->inline_emph_url_inner_offset || impl->inline_emph_url_short_last) &&
        ansi_restore_url_short_run(impl) != 0) return -1;

    if (impl->inline_emph_nested_delim != 0 &&
        impl->inline_emph_nested_count == 0 &&
        impl->inline_emph_nested_close_count < 0) {
        impl->inline_emph_nested_delim = 0;
        impl->inline_emph_nested_close_count = 0;
        impl->inline_emph_nested_saw_space = 0;
        return 0;
    }
    if (impl->inline_emph_nested_delim != 0 &&
        impl->inline_emph_nested_count == 0 &&
        impl->inline_emph_nested_close_count > 0) {
        /* Until the outer span ends these bytes may still be syntax.
         * Charge only a literal opener against the shared URL budget. */
        if (impl->inline_emph_url_inner_offset ||
            (impl->inline_emph_after_word && impl->inline_emph_streaming == 1)) {
            size_t prefix;

            prefix = impl->inline_emph_after_word && impl->inline_emph_streaming < 2 ?
                     impl->word.url_prefix_len + impl->word.len : 0;
            if (ansi_resolve_url_closers(impl, sink, 0) != 0) return -1;
            if (mdf_word_insert_markers(impl, ansi_emphasis_payload(impl), prefix,
                    impl->inline_emph_url_inner_offset, impl->inline_emph_nested_delim,
                    (size_t)impl->inline_emph_nested_close_count) != 0) return -1;
            impl->inline_emph_url_inner_offset = 0;
            if (impl->inline_emph_url_short_count && ansi_restore_url_short_run(impl) != 0) return -1;
            impl->inline_emph_nested_close_count = 0;
        }
        while (impl->inline_emph_nested_close_count > 0) {
            if (ansi_write_visible_char(impl, sink, impl->inline_emph_nested_delim) != 0) return -1;
            impl->inline_emph_nested_close_count--;
        }
        impl->inline_emph_nested_delim = 0;
        impl->inline_emph_nested_saw_space = 0;
        return 0;
    }
    if (impl->inline_emph_nested_delim == 0 || impl->inline_emph_nested_count <= 0) {
        return 0;
    }
    if (impl->word.len > 0) {
        if (!impl->inline_emph_nested_saw_space) {
            if (mdf_word_insert_markers(impl, &impl->word, 0, 0, impl->inline_emph_nested_delim,
                                         (size_t)impl->inline_emph_nested_count) != 0) return -1;
            for (i = 0; i < impl->inline_emph_nested_close_count; i++) {
                if (mdf_word_append(impl, &impl->word, &impl->inline_emph_nested_delim, 1) != 0) return -1;
            }
        }
        impl->inline_emph_nested_close_count = 0;
        mdf_word_clear(&impl->emph_word);
        impl->inline_emph_nested_delim = 0;
        impl->inline_emph_nested_count = 0;
        impl->inline_emph_nested_saw_space = 0;
        impl->inline_emph_streaming = 2;
        return 0;
    }
    if (!impl->inline_emph_nested_saw_space) {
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
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_nested_delim = 0;
    impl->inline_emph_nested_count = 0;
    impl->inline_emph_nested_close_count = 0;
    impl->inline_emph_nested_saw_space = 0;
    impl->inline_emph_streaming = 2;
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

/* Storage stops growing at the word limit. Lexical decisions still
 * use the immediately preceding input, including a discarded suffix. */
static char ansi_word_previous(const mdf_word_storage *word)
{
    return word->truncated ? word->discarded_tail : (char)word->tail[3];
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
    return impl->ansi_pending_space && !impl->word.len ? 0 : impl->ansi_prev_char;
}

static int ansi_literal_underscore(mdf_impl *impl)
{
    char prev;

    prev = ansi_inline_previous(impl);
    if (ascii_is_alnum_char(prev)) return impl->inline_mode != 5;
    if (impl->ansi_literal_underscore_run && prev == '_') return 1;
    /* A URL query key may start with an underscore. */
    if (prev != '&' && prev != '?') return 0;
    if (ansi_word_in_url(impl)) return 1;
    return (impl->inline_mode == 5 || impl->inline_emph_pending) &&
           ansi_attached_word_is_terminal_url(impl, mdf_text_word(&impl->word), mdf_text_word(&impl->emph_word));
}

static int ansi_inline_underscore_is_intraword(mdf_impl *impl, const char *src, size_t i, size_t len)
{
    size_t run;

    if (!ascii_is_alnum_char(ansi_inline_previous(impl))) {
        return 0;
    }
    run = 0;
    while (i + run < len && src[i + run] == '_') {
        run++;
    }
    if (i + run >= len) {
        return 1;
    }
    return isalnum((unsigned char)src[i + run]) != 0;
}

int ansi_inline_emit_streamed_emphasis_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (impl->inline_emph_nested_delim != 0 && impl->inline_emph_nested_count > 0) {
        if (c == ' ' || c == '\t' || c == '\n') {
            /* Commit only this word. Once it reaches the sink, unmatched
             * nested openers cannot be reinserted before earlier content. */
            if (impl->word.len > 0) impl->inline_emph_nested_saw_space = 1;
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
            if (impl->inline_emph_nested_close_count >= impl->inline_emph_nested_count) {
                const char *closed_style;
                const char *outer_style;
                char outer_style_buf[160];

                closed_style = NULL;
                outer_style = NULL;
                if (ansi_flush_word(impl, sink) != 0) return -1;
                if (MDF_ANSI_STYLED(impl)) {
                    closed_style = ansi_inline_nested_emphasis_style(impl,
                                                                     impl->inline_emph_nested_count,
                                                                     NULL,
                                                                     0);
                }
                impl->inline_emph_nested_delim = c;
                impl->inline_emph_nested_count = 0;
                impl->inline_emph_nested_close_count = -1;
                impl->inline_emph_nested_saw_space = 0;
                if (MDF_ANSI_STYLED(impl)) {
                    outer_style = ansi_inline_outer_emphasis_prefix(impl,
                                                                    0,
                                                                    outer_style_buf,
                                                                    sizeof(outer_style_buf));
                    if (impl->heading_open) {
                        outer_style = ansi_store_owned_inline_style(impl, outer_style);
                        if (outer_style == NULL) return -1;
                    }
                    impl->ansi_pending_inline_style = outer_style;
                    impl->ansi_active_inline_style = NULL;
                    if (closed_style != NULL && closed_style[0] != '\0') {
                        impl->ansi_pending_style_reset = 1;
                    }
                }
            }
            return 0;
        }
        while (impl->inline_emph_nested_close_count > 0) {
            if (ansi_write_visible_char(impl, sink, impl->inline_emph_nested_delim) != 0) return -1;
            impl->inline_emph_nested_close_count--;
        }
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
            !(impl->inline_emph_count == 2 && impl->emph_word.len == 0) &&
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
            if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) != 0) return -1;
            if (ansi_flush_pending_space_only_for(impl, sink, 0) != 0) return -1;
            impl->inline_emph_nested_delim = c;
            impl->inline_emph_nested_count = 0;
            impl->inline_emph_nested_close_count = 1;
            impl->inline_emph_nested_saw_space = 0;
            mdf_word_clear(&impl->emph_word);
            impl->inline_emph_streaming = 2;
            return 0;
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
        impl->inline_emph_nested_saw_space = 0;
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
        if (ansi_flush_word(impl, sink) != 0) return -1;
        if (ansi_flush_pending_space_only_for(impl, sink, 0) != 0) return -1;
        impl->inline_emph_nested_delim = c;
        impl->inline_emph_nested_count = 0;
        impl->inline_emph_nested_close_count = 1;
        impl->inline_emph_nested_saw_space = 0;
        mdf_word_clear(&impl->emph_word);
        return 0;
    }
    return ansi_write_visible_char(impl, sink, c);
}

static int ansi_inline_emit_streamed_emphasis_literal_char(mdf_impl *impl, mdf_sink *sink, char c)
{
    if (impl->inline_emph_nested_delim != 0 && impl->inline_emph_nested_count > 0) {
        while (impl->inline_emph_nested_close_count > 0) {
            if (ansi_write_visible_char(impl, sink, impl->inline_emph_nested_delim) != 0) {
                return -1;
            }
            impl->inline_emph_nested_close_count--;
        }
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

int ansi_inline_flush_streamed_emphasis_closers(mdf_impl *impl, mdf_sink *sink)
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
        if (impl->inline_emph_nested_delim != 0 &&
            impl->word.len > 0 &&
            ((char)mdf_word_byte(impl, &impl->word, impl->word.len - 1)) == impl->inline_emph_nested_delim) {
            if (mdf_word_shrink(impl, &impl->word, impl->word.len - 1) != 0) return -1;
        }
        impl->inline_mode = 0;
        mdf_word_clear(&impl->emph_word);
        impl->inline_emph_count = 0;
        impl->inline_emph_close_count = 0;
        impl->inline_emph_pending = 0;
        impl->inline_emph_after_word = 0;
        impl->inline_emph_streaming = 0;
        impl->inline_emph_nested_delim = 0;
        impl->inline_emph_nested_count = 0;
        impl->inline_emph_nested_close_count = 0;
        impl->inline_emph_nested_saw_space = 0;
        impl->ansi_pending_attached_style = NULL;
        impl->ansi_pending_style_reset_after_word = 0;
        impl->ansi_pending_final_emph_style = prefix;
        impl->ansi_pending_final_emph_suffix = 0;
        impl->ansi_pending_final_emph_word_suffix = impl->inline_emph_parenthesized;
        impl->ansi_pending_final_emph_base_len = 0;
        impl->inline_emph_parenthesized = 0;
        return 0;
    }
    if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 1) != 0) return -1;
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

/* A shorter run of the enclosing delimiter can be a pair within a
 * URL or a literal wildcard. A shared closing run reserves the outer
 * markers first. No word data is held beyond the first boundary. */
static int ansi_resolve_url_run(mdf_impl *impl, mdf_sink *sink)
{
    int run;
    int closing;

    if (!ansi_emphasis_in_url(impl)) return 0;
    run = impl->inline_emph_close_count;
    closing = run >= impl->inline_emph_count;
    if (closing) run -= impl->inline_emph_count;
    if (impl->inline_emph_url_short_count) {
        if (run == impl->inline_emph_url_short_count) {
            impl->inline_emph_url_short_count = 0;
            run = 0;
        }
    } else if (!closing && !impl->inline_emph_after_word &&
               !(impl->inline_emph_delim == '_' && (ascii_is_alnum_char(ansi_inline_previous(impl)) ||
                                                     ansi_literal_underscore(impl)))) {
        impl->inline_emph_url_short_last = 1;
        impl->inline_emph_url_short_offset = ansi_emphasis_payload(impl)->len;
        impl->inline_emph_url_short_count = (unsigned char)run;
        run = 0;
    }
    if (closing && ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
    impl->inline_emph_close_count = run;
    if (run && ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
    return closing ? ansi_inline_close_streamed_emphasis(impl, sink) : 0;
}

static int ansi_inline_handle_streamed_emphasis_delim(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->inline_emph_close_count < 0) {
        impl->inline_emph_close_count = 0;
    }
    if (!impl->inline_emph_streaming &&
        impl->emph_word.len == 0 &&
        impl->inline_emph_close_count == 0 &&
        impl->inline_emph_count < 3) {
        impl->inline_emph_count++;
    } else {
        impl->inline_emph_close_count++;
        if (impl->inline_emph_close_count == impl->inline_emph_count &&
            !(impl->inline_emph_streaming >= 2 &&
              impl->ansi_pending_space &&
              impl->word.len == 0)) {
            if (ansi_inline_close_streamed_emphasis(impl, sink) != 0) return -1;
        }
    }
    return 0;
}

static const char *ansi_inline_nested_emphasis_style(mdf_impl *impl, int nested_count, char *buf, size_t buf_cap)
{
    int has_emphasis;
    int has_strong;
    const char *style;

    if ((impl->inline_emph_count == 1 && nested_count == 1) ||
        (impl->inline_emph_count == 2 && nested_count == 2)) {
        return impl->heading_open ? ansi_heading_style(impl, impl->heading_level) : "";
    }
    has_emphasis = impl->inline_emph_count == 1 || impl->inline_emph_count >= 3 ||
                   nested_count == 1 || nested_count >= 3;
    has_strong = impl->inline_emph_count >= 2 || nested_count >= 2;
    if (has_emphasis && has_strong) {
        style = mdf_theme_emphasis_strong(impl);
    } else if (has_strong) {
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
    impl->inline_mode = 0;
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
        if (emphasis) impl->inline_emph_streaming = 2;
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

static void ansi_begin_inline_emphasis(mdf_impl *impl, char delim)
{
    if (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE) impl->ansi_punct_pending = ANSI_PUNCT_NONE;
    /* The marker proves the last separator in a bare address such as
     * example.org/_private is internal, even at the storage cutoff. */
    if (ansi_word_has_dot(&impl->word) && ansi_word_has_slash(&impl->word))
        impl->word.confirmed_url = 1;
    impl->inline_mode = 5;
    impl->inline_emph_delim = delim;
    impl->inline_emph_count = 1;
    impl->inline_emph_close_count = 0;
    mdf_word_clear(&impl->emph_word);
    impl->inline_emph_after_word = impl->word.len > 0 || impl->word.url_prefix_len > 0;
    impl->inline_emph_url_closers = 0;
    impl->inline_emph_url_inner_offset = 0;
    impl->inline_emph_url_short_count = 0;
    impl->inline_emph_url_opening = 0;
    impl->inline_emph_parenthesized = 0;
    impl->inline_emph_streaming = 0;
    impl->inline_emph_nested_delim = 0;
    impl->inline_emph_nested_count = 0;
    impl->inline_emph_nested_close_count = 0;
    impl->inline_emph_nested_saw_space = 0;
}

/* A style change decides the preceding URL span, not the word. Transfer
 * its visible byte charge before either emission path clears its storage. */
static int ansi_continue_url(mdf_impl *impl, mdf_sink *sink, char delim)
{
    size_t emitted;
    int bracket;

    bracket = ansi_url_bracket_context(impl);
    emitted = impl->word.url_prefix_len + impl->word.len;
    if (impl->inline_emph_pending) {
        emitted += impl->emph_word.len;
        /* The next span is part of this URL even if the current span
         * already looks like a complete address. */
        impl->word.confirmed_url = 1;
        if (ansi_inline_emit_pending_emphasis(impl, sink, 0) != 0) return -1;
    } else if (ansi_flush_word(impl, sink) != 0) {
        return -1;
    }
    impl->word.url_prefix_len = emitted;
    impl->word.url_bracket = (unsigned char)bracket;
    if (delim) ansi_begin_inline_emphasis(impl, delim);
    return 0;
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
    attached = 0;
    switch (pending) {
    case ANSI_PUNCT_SENTENCE:
        if (byte == 0xe2 || byte == 0xc2) {
            impl->ansi_punct_pending = byte == 0xe2 ? ANSI_PUNCT_UTF8_E2 : ANSI_PUNCT_UTF8_C2;
            return 1;
        }
        attached = ansi_is_quote_char(c) || c == '!' || c == '?';
        break;
    case ANSI_PUNCT_UTF8_E2:
        if (byte == 0x80) {
            impl->ansi_punct_pending = ANSI_PUNCT_UTF8_E280;
            return 1;
        }
        break;
    case ANSI_PUNCT_UTF8_E280:
        attached = byte >= 0x80 && byte <= 0xbf &&
                   ansi_is_quote_codepoint(0x2000u + byte - 0x80u);
        break;
    case ANSI_PUNCT_UTF8_C2:
        attached = byte == 0xa0;
        break;
    }
    prefix = ansi_punct_prefix(pending);
    impl->ansi_punct_pending = ANSI_PUNCT_NONE;
    if (!attached && ansi_flush_word(impl, sink) != 0) return -1;
    if (prefix != NULL && ansi_write_visible_cstr(impl, sink, prefix) != 0) return -1;
    return 0;
}

/* Truncation can leave the dot or slash outside the retained prefix.
 * Both sides of a punctuation boundary must use the same URL evidence. */
static int ansi_punctuation_in_url(mdf_impl *impl)
{
    return ansi_word_in_url(impl) ||
           (impl->word.truncated && ansi_word_has_dot(&impl->word) && ansi_word_has_slash(&impl->word));
}

static int ansi_handle_plain_visible_char(mdf_impl *impl, mdf_sink *sink, char c, char next)
{
    /* Punctuation inside a confirmed URL cannot create a word boundary. */
    if (impl->url_probe_replay == ANSI_REPLAY_URL) return ansi_write_visible_char(impl, sink, c);
    if (impl->ansi_punct_pending == ANSI_PUNCT_QUOTE_ASCII) {
        if (ansi_is_quote_char(c)) {
            impl->ansi_punct_pending = 0;
        } else {
            if (ansi_flush_word(impl, sink) != 0) {
                return -1;
            }
            impl->ansi_punct_pending = 0;
        }
    }
    if (ansi_is_closing_punct_char(c) && impl->word.len > 0 &&
        (ansi_word_previous(&impl->word) == '?' || ansi_word_previous(&impl->word) == '!') &&
        !ansi_punctuation_in_url(impl)) {
        if (ansi_flush_word(impl, sink) != 0) {
            return -1;
        }
    }
    if (ansi_write_visible_char(impl, sink, c) != 0) {
        return -1;
    }
    if (!ansi_word_punctuation(c)) return 0;
    /* Decide from the address before the punctuation. A slash or dot in
     * the following word must never retroactively join two decisions. */
    if (ansi_punctuation_in_url(impl)) return 0;
    if (impl->inline_emph_pending && !impl->inline_emph_after_word &&
        ansi_attached_word_is_terminal_url(impl, mdf_text_word(&impl->emph_word), mdf_text_word(&impl->word))) {
        impl->word.confirmed_url = 1;
        return 0;
    }
    if (c == '?' || c == '!') {
        impl->ansi_punct_pending = ANSI_PUNCT_SENTENCE;
        return 0;
    }
    if (ansi_is_quote_char(next)) return 0;
    if (c == ':' && (impl->word.truncated || ansi_pending_uri_scheme(impl)) &&
        (next == '/' || next == '\0' ||
         (ansi_terminal_link_wrap(impl) && (next == '*' || next == '_')))) {
        /* A feed or style boundary can split the visible ://. */
        impl->ansi_uri_scheme_pending = ANSI_URI_SCHEME_PENDING_COLON;
        return 0;
    }
    if (next == '\0') {
        impl->ansi_punct_pending = ANSI_PUNCT_QUOTE_ASCII;
        return 0;
    }
    return ansi_flush_word(impl, sink);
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
    /* Literal bytes still follow any syntax prefix retained before the escape.
     * Use ordinary word flushing so a deferred URI slash keeps its boundary. */
    if (impl->ansi_uri_scheme_pending && ansi_flush_word(impl, sink) != 0) return -1;
    if (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE &&
        ansi_resolve_sentence_punctuation(impl, sink, c) < 0) return -1;
    if (impl->inline_outer_paren_candidate) {
        if (ansi_write_visible_cstr(impl, sink, "(") != 0) return -1;
        impl->inline_outer_paren_candidate = 0;
    }
    word = impl->inline_emph_url_suffix_start != 0 ? &impl->emph_word : &impl->word;
    if (impl->inline_mode == 5) {
        if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
        if (!(impl->inline_emph_nested_delim != 0 && impl->inline_emph_nested_count > 0) &&
            impl->inline_emph_streaming < 2) word = &impl->emph_word;
        rc = ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c);
    } else {
        rc = ansi_write_visible_char(impl, sink, c);
    }
    if (!word->truncated && word->len > 0) word->escaped_tail = c == '\\';
    return rc;
}

static int ansi_resolve_pending_punctuation(mdf_impl *impl, mdf_sink *sink, char c)
{
    /* Continuing a sentence mark run does not change the URL decision. */
    if (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE && impl->inline_mode == 0 &&
        !impl->ansi_escape_pending && (c == '?' || c == '!'))
        return ansi_write_visible_char(impl, sink, c) == 0 ? 1 : -1;
    /* Escapes, entities and emphasis resolve their own continuation.
     * An already-started UTF-8 sequence must resolve first. */
    if (impl->ansi_punct_pending > ANSI_PUNCT_SENTENCE ||
        (impl->ansi_punct_pending == ANSI_PUNCT_SENTENCE && !impl->ansi_escape_pending &&
         impl->inline_mode != 6 && c != '\\' && c != '&' && c != '*' && c != '_'))
        return ansi_resolve_sentence_punctuation(impl, sink, c);
    return 0;
}

/* Syntax travels separately from the visible word. A tag holds the run
 * before one byte (up to a triple closer and a triple opener), plus an
 * escape/entity flag. Plain stretches cost one tag per 127 bytes at most
 * and a trailing plain stretch needs no tag. */
enum {
    ANSI_PROBE_UNDERSCORE = 1,
    ANSI_PROBE_MARKER = 2,
    ANSI_PROBE_MAX_RUN = 6,
    ANSI_PROBE_ENCODED = 64,
    ANSI_PROBE_PLAIN = 128
};

/* Keep tracking delimiter runs after the byte limit. A run can close
 * the current span and open the next one without any intervening text. */
static unsigned char ansi_probe_next_span(const mdf_impl *impl)
{
    unsigned int markers;
    unsigned int open;

    markers = impl->url_probe_markers;
    open = impl->url_probe_open;
    if (!markers) return (unsigned char)open;
    if (open) {
        if ((markers & ANSI_PROBE_UNDERSCORE) != (open & ANSI_PROBE_UNDERSCORE) ||
            markers < open) return (unsigned char)open;
        markers -= open & ~ANSI_PROBE_UNDERSCORE;
    }
    return markers >= ANSI_PROBE_MARKER ? (unsigned char)markers : 0;
}

enum {
    ANSI_PROBE_DOT = 1,
    ANSI_PROBE_SLASH = 2,
    ANSI_PROBE_COLON = 4,
    ANSI_PROBE_COLON_SLASH = 8,
    ANSI_PROBE_URL = 16
};

/* Track the logical word independently of the retained prefix. A dot
 * needs another visible byte, while a slash can complete a URL itself. */
static void ansi_probe_note_visible(mdf_impl *impl, char c)
{
    mdf_word_storage *first;
    mdf_word_storage *last;
    unsigned int evidence;

    evidence = impl->url_probe_evidence;
    if (!impl->url_probe.len && !impl->url_probe.truncated) {
        ansi_url_parts(impl, &first, &last);
        if (ansi_word_has_dot(first) || ansi_word_has_dot(last)) evidence |= ANSI_PROBE_DOT;
        if (ansi_word_has_slash(first) || ansi_word_has_slash(last)) evidence |= ANSI_PROBE_SLASH;
        if (!last->len && !last->truncated) last = first;
        if (ansi_word_previous(last) == ':') evidence |= ANSI_PROBE_COLON;
        /* The first slash may be the only byte of the second part,
         * even when none of that part fit the retained prefix. */
        if (last != first && last->head_len == 1) {
            if (last->head[0] == '/' && ansi_word_previous(first) == ':')
                evidence |= ANSI_PROBE_COLON_SLASH;
        } else if (last->truncated ? last->discarded_colon_slash :
                   (last->tail[3] == '/' && last->tail[2] == ':')) {
            evidence |= ANSI_PROBE_COLON_SLASH;
        }
    } else if (ansi_word_previous(&impl->url_probe) == '.') {
        evidence |= ANSI_PROBE_DOT;
    }
    if (c == '/') {
        evidence |= ANSI_PROBE_SLASH;
        if (evidence & ANSI_PROBE_COLON_SLASH) evidence |= ANSI_PROBE_URL;
    }
    if ((evidence & ANSI_PROBE_DOT) && (evidence & ANSI_PROBE_SLASH)) evidence |= ANSI_PROBE_URL;
    if (c == '/' && (evidence & ANSI_PROBE_COLON)) evidence |= ANSI_PROBE_COLON_SLASH;
    else evidence &= ~ANSI_PROBE_COLON_SLASH;
    if (c == ':') evidence |= ANSI_PROBE_COLON;
    else evidence &= ~ANSI_PROBE_COLON;
    impl->url_probe_evidence = (unsigned char)evidence;
}

static int ansi_probe_append(mdf_impl *impl, char c, int encoded)
{
    mdf_word_storage *probe;
    unsigned char tag;
    size_t run;
    size_t prefix;

    probe = &impl->url_probe;
    impl->url_probe_open = ansi_probe_next_span(impl);
    ansi_probe_note_visible(impl, encoded && c == ':' ? 0 : c);
    prefix = impl->word.len + impl->emph_word.len;
    if (mdf_word_append_after(impl, probe, prefix, &c, 1) != 0) return -1;
    if (probe->truncated) {
        /* Markers belong to the following byte, which was discarded. */
        impl->url_probe_markers = 0;
        return 0;
    }
    if (!encoded && !impl->url_probe_markers) {
        impl->url_probe_plain++;
        return 0;
    }
    while (impl->url_probe_plain) {
        run = impl->url_probe_plain < 127 ? impl->url_probe_plain : 127;
        tag = (unsigned char)(ANSI_PROBE_PLAIN | run);
        if (mdf_word_append(impl, &impl->url_probe_tags, (const char *)&tag, 1) != 0) return -1;
        impl->url_probe_plain -= run;
    }
    tag = impl->url_probe_markers | (encoded ? ANSI_PROBE_ENCODED : 0);
    impl->url_probe_markers = 0;
    return mdf_word_append(impl, &impl->url_probe_tags, (const char *)&tag, 1);
}

static int ansi_probe_literal_prefix(mdf_impl *impl)
{
    size_t i;

    for (i = 0; i < impl->url_probe_pending_len; i++) {
        if (ansi_probe_append(impl, impl->url_probe_pending[i], 0) != 0) return -1;
    }
    impl->url_probe_pending_len = 0;
    return 0;
}

static int ansi_replay_probe_markers(mdf_impl *impl, mdf_sink *sink, unsigned int markers)
{
    const char *delim;
    size_t count;

    delim = (markers & ANSI_PROBE_UNDERSCORE) ? "_" : "*";
    count = markers / ANSI_PROBE_MARKER;
    while (count > 0) {
        if (ansi_process_text(impl, sink, delim, 1, 0) != 0) return -1;
        count--;
    }
    return 0;
}

/* Replay the same bytewise decisions as the streaming parser. A storage
 * read boundary must never supply lookahead to a punctuation decision. */
static int ansi_replay_probe(mdf_impl *impl, mdf_sink *sink)
{
    size_t pos;
    size_t index;
    size_t plain;
    int tag;
    int token;
    char c;
    const char *source;

    index = 0;
    plain = 0;
    for (pos = 0; pos < impl->url_probe.len; pos++) {
        tag = 0;
        if (!plain && index < impl->url_probe_tags.len) {
            tag = mdf_word_byte(impl, &impl->url_probe_tags, index++);
            if (impl->url_probe_tags.status != MDF_OK) return -1;
            if (tag & ANSI_PROBE_PLAIN) {
                plain = tag & (ANSI_PROBE_PLAIN - 1);
                tag = 0;
            }
        }
        if (plain) plain--;
        if (tag && ansi_replay_probe_markers(impl, sink, tag & (ANSI_PROBE_ENCODED - 1)) != 0) return -1;
        token = mdf_word_byte(impl, &impl->url_probe, pos);
        if (impl->url_probe.status != MDF_OK) return -1;
        if (tag & ANSI_PROBE_ENCODED) {
            if ((size_t)token < sizeof(ansi_entities) / sizeof(ansi_entities[0])) {
                source = ansi_entities[token].source;
                if (ansi_process_text(impl, sink, source, strlen(source), 0) != 0) return -1;
                continue;
            }
            if (ansi_process_text(impl, sink, "\\", 1, 0) != 0) return -1;
        } else if (token == '&' && impl->url_probe_replay == ANSI_REPLAY_URL) {
            /* The probe already ruled out an entity. Keep the query separator
             * literal without reopening an entity across the next boundary. */
            if (ansi_process_text(impl, sink, "\\", 1, 0) != 0) return -1;
        }
        c = (char)token;
        if (ansi_process_text(impl, sink, &c, 1, 0) != 0) return -1;
    }
    if (impl->url_probe.truncated) {
        /* Only a real discarded closer ends a retained emphasis span. */
        if (impl->url_probe_open) impl->url_probe_open = ansi_probe_next_span(impl);
        if (impl->inline_mode == 5 && !impl->url_probe_open)
            return ansi_inline_close_streamed_emphasis(impl, sink);
        if (impl->inline_mode == 0 && impl->url_probe_open) {
            char delim;

            /* A discarded opener still decides the preceding style. In a
             * URL the new span shares the exhausted word budget. */
            delim = (impl->url_probe_open & ANSI_PROBE_UNDERSCORE) ? '_' : '*';
            if (impl->url_probe_replay == ANSI_REPLAY_URL) {
                if (ansi_continue_url(impl, sink, delim) != 0) return -1;
                impl->emph_word.truncated = 1;
                impl->emph_word.discarded_tail = impl->url_probe.discarded_tail;
            } else {
                if (impl->inline_emph_pending &&
                    ansi_inline_emit_pending_emphasis(impl, sink, 0) != 0) return -1;
                if (ansi_flush_word(impl, sink) != 0) return -1;
                ansi_begin_inline_emphasis(impl, delim);
            }
            impl->inline_emph_count = impl->url_probe_open / ANSI_PROBE_MARKER;
            impl->inline_emph_streaming = 1;
        }
        return 0;
    }
    return ansi_replay_probe_markers(impl, sink, impl->url_probe_markers);
}

static int ansi_finish_url_probe(mdf_impl *impl, mdf_sink *sink, int confirmed)
{
    mdf_word_storage *probe;
    int rc;

    probe = &impl->url_probe;
    if (impl->url_probe_replay) return 0;
    if (ansi_probe_literal_prefix(impl) != 0) return -1;
    if (impl->url_probe_evidence & ANSI_PROBE_URL) confirmed = 1;
    if (probe->len == 0 && !impl->url_probe_markers && !probe->truncated) {
        return 0;
    }
    if (confirmed) impl->word.confirmed_url = 1;
    if (confirmed && impl->ansi_pending_space && ansi_terminal_link_wrap(impl)) {
        mdf_word_storage *first;
        mdf_word_storage *last;
        mdf_text_view tail;
        size_t columns;

        ansi_url_parts(impl, &first, &last);
        tail = mdf_text_word(probe);
        columns = ansi_pending_word_columns(impl) + ansi_source_columns(impl, mdf_text_word(&impl->emph_word)) +
                  (probe->non_ascii ? ansi_source_columns(impl, tail) : tail.len);
        if (!ansi_word_fits_here(impl, columns, 1) &&
            ansi_flush_space_before_url(impl, sink, columns, mdf_text_word(first), mdf_text_word(last),
                                        &tail) != 0) return -1;
    }
    impl->url_probe_replay = confirmed ? ANSI_REPLAY_URL : ANSI_REPLAY_PLAIN;
    rc = !confirmed && impl->inline_emph_pending ? ansi_inline_emit_pending_emphasis(impl, sink,
            impl->inline_emph_after_word ? 0 : ansi_pending_word_columns(impl)) : 0;
    if (rc == 0) rc = ansi_replay_probe(impl, sink);
    if (!rc && confirmed && probe->truncated && impl->inline_emph_pending && impl->inline_emph_after_word) {
        /* The suffix continues after the last input byte, even past the cut. */
        impl->emph_word.truncated = 1;
        impl->emph_word.discarded_tail = probe->discarded_tail;
    }
    /* A discarded colon still decides a scheme. On rejection the first
     * slash belongs to the next word, just as in ordinary inline text. */
    if (!rc && !confirmed && probe->truncated && !impl->url_probe_open &&
        (impl->url_probe_evidence & (ANSI_PROBE_COLON | ANSI_PROBE_COLON_SLASH))) {
        rc = ansi_flush_word(impl, sink);
        if (!rc && (impl->url_probe_evidence & ANSI_PROBE_COLON_SLASH))
            rc = ansi_write_visible_char(impl, sink, '/');
    }
    impl->url_probe_replay = 0;
    impl->url_probe_plain = 0;
    impl->url_probe_markers = 0;
    impl->url_probe_open = 0;
    impl->url_probe_evidence = 0;
    mdf_word_clear(&impl->url_probe_tags);
    mdf_word_clear(probe);
    return rc;
}

/* The prefix may span plain text, emphasis and the undecided suffix.
 * Check only the first four visible bytes, using the cached heads even
 * when the word is file-backed. No source or style markers participate. */
static int ansi_probe_has_url_prefix(mdf_impl *impl)
{
    mdf_word_storage *first;
    mdf_word_storage *last;
    char prefix[4];
    size_t n;
    size_t count;

    ansi_url_parts(impl, &first, &last);
    n = first->head_len;
    count = last->head_len;
    if (n + count + impl->url_probe.head_len > sizeof(prefix)) return 0;
    memcpy(prefix, first->head, n);
    memcpy(prefix + n, last->head, count);
    n += count;
    memcpy(prefix + n, impl->url_probe.head, impl->url_probe.head_len);
    return ansi_source_has_url_prefix(NULL, mdf_text_memory(prefix, n + impl->url_probe.head_len));
}

static int ansi_probe_url_continuation(mdf_impl *impl, mdf_sink *sink, char c)
{
    mdf_word_storage *first;
    mdf_word_storage *last;
    mdf_word_storage *probe;
    size_t n;
    size_t i;
    int escaped;

    ansi_url_parts(impl, &first, &last);
    probe = &impl->url_probe;
    n = impl->url_probe_pending_len;
    escaped = n == 1 && impl->url_probe_pending[0] == '\\' && mdf_markdown_escapable_char(c);
    if (!escaped && (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '[' || c == '`' || c == '<'))
        return ansi_finish_url_probe(impl, sink, 0);
    if (!probe->truncated && probe->len == 0 && n == 0 &&
        ansi_attached_word_is_terminal_url(impl, mdf_text_word(first), mdf_text_word(last))) return 0;
    if ((impl->url_probe_evidence & (ANSI_PROBE_COLON | ANSI_PROBE_COLON_SLASH)) &&
        !impl->url_probe_markers && !impl->url_probe_open && c != '/' && c != '*' && c != '_')
        return ansi_finish_url_probe(impl, sink, 0);
    if (escaped) {
        impl->url_probe_pending_len = 0;
    } else {
        if (n > 0 && impl->url_probe_pending[0] == '&' && n < sizeof(impl->url_probe_pending)) {
            impl->url_probe_pending[n] = c;
            for (i = 0; i < sizeof(ansi_entities) / sizeof(ansi_entities[0]); i++) {
                if (strncmp(impl->url_probe_pending, ansi_entities[i].source, n + 1) != 0) continue;
                if (c != ';') {
                    impl->url_probe_pending_len++;
                    return 1;
                }
                impl->url_probe_pending_len = 0;
                if (ansi_probe_append(impl, (char)i, 1) != 0) return -1;
                escaped = 1;
                goto check_url;
            }
        }
        if (ansi_probe_literal_prefix(impl) != 0) return -1;
        /* Emphasis keeps entity spelling literal. Account for the span
         * after any pending delimiters before charging visible bytes. */
        if (c == '\\' || (c == '&' && !ansi_probe_next_span(impl))) {
            impl->url_probe_pending[0] = c;
            impl->url_probe_pending_len = 1;
            return 1;
        }
    }
    if (!escaped && (c == '*' || c == '_')) {
        unsigned int markers;
        int previous;

        markers = impl->url_probe_markers;
        previous = ansi_word_previous(probe->len || probe->truncated ? probe :
                                      (last->len || last->truncated ? last : first));
        /* Intraword underscores are visible unless closing an open span. */
        if (markers == 0 && (c == '*' || (impl->url_probe_open & ANSI_PROBE_UNDERSCORE) ||
                             (!ascii_is_alnum_char(previous) && previous != '_'))) {
            impl->url_probe_markers = (unsigned char)(ANSI_PROBE_MARKER + (c == '_'));
            return 1;
        }
        if (markers && (markers & ANSI_PROBE_UNDERSCORE) == (unsigned int)(c == '_') &&
            markers / ANSI_PROBE_MARKER < ANSI_PROBE_MAX_RUN) {
            impl->url_probe_markers += ANSI_PROBE_MARKER;
            return 1;
        }
    }
    if (ansi_probe_append(impl, c, escaped) != 0) return -1;
check_url:
    /* Include punctuation in the current word's budget, then let normal
     * inline parsing decide the boundary. A colon can still start ://. */
    if ((impl->url_probe_evidence & ANSI_PROBE_URL) || ansi_probe_has_url_prefix(impl)) {
        if (ansi_finish_url_probe(impl, sink, 1) != 0) return -1;
    } else if (!escaped && !impl->url_probe_open && c != ':' && ansi_word_punctuation(c)) {
        int discarded;

        discarded = probe->truncated;
        if (ansi_finish_url_probe(impl, sink, 0) != 0) return -1;
        /* Replay ended before this punctuation. Let the ordinary parser
         * observe it with the original word budget still exhausted. */
        if (discarded) {
            impl->word.truncated = 1;
            return 0;
        }
    }
    return 1;
}

/* Only emphasis runs can intervene between the colon and the slashes.
 * The deciding byte always goes through normal inline parsing. */
static int ansi_probe_scheme_markup(mdf_impl *impl, mdf_sink *sink, char c)
{
    char *markup;
    const char *slash;
    size_t len;
    int first_slash;

    markup = impl->ansi_scheme_markup;
    len = impl->ansi_scheme_markup_len;
    slash = (const char *)memchr(markup, '/', len);
    first_slash = impl->ansi_uri_scheme_pending == ANSI_URI_SCHEME_PENDING_SLASH || slash != NULL;
    if (c == '/' && first_slash) return ansi_finish_scheme_markup(impl, sink, 1);
    if (len == sizeof(impl->ansi_scheme_markup) ||
        (c != '/' && c != '*' && c != '_') ||
        (c != '/' && slash == NULL && (len == 3 || (len && markup[0] != c))))
        return ansi_finish_scheme_markup(impl, sink, 0);
    markup[impl->ansi_scheme_markup_len++] = c;
    return 1;
}

/* The IPv6 host position is the only bracket context that must be
 * carried across an emitted URL prefix. */
static int ansi_url_bracket_context(mdf_impl *impl)
{
    mdf_word_storage *first;
    mdf_word_storage *last;
    mdf_text_view text;

    ansi_url_parts(impl, &first, &last);
    if (!first->len && !last->len && !first->truncated && !last->truncated)
        return impl->word.url_bracket;
    if (ansi_word_previous(last->len || last->truncated ? last : first) != '/') return 0;
    if (first->truncated || last->truncated) return 0;
    if (mdf_text_join(&text, mdf_text_word(first), mdf_text_word(last)) != 0) return 0;
    /* A style transition can emit the first slash by itself. Only a
     * second slash immediately after it opens the host. */
    if (text.len == 1) {
        if (impl->word.url_bracket == ANSI_URL_FIRST_SLASH) return ANSI_URL_HOST;
        return impl->word.url_prefix_len ? 0 : ANSI_URL_FIRST_SLASH;
    }
    if (ansi_source_byte(impl, text, text.len - 2) == ':') return ANSI_URL_FIRST_SLASH;
    return ansi_source_byte(impl, text, text.len - 2) == '/' &&
           (text.len == 2 || ansi_source_byte(impl, text, text.len - 3) == ':') ? ANSI_URL_HOST : 0;
}

static int ansi_url_bracket_kind(mdf_impl *impl)
{
    mdf_word_storage *first;
    mdf_word_storage *last;

    if (!ansi_terminal_link_wrap(impl)) return 0;
    if (ansi_url_bracket_context(impl) == ANSI_URL_HOST) return ANSI_URL_HOST;
    ansi_url_parts(impl, &first, &last);
    return ansi_attached_word_is_url(impl, mdf_text_word(first), mdf_text_word(last)) ? ANSI_URL_TEXT : 0;
}

static int ansi_process_text(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len, int literal_brackets)
{
    size_t i;
    char c;
    int consumed;

    for (i = 0; i < len; i++) {
        c = src[i];
process_inline_input:
        if (impl->ansi_scheme_markup_len ||
            (impl->ansi_uri_scheme_pending && (c == '*' || c == '_') && ansi_terminal_link_wrap(impl))) {
            consumed = ansi_probe_scheme_markup(impl, sink, c);
            if (consumed < 0) return -1;
            if (consumed) continue;
        }
        if (!impl->url_probe_replay && impl->inline_emph_pending &&
            (impl->inline_mode == 0 || impl->inline_mode == 6) &&
            (impl->inline_emph_after_word || impl->url_probe.len || impl->url_probe.truncated ||
             impl->url_probe_markers || (!impl->ansi_escape_pending &&
             (c == '*' || (c == '_' && !ansi_literal_underscore(impl)))))) {
            /* A resize cannot restart an exhausted word budget. Continue
             * scanning discarded syntax until its ordinary boundary. */
            if (!impl->url_probe.truncated && !ansi_terminal_link_wrap(impl)) {
                /* Resolve retained input before accepting the next byte. */
                if (impl->inline_emph_url_suffix_start) {
                    int mode;

                    mode = impl->inline_mode;
                    if (ansi_inline_emit_pending_emphasis(impl, sink, 0) != 0) return -1;
                    impl->inline_mode = mode;
                } else if (ansi_finish_url_probe(impl, sink, 0) != 0) return -1;
            } else if (!impl->inline_emph_url_suffix_start && !impl->word.url_prefix_len &&
                       impl->inline_mode == 0) {
                consumed = ansi_probe_url_continuation(impl, sink, c);
                if (consumed < 0) return -1;
                if (consumed) continue;
            }
        }
        consumed = ansi_resolve_pending_punctuation(impl, sink, c);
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
                    continue;
                }
                if (ansi_flush_link_tail(impl, sink) != 0) return -1;
            }
        }
        if (impl->pending_wrapped_link_outer_close) {
            impl->pending_wrapped_link_outer_close = 0;
            if (c == ')') {
                continue;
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
        if (impl->inline_mode == 0 && impl->ansi_pending_fallback_emit_valid) {
            if (c == ')' || c == '.') {
                if (ansi_emit_pending_fallback_with_char(impl, sink, c) != 0) return -1;
                continue;
            }
            if (ansi_flush_pending_fallback_emit(impl, sink) != 0) return -1;
        }
        if (impl->ansi_pending_autolink_emit_valid) {
            if (ansi_char_attaches_to_pending_code(c)) {
                if (ansi_emit_pending_autolink_with_punct(impl, sink, c) != 0) return -1;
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
            if (impl->ansi_uri_scheme_pending) {
                if (c == '/' &&
                    impl->ansi_uri_scheme_pending == ANSI_URI_SCHEME_PENDING_COLON) {
                    impl->ansi_uri_scheme_pending = ANSI_URI_SCHEME_PENDING_SLASH;
                    continue;
                }
                if (c == '/' &&
                    impl->ansi_uri_scheme_pending == ANSI_URI_SCHEME_PENDING_SLASH) {
                    /* The first slash remains uncommitted until this second
                     * slash proves that :// is a URI delimiter. */
                    if (ansi_write_visible_char(impl, sink, '/') != 0 ||
                        ansi_write_visible_char(impl, sink, c) != 0) {
                        return -1;
                    }
                    if (impl->word.truncated) impl->word.confirmed_url = 1;
                    impl->ansi_uri_scheme_pending = 0;
                    continue;
                }
                if (impl->ansi_uri_scheme_pending == ANSI_URI_SCHEME_PENDING_SLASH) {
                    impl->ansi_uri_scheme_pending = 0;
                    if (ansi_flush_word(impl, sink) != 0 ||
                        ansi_write_visible_char(impl, sink, '/') != 0) {
                        return -1;
                    }
                    goto reprocess_inline_char;
                }
                if (ansi_flush_word(impl, sink) != 0) {
                    return -1;
                }
                goto reprocess_inline_char;
            }
            if (impl->inline_outer_paren_candidate) {
                if (impl->inline_emph_pending && ((c == '[' && !literal_brackets) || c == '`')) {
                    if (ansi_inline_emit_pending_emphasis(impl, sink,
                            impl->inline_emph_after_word ? 0 : ansi_pending_word_columns(impl)) != 0 ||
                        ansi_resolve_pending_punctuation(impl, sink, '(') < 0) return -1;
                }
                if (c == '[' && !literal_brackets) {
                    impl->inline_outer_paren_candidate = 0;
                    ansi_begin_inline_link_text(impl, 1);
                    break;
                }
                if (c == '`') {
                    impl->inline_outer_paren_candidate = 0;
                    impl->inline_outer_paren_pending = 1;
                    goto reprocess_inline_char;
                }
                if (ansi_write_visible_char(impl, sink, '(') != 0) return -1;
                if (c == '*' || c == '_') {
                    impl->inline_outer_paren_candidate = 0;
                    if (impl->inline_emph_url_suffix_start != 0 ||
                        (ansi_terminal_link_wrap(impl) &&
                         (impl->word.truncated || ansi_word_in_url(impl)))) {
                        if (ansi_continue_url(impl, sink, c) != 0) return -1;
                        continue;
                    }
                    if (ansi_flush_word(impl, sink) != 0) return -1;
                    ansi_begin_inline_emphasis(impl, c);
                    impl->inline_emph_parenthesized = 1;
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
                    if (impl->inline_emph_pending && impl->inline_emph_after_word)
                        ansi_begin_attached_url_suffix(impl);
                    /* Only the host is unambiguous. Other brackets can
                     * still start a link, so use the normal label parser. */
                    if (context == ANSI_URL_TEXT) {
                        impl->inline_url_bracket = 1;
                        ansi_begin_inline_link_text(impl, 0);
                    } else if (ansi_write_visible_char(impl, sink, c) != 0) return -1;
                    break;
                }
            }
            if (impl->inline_emph_pending) {
                int literal_underscore;
                int marker;
                int attached;

                literal_underscore = c == '_' && ansi_literal_underscore(impl);
                marker = c == '*' || (c == '_' && !literal_underscore);
                attached = impl->inline_emph_after_word && c != ' ' && c != '\t' && c != '\n' &&
                           c != '\r' && c != '[' && c != '`' && c != '<';
                if (!impl->inline_emph_after_word && literal_underscore) {
                    if (ansi_write_visible_char(impl, sink, c) != 0) return -1;
                    impl->ansi_literal_underscore_run = 1;
                    continue;
                }
                if ((marker || attached) && ansi_attached_word_is_url(impl,
                        mdf_text_word(impl->inline_emph_after_word ? &impl->word : &impl->emph_word),
                        mdf_text_word(impl->inline_emph_after_word ? &impl->emph_word : &impl->word))) {
                    if (marker) {
                        if (ansi_continue_url(impl, sink, c) != 0) return -1;
                        continue;
                    }
                    /* Hard wrapping decides the styled prefix now. The plain
                     * continuation still belongs to the same URL word. */
                    if (ansi_terminal_link_wrap(impl)) {
                        ansi_begin_attached_url_suffix(impl);
                    } else if (ansi_continue_url(impl, sink, 0) != 0) return -1;
                    if (c != '\\' && c != '&' && c != '(') {
                        if (ansi_write_visible_char(impl, sink, c) != 0) return -1;
                        impl->ansi_literal_underscore_run = literal_underscore;
                        continue;
                    }
                } else if (impl->inline_emph_after_word || c == ' ' || c == '\n' ||
                           c == '<' || c == '[' || c == '`' || c == '*' || c == '_') {
                    if (ansi_inline_emit_pending_emphasis(impl, sink, impl->inline_emph_after_word ? 0 : ansi_pending_word_columns(impl)) != 0) return -1;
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
            } else if (c == '`') {
                ansi_begin_inline_code_open(impl);
            } else if (c == '_' && ansi_literal_underscore(impl)) {
                /* An intraword underscore run cannot open emphasis. Keep it
                 * in the pending word, including across input fragments. */
                if (ansi_write_visible_char(impl, sink, c) != 0) {
                    return -1;
                }
                impl->ansi_literal_underscore_run = 1;
            } else if (c == '*' || c == '_') {
                if (ansi_source_is_opening_punct_only(impl, mdf_text_word(&impl->word))) {
                    if (ansi_flush_word(impl, sink) != 0) return -1;
                }
                ansi_begin_inline_emphasis(impl, c);
            } else if (c == '&') {
                ansi_begin_inline_entity(impl);
            } else if (c == '<') {
                ansi_begin_inline_autolink(impl);
            } else {
                if (ansi_handle_plain_visible_char(impl, sink, c, i + 1 < len ? src[i + 1] : '\0') != 0) return -1;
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
                    if (ansi_literal_attached_marker(impl, 0)) {
                        /* The label is outside the URL. Resolve the unmatched
                         * URL marker in the original word before the link. */
                        if (ansi_recover_inline_literal(impl, sink) != 0) return -1;
                        impl->inline_mode = 2;
                    } else {
                        if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) != 0) return -1;
                        impl->inline_mode = 11;
                    }
                }
            }
            if (c == '(') {
                impl->inline_mode = impl->inline_mode == 2 ? 3 : 12;
                impl->inline_url_paren_depth = 0;
                impl->inline_url_escaped = 0;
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
                    if (ansi_inline_emit_code(impl, sink) != 0) return -1;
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
                    if (ansi_inline_emit_code(impl, sink) != 0) return -1;
                }
            } else if (c == '\n') {
                if (ansi_write_backticks(impl, sink, impl->inline_code_pending_ticks) != 0) return -1;
                impl->inline_code_pending_ticks = 0;
                impl->inline_mode = 4;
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
            if ((c == ' ' || c == '\t' || c == '\n') && ansi_literal_attached_marker(impl, 1)) {
                if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
                break;
            }
            if (impl->inline_emph_close_count > 0 && c != impl->inline_emph_delim) {
                if (ansi_resolve_url_run(impl, sink) != 0) return -1;
                if (impl->inline_mode != 5) goto reprocess_inline_char;
            }
            if (impl->inline_emph_url_short_count) {
                if (c == impl->inline_emph_delim) {
                    impl->inline_emph_close_count++;
                    if (impl->inline_emph_close_count == impl->inline_emph_count + impl->inline_emph_url_short_count &&
                        ansi_resolve_url_run(impl, sink) != 0) return -1;
                    break;
                }
                if ((c == ' ' || c == '\t' || c == '\n') &&
                    ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
            }
ansi_case5_reprocess:
            if (impl->inline_emph_url_opening) {
                if (c == impl->inline_emph_nested_delim && impl->inline_emph_nested_close_count < 3) {
                    impl->inline_emph_nested_close_count++;
                    break;
                }
                impl->inline_emph_url_opening = 0;
            }
            if (c == '_' && c != impl->inline_emph_delim && !impl->inline_emph_nested_delim &&
                impl->inline_emph_streaming < 2 && (impl->inline_emph_streaming || impl->inline_emph_count == 1) &&
                ansi_literal_underscore(impl)) {
                if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                impl->ansi_literal_underscore_run = 1;
                break;
            }
            /* A URL wildcard such as *_* has no styled payload. Keep
             * inner markers in delimiter state, never ahead of the URL. */
            if ((c == '*' || c == '_') && c != impl->inline_emph_delim && ansi_emphasis_in_url(impl)) {
                if (!impl->inline_emph_streaming && !impl->inline_emph_nested_delim) {
                    if (c == '_' && impl->inline_emph_count == 1 &&
                        ascii_is_alnum_char(ansi_word_previous(&impl->word))) {
                        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                        break;
                    }
                    impl->inline_emph_nested_delim = c;
                    impl->inline_emph_nested_close_count = 1;
                    break;
                }
                /* An unmatched path marker must not hide a later pair in
                 * the same word. Remember only the insertion point in case
                 * this opener also turns out to be literal. */
                if (!impl->inline_emph_nested_delim) {
                    if (c == '_' && (ascii_is_alnum_char(ansi_inline_previous(impl)) ||
                                     ansi_literal_underscore(impl))) {
                        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                        impl->ansi_literal_underscore_run = 1;
                        break;
                    }
                    impl->inline_emph_url_short_last = 0;
                    impl->inline_emph_url_inner_offset = ansi_emphasis_payload(impl)->len;
                    impl->inline_emph_url_opening = 1;
                    impl->inline_emph_nested_delim = c;
                    impl->inline_emph_nested_close_count = 1;
                    break;
                }
                if (impl->inline_emph_streaming && c == impl->inline_emph_nested_delim &&
                    impl->inline_emph_nested_close_count > 0) {
                    if (impl->inline_emph_url_closers == 3 &&
                        ansi_resolve_url_closers(impl, sink, 0) != 0) return -1;
                    impl->inline_emph_url_closers++;
                    if (impl->inline_emph_url_inner_offset &&
                        impl->inline_emph_url_closers == impl->inline_emph_nested_close_count) {
                        impl->inline_emph_url_inner_offset = 0;
                        impl->inline_emph_url_closers = 0;
                        impl->inline_emph_nested_delim = 0;
                        impl->inline_emph_nested_close_count = 0;
                    }
                    break;
                }
            }
            if (impl->inline_emph_url_closers &&
                ansi_resolve_url_closers(impl, sink, c == impl->inline_emph_delim) != 0) return -1;
            if (impl->inline_emph_nested_delim != 0 &&
                impl->inline_emph_nested_count == 0 &&
                impl->inline_emph_nested_close_count < 0) {
                if (c == impl->inline_emph_nested_delim &&
                    c != impl->inline_emph_delim) {
                    break;
                }
                if (impl->inline_emph_after_word && impl->inline_emph_streaming == 1 &&
                    c == impl->inline_emph_delim) {
                    if (ansi_inline_handle_streamed_emphasis_delim(impl, sink) != 0) return -1;
                    break;
                }
                impl->inline_emph_nested_delim = 0;
                impl->inline_emph_nested_close_count = 0;
                impl->inline_emph_nested_saw_space = 0;
                goto ansi_case5_reprocess;
            }
            if (impl->inline_emph_nested_delim != 0 &&
                impl->inline_emph_nested_count == 0 &&
                impl->inline_emph_nested_close_count > 0) {
                if (c == impl->inline_emph_nested_delim &&
                    impl->inline_emph_nested_close_count < 3) {
                    impl->inline_emph_nested_close_count++;
                    break;
                }
                if (impl->inline_emph_url_inner_offset ||
                    (impl->inline_emph_after_word && impl->inline_emph_streaming < 2)) {
                    if (!impl->inline_emph_streaming &&
                        (c == impl->inline_emph_delim || c == impl->inline_emph_nested_delim)) {
                        if (ansi_inline_flush_literal_char(impl, sink, c) != 0) return -1;
                        break;
                    }
                    /* A shorter run can be a wildcard within the inner pair. */
                    if ((c == impl->inline_emph_delim &&
                         impl->inline_emph_close_count + 1 == impl->inline_emph_count) ||
                        c == ' ' || c == '\t' || c == '\n') {
                        if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
                    }
                    goto ansi_case5_content;
                }
                if (c == ' ' || c == '\t' || c == '\n') {
                    while (impl->inline_emph_nested_close_count > 0) {
                        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, impl->inline_emph_nested_delim) != 0) return -1;
                        impl->inline_emph_nested_close_count--;
                    }
                    impl->inline_emph_nested_delim = 0;
                    impl->inline_emph_nested_saw_space = 0;
                    goto ansi_case5_reprocess;
                }
                impl->inline_emph_nested_count = impl->inline_emph_nested_close_count;
                impl->inline_emph_nested_close_count = 0;
                impl->inline_emph_nested_saw_space = 0;
                impl->ansi_prev_char = 0;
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
                goto ansi_case5_reprocess;
            }
ansi_case5_content:
            if (impl->inline_emph_close_count >= impl->inline_emph_count &&
                c != impl->inline_emph_delim) {
                if (impl->inline_emph_close_count > impl->inline_emph_count ||
                    (impl->inline_emph_streaming >= 2 &&
                     impl->ansi_pending_space &&
                     impl->word.len == 0)) {
                    const char *nested_style;
                    char nested_style_buf[160];

                    if (ansi_flush_word(impl, sink) != 0) return -1;
                    if (ansi_flush_pending_space_only_for(impl, sink, 0) != 0) return -1;
                    impl->inline_emph_nested_delim = impl->inline_emph_delim;
                    impl->inline_emph_nested_count = impl->inline_emph_close_count;
                    impl->inline_emph_nested_close_count = 0;
                    impl->inline_emph_nested_saw_space = 0;
                    impl->inline_emph_close_count = 0;
                    mdf_word_clear(&impl->emph_word);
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
                    goto ansi_case5_reprocess;
                }
                if (ansi_inline_close_streamed_emphasis(impl, sink) != 0) return -1;
                goto reprocess_inline_char;
            }
            if (impl->inline_emph_nested_delim == 0 &&
                impl->inline_emph_close_count > 0 &&
                impl->inline_emph_close_count <= impl->inline_emph_count &&
                c != impl->inline_emph_delim &&
                c != ' ' &&
                c != '\t' &&
                c != '\n') {
                const char *nested_style;
                char nested_style_buf[160];

                if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) != 0) return -1;
                if (ansi_flush_word(impl, sink) != 0) return -1;
                if (ansi_flush_pending_space_only_for(impl, sink, 0) != 0) return -1;
                impl->inline_emph_nested_delim = impl->inline_emph_delim;
                impl->inline_emph_nested_count = impl->inline_emph_close_count;
                impl->inline_emph_nested_close_count = 0;
                impl->inline_emph_nested_saw_space = 0;
                impl->inline_emph_close_count = 0;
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
                goto ansi_case5_reprocess;
            }
            if (impl->inline_emph_nested_delim != 0 && impl->inline_emph_nested_count > 0) {
                if (mdf_markdown_escapable_char(c) && ansi_inline_pop_pending_word_backslash(impl)) {
                    if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                    if (ansi_write_visible_char(impl, sink, c) != 0) return -1;
                    break;
                } else if (impl->inline_emph_nested_close_count == impl->inline_emph_nested_count &&
                    c != impl->inline_emph_nested_delim &&
                    !isalnum((unsigned char)c)) {
                    const char *closed_style;
                    const char *outer_style;
                    char outer_style_buf[160];

                    closed_style = NULL;
                    outer_style = NULL;
                    if (ansi_flush_word(impl, sink) != 0) return -1;
                    if (MDF_ANSI_STYLED(impl)) {
                        closed_style = ansi_inline_nested_emphasis_style(impl,
                                                                         impl->inline_emph_nested_count,
                                                                         NULL,
                                                                         0);
                    }
                    impl->inline_emph_nested_delim = 0;
                    impl->inline_emph_nested_count = 0;
                    impl->inline_emph_nested_close_count = 0;
                    impl->inline_emph_nested_saw_space = 0;
                    if (MDF_ANSI_STYLED(impl)) {
                        outer_style = ansi_inline_outer_emphasis_prefix(impl,
                                                                        0,
                                                                        outer_style_buf,
                                                                        sizeof(outer_style_buf));
                        if (impl->heading_open) {
                            outer_style = ansi_store_owned_inline_style(impl, outer_style);
                            if (outer_style == NULL) return -1;
                        }
                        impl->ansi_pending_inline_style = outer_style;
                        impl->ansi_active_inline_style = NULL;
                        if (closed_style != NULL && closed_style[0] != '\0') {
                            impl->ansi_pending_style_reset = 1;
                        }
                    }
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
                    if (ansi_inline_flush_unmatched_nested_emphasis(impl, sink) != 0) return -1;
                    if (ansi_inline_handle_streamed_emphasis_delim(impl, sink) != 0) return -1;
                    break;
                }
            }
            if (mdf_markdown_escapable_char(c) && ansi_inline_pop_pending_word_backslash(impl)) {
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                if (ansi_write_visible_char(impl, sink, c) != 0) return -1;
                break;
            }
            if (c == impl->inline_emph_delim) {
                if (ansi_inline_handle_streamed_emphasis_delim(impl, sink) != 0) return -1;
            } else if ((c == '*' || c == '_') &&
                       c != impl->inline_emph_delim &&
                       impl->inline_emph_count <= 3 &&
                       !(impl->inline_emph_count == 2 &&
                         impl->inline_emph_nested_delim == c &&
                         impl->inline_emph_nested_count == 0)) {
                size_t word_i;

                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                if (i + 1 < len && (src[i + 1] == ' ' || src[i + 1] == '\t' || src[i + 1] == '\n')) {
                    if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    break;
                }
                if (impl->inline_emph_streaming < 2) {
                    for (word_i = 0; word_i < impl->emph_word.len; word_i++) {
                        if (((char)mdf_word_byte(impl, &impl->emph_word, word_i)) == c) {
                            if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                            break;
                        }
                    }
                    if (word_i < impl->emph_word.len) {
                        break;
                    }
                }
                for (word_i = 0; word_i < impl->word.len; word_i++) {
                    if (((char)mdf_word_byte(impl, &impl->word, word_i)) == c) {
                        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                        break;
                    }
                }
                if (word_i < impl->word.len) {
                    break;
                }
                if (c == '_' && ansi_inline_underscore_is_intraword(impl, src, i, len)) {
                    if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    while (i + 1 < len && src[i + 1] == '_') {
                        i++;
                        if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    }
                    break;
                }
                if (c != '_' && ansi_inline_underscore_is_intraword(impl, src, i, len)) {
                    if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    break;
                }
                if (ansi_inline_emit_streamed_emphasis_char(impl, sink, c) != 0) return -1;
            } else if (c == '[' && !literal_brackets) {
                int context;

                context = ansi_url_bracket_kind(impl);
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                if (context == ANSI_URL_HOST) {
                    if (ansi_inline_emit_streamed_emphasis_literal_char(impl, sink, c) != 0) return -1;
                    break;
                }
                impl->inline_url_bracket = context == ANSI_URL_TEXT || ansi_literal_attached_marker(impl, 0);
                if (!impl->inline_url_bracket && ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) != 0) return -1;
                impl->inline_mode = 10;
                impl->inline_text_len = 0;
                impl->inline_url_len = 0;
            } else if (c == '<') {
                if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
                if (ansi_inline_emit_streamed_emphasis_word(impl, sink, 0) != 0) return -1;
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
                impl->inline_emph_streaming = 2;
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
        case 6:
            if (c == '\\' || ((impl->inline_emph_pending ||
                ansi_word_in_url(impl)) &&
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
        if (ansi_write_newline(impl, sink) != 0) {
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

static int ansi_handle_token_newline(mdf_impl *impl, mdf_sink *sink)
{
    if (impl->inline_mode == 5 && !impl->in_pre) {
        if (impl->ansi_escape_pending) {
            impl->ansi_escape_pending = 0;
            if (ansi_process_escaped_char(impl, sink, '\\') != 0) return -1;
        }
        if (ansi_inline_flush_streamed_emphasis_closers(impl, sink) != 0) return -1;
        if (ansi_inline_emit_streamed_emphasis_char(impl, sink, ' ') != 0) return -1;
        impl->inline_emph_skip_spaces = 1;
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
                return ansi_feed_pre_code(impl, sink, token->text, token->len);
            }
            if (ansi_inline_flush_literal(impl, sink) != 0) return -1;
            if (ansi_flush_pending_space(impl, sink) != 0) return -1;
            if (impl->in_pre && impl->list_item_open && impl->ansi_col == 0 && impl->ansi_wrap_indent > 0) {
                for (i = 0; i < impl->ansi_wrap_indent; i++) {
                    if (mdf_emit_cstr(impl, sink, " ") != 0) return -1;
                    impl->ansi_col++;
                }
            }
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
        if (ansi_flush_pending_space(impl, sink) != 0) return -1;
        impl->in_paragraph = 0;
        impl->heading_open = 1;
        impl->heading_level = token->level;
        impl->heading_style_suspended = 0;
        if (ansi_ensure_left_margin(impl, sink) != 0) return -1;
        if (MDF_ANSI_STYLED(impl)) {
            const char *style;
            size_t style_len;
            char marker[32];
            size_t marker_len;

            style = ansi_heading_style(impl, token->level);
            style_len = strlen(style);
            marker_len = style_len + (size_t)token->level;
            if (marker_len > sizeof(marker)) {
                return -1;
            }
            memcpy(marker, style, style_len);
            for (i = 0; i < token->level; i++) {
                marker[style_len + (size_t)i] = '#';
            }
            if (mdf_emit_all(impl, sink, marker, marker_len) != 0) return -1;
            impl->ansi_col += token->level;
            impl->ansi_prev_char = '#';
        } else {
            for (i = 0; i < token->level; i++) {
                if (ansi_write_visible_cstr(impl, sink, "#") != 0) return -1;
            }
        }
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
        if (ansi_flush_pending_breaks(impl, sink) != 0) return -1;
        ansi_pre_code_reset_line_state(impl);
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
        if (!ansi_flush_ready(impl)) {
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
