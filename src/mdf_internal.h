#ifndef LIBMDF_INTERNAL_H
#define LIBMDF_INTERNAL_H

#include "libmdf/mdf.h"
#include "word_storage.h"

typedef mdf mdf_renderer;
int mdf_markdown_escapable_char(char c);

#define MDF_INCREMENTAL_IDLE 0
#define MDF_INCREMENTAL_ACTIVE 1
#define MDF_INCREMENTAL_FINISHED 2
#define MDF_INCREMENTAL_FAILED 3

typedef struct mdf_theme_style {
    const char *name;
    const char *heading[6];
    const char *emphasis;
    const char *strong;
    const char *emphasis_strong;
    const char *code_inline;
    const char *code_block;
    const char *quote;
    const char *quote_text;
    const char *list_marker;
    const char *link_text;
    const char *link_url;
    const char *thematic_break;
    const char *table_header;
    const char *table_wire;
} mdf_theme_style;

/* Escape-free output and boring suppress style independently. */
#define MDF_ANSI_STYLED(impl) (!(impl)->opts.boring && ((impl)->format != MDF_FORMAT_ANSI || (impl)->opts.ansi_mode != MDF_ANSI_OFF))

typedef struct mdf_parser {
    mdf_status (*parse)(struct mdf_parser *self, mdf_source *source, mdf_renderer *renderer, mdf_sink *sink);
    const char *(*error)(const struct mdf_parser *self);
    void (*destroy)(struct mdf_parser *self);
    void *impl;
} mdf_parser;

typedef struct mdf_memory_block {
    struct mdf_memory_block *next;
    size_t cap;
} mdf_memory_block;

typedef struct mdf_memory {
    mdf_allocator backing;
    mdf_memory_options opts;
    mdf_memory_block *free_list;
    size_t retained_bytes;
} mdf_memory;

typedef struct mdf_ansi_pending_state {
    int col;
    int soft_wrap_line;
    int writing_left_margin;
    int left_margin;
    int suppress_left_margin;
    int space;
    int space_no_split;
    int space_plain;
    int style_reset;
    const char *inline_style;
    int quote_text_open;
    int osc8_active;
    int osc8_pending_reopen;
    int line_has_space;
    char prev_char;
    int outer_paren_pending;
    int heading_style_suspended;
    int heading_style_pending_prefix;
} mdf_ansi_pending_state;

/* Only the next undecided placement can move on resize. Its origin
 * excludes every group that has already reached the caller's sink. */
typedef enum mdf_placement_kind {
    ANSI_PLACEMENT_NONE,
    ANSI_LINK_AUTOLINK,
    ANSI_LINK_FALLBACK
} mdf_placement_kind;

typedef struct mdf_ansi_placement {
    char *text;
    size_t len;
    size_t cap;
    mdf_placement_kind kind;
    mdf_ansi_pending_state origin;
} mdf_ansi_placement;

/* Constant-size input decision state; never retains an escape payload. */
typedef struct mdf_plain_filter {
    int mode;
    int string_escape;
    int pending_c2;
    int utf8_left;
} mdf_plain_filter;

typedef mdf_status (*mdf_plain_consumer)(void *userdata, const char *data, size_t len);
mdf_status mdf_plain_filter_feed(mdf_plain_filter *state, const char *data, size_t len,
                                mdf_plain_consumer consume, void *userdata);
mdf_status mdf_plain_filter_finish(mdf_plain_filter *state, mdf_plain_consumer consume, void *userdata);

#define MDF_MAX_LIST_DEPTH 16
#define MDF_LIST_MARKER_CAPACITY 64

typedef enum mdf_inline_mode {
    ANSI_TEXT,
    ANSI_LABEL,
    ANSI_AFTER_LABEL,
    ANSI_DESTINATION,
    ANSI_CODE,
    ANSI_EMPHASIS,
    ANSI_ENTITY,
    ANSI_AUTOLINK,
    ANSI_CODE_OPEN,
    ANSI_INLINE_URL_ENTITY
} mdf_inline_mode;

typedef struct mdf_impl {
    mdf_format format;
    mdf_options opts;
    const mdf_theme_style *theme;
    int theme_name_explicit;
    int width_explicit;
    mdf_plain_filter plain_tokens;
    char *plain_token_input;
    size_t plain_token_input_len;
    size_t plain_token_input_cap;
    mdf_allocator user_allocator;
    mdf_memory memory;
    mdf_allocator allocator;
    mdf_sink sink;
    int sink_bound;
    mdf_sink *active_sink;
    int render_active;
    int emission_active;
    char error[256];
    char emit_fixed[512];
    char *emit_buf;
    size_t emit_len;
    size_t emit_cap;
    size_t emit_max_cap;
    int emit_using_heap;
    int emit_fixed_mode;
    int emit_owns_buf;
    int emit_workspace_owned;
    size_t word_memory_limit;
    int disable_word_spooling;
    /* A reader failure survives completion/clearing of its pending word. */
    mdf_status word_error;
    int in_paragraph;
    int in_pre;
    int html_open;
    int html_body_emitted;
    int html_footer_needs_newline;
    int html_links_blank;
    int html_fragment;
    char *html_font_regular_uri;
    size_t html_font_regular_uri_cap;
    char *html_font_italic_uri;
    size_t html_font_italic_uri_cap;
    char *html_c89_mark_uri;
    size_t html_c89_mark_uri_cap;
    char *html_c89_logo_uri;
    size_t html_c89_logo_uri_cap;
    char *html_title;
    size_t html_title_cap;
    int html_title_auto;
    void *html_state;
    int quote_open;
    enum {
        ANSI_QUOTE_INACTIVE,
        ANSI_QUOTE_OPEN,
        ANSI_QUOTE_CONTINUATION
    } quote_wrap_active;
    int quote_depth;
    int quote_text_open;
    int quote_prefix_indent;
    /* Only lists add gaps between markers. Quote depth itself is unbounded. */
    int quote_gap_depth[MDF_MAX_LIST_DEPTH];
    unsigned char quote_gap_width[MDF_MAX_LIST_DEPTH];
    int quote_gaps;
    int quote_gap_cols;
    int quote_gap_min_width;
    int wrap_list_depth;
    int list_item_open;
    int list_blank_covered;
    int suppress_list_hardbreak_space;
    int suppress_list_marker_padding;
    int pending_list_marker;
    int pending_list_marker_quote_context;
    char pending_list_marker_text[MDF_LIST_MARKER_CAPACITY];
    size_t pending_list_marker_len;
    int heading_open;
    int heading_level;
    int heading_style_suspended;
    int heading_style_pending_prefix;
    int pending_breaks;
    int pending_quote_end;
    int pending_quote_reopen_prefix;
    int source_hard_break;
    int pending_quote_paragraph_separator;
    int pending_list_quote_blank_indent;
    int code_style_open;
    int ansi_col;
    int ansi_soft_wrap_line;
    int ansi_writing_left_margin;
    int ansi_pending_left_margin;
    int ansi_suppress_left_margin;
    int ansi_wrap_indent;
    enum {
        ANSI_NO_QUOTED_LIST,
        ANSI_QUOTED_MARKER,
        ANSI_QUOTED_CONTINUATION
    } ansi_quoted_list;
    int ansi_pending_space;
    int ansi_pending_space_no_split;
    int ansi_pending_space_plain;
    int ansi_pending_style_reset;
    int ansi_pending_style_reset_after_word;
    const char *ansi_pending_attached_style;
    const char *ansi_pending_final_emph_style;
    int ansi_pending_final_emph_suffix;
    int ansi_pending_final_emph_word_suffix;
    size_t ansi_pending_final_emph_base_len;
    const char *ansi_active_inline_style;
    const char *ansi_pending_inline_style;
    char ansi_owned_inline_style[160];
    int ansi_osc8_active;
    int ansi_osc8_pending_reopen;
    const char *ansi_osc8_prefix;
    const char *ansi_osc8_url;
    size_t ansi_osc8_url_len;
    size_t ansi_link_tail_cols;
    size_t ansi_link_tail_literal_prefix_len;
    size_t ansi_link_tail_redundant_style_len;
    size_t ansi_link_tail_leading_space_len;
    size_t ansi_link_tail_leading_space_cols;
    char ansi_link_tail_last_char;
    int ansi_link_tail_pending;
    int ansi_line_has_space;
    char ansi_prev_char;
    unsigned char ansi_literal_punct_prefix;
    unsigned char ansi_punct_pending;
    unsigned char ansi_punct_len;
    char ansi_punct_utf8[3];
    int ansi_escape_pending;
    int ansi_construct_overflow;
    char ansi_emph_marker_pending;
    unsigned char ansi_emph_following_stars;
    unsigned char ansi_emph_left;
    unsigned char ansi_emph_utf8_len;
    char ansi_emph_utf8[4];
    int ansi_literal_marker_run;
    mdf_word_storage word;
    int ansi_flushing_word;
    char *pre_code_buf;
    size_t pre_code_len;
    size_t pre_code_cap;
    int pre_code_prefix_state;
    int pre_code_quote_emitted;
    size_t pre_code_quote_remaining;
    size_t pre_code_scanned;
    size_t pre_code_columns;
    int pre_code_overlong;
    int pre_code_can_wrap;
    int pre_code_elided;
    int pre_code_leading_cols;
    char pre_code_marker[16];
    size_t pre_code_marker_len;
    int pre_code_wrap_indent;
    int table_cell_mode;
    int inline_url_bracket; /* Undecided URL text or link in the label store. */
    /* A link has a single grammar regardless of the surrounding style. */
    int link_in_emphasis;
    mdf_inline_mode inline_mode;
    char *inline_text;
    size_t inline_text_len;
    size_t inline_text_cap;
    int inline_outer_paren_candidate;
    int inline_outer_paren_pending;
    char *inline_url;
    size_t inline_url_len;
    size_t inline_url_cap;
    size_t inline_url_paren_depth;
    int inline_url_escaped;
    char *pending_fallback_url;
    size_t pending_fallback_url_len;
    size_t pending_fallback_url_cap;
    int pending_fallback_exact;
    int pending_wrapped_link_fallback;
    int pending_wrapped_link_outer_paren;
    int pending_wrapped_link_punct_valid;
    char pending_wrapped_link_punct;
    char inline_code_recovering;
    char *inline_code;
    size_t inline_code_len;
    size_t inline_code_cap;
    size_t inline_code_delim_len;
    size_t inline_code_pending_ticks;
    char *ansi_pending_emit;
    size_t ansi_pending_emit_len;
    size_t ansi_pending_emit_cap;
    size_t *ansi_pending_emit_offsets;
    size_t ansi_pending_emit_offsets_len;
    size_t ansi_pending_emit_offsets_cap;
    int ansi_pending_emit_start_col;
    int ansi_pending_emit_valid;
    int ansi_pending_emit_leading_space;
    mdf_ansi_placement placement;
    mdf_word_storage emph_word;
    char inline_emph_delim;
    int inline_emph_count;
    int inline_emph_close_count;
    char inline_url_punct[4]; /* One UTF-8 mark after a closing run. */
    unsigned char inline_url_punct_len;
    unsigned char inline_url_outer_count; /* Outer markers after that mark. */
    int inline_emph_pending;
    int inline_emph_after_word;
    int inline_emph_parenthesized;
    int inline_emph_streaming;
    int inline_emph_skip_spaces;
    char inline_emph_nested_delim;
    char inline_emph_parent_delim;
    unsigned char inline_emph_parent_count;
    unsigned char inline_emph_parent_committed;
    int inline_emph_nested_count;
    size_t inline_emph_attached_surplus; /* Literal opener copies on the first attached child. */
    int inline_emph_nested_close_count;
    unsigned char inline_emph_nested_committed;
    char inline_emph_nested_left;
    unsigned int inline_emph_nested_parens;
    char *inline_entity;
    size_t inline_entity_len;
    size_t inline_entity_cap;
    int inline_html_nbsp_pending;
    int inline_html_nbsp_prev_digit;
    int chart_suppress_centering;
    mdf_parser *render_parser;
    mdf_parser *incremental_parser;
    int incremental_state;
} mdf_impl;

/* Wrap a caller-owned sink while a renderer operation is active.  The wrapper
 * marks only the actual user callback as active, so source callbacks remain
 * free to adjust runtime layout before their next decision is emitted. */
typedef struct mdf_sink_callback_guard {
    mdf_impl *impl;
    mdf_sink *target;
} mdf_sink_callback_guard;

typedef struct mdf_list_level {
    /* Source offsets include up to four task or separator bytes beyond
     * the line prefix. Output offsets use the smaller normalized marker. */
    unsigned short source;
    unsigned short content;
    unsigned char visual;
    unsigned char padding;
    int quote_depth;
    unsigned long next;
} mdf_list_level;

typedef struct mdf_parser_impl {
    mdf_plain_filter plain_input;
    mdf_options opts;
    mdf_allocator allocator;
    char error[256];
    int in_code_block;
    int in_indent_code;
    mdf_list_level list_stack[MDF_MAX_LIST_DEPTH + 1]; /* level zero is outside any list */
    size_t list_stack_len;
    enum {
        LIST_CLOSED,
        LIST_SOFT_BREAK,
        LIST_HARD_BREAK,
        LIST_BLANK_PENDING,
        LIST_BLOCK_BREAK
    } list_boundary;
    int pending_quote_blank_depth;
    unsigned char pending_quote_blank_padding;
    int prev_quote_depth;
    int prev_quote_line_text;
    int prev_hard_break;
    int in_chart_block;
    enum { MDF_NO_SLIDE, MDF_SLIDE_BODY, MDF_SLIDE_END } deck_slide;
    char fence_marker;
    size_t fence_ticks;
    FILE *fence_tail;
    int chart_kind;
    int fence_quote_depth;
    char *fence_buf;
    size_t fence_len;
    size_t fence_cap;
    int incremental_limits;
    int retention_limit_exceeded;
    void *stream_state;
} mdf_parser_impl;

#define MDF_CHART_KIND_HORIZONTAL_BAR 1
#define MDF_CHART_KIND_VERTICAL_BAR 2
#define MDF_CHART_KIND_TILE 3
#define MDF_CHART_FLAG_SORT_ASC 0x100
#define MDF_CHART_FLAG_SORT_DESC 0x200
#define MDF_CHART_FLAG_MONO_BARS 0x400
#define MDF_CHART_FLAG_DISABLE_PERCENTAGE 0x800
#define MDF_CHART_KIND_MASK 0x00ff

typedef struct mdf_table_filter mdf_table_filter;

void mdf_allocator_normalize(mdf_allocator *allocator);
void mdf_allocator_prepare(mdf_allocator *allocator);
void mdf_memory_init(mdf_memory *memory, const mdf_allocator *backing, const mdf_memory_options *opts);
void mdf_memory_destroy(mdf_memory *memory);
mdf_allocator mdf_memory_allocator(mdf_memory *memory);
void *mdf_alloc(mdf_allocator *allocator, size_t size);
void *mdf_realloc_mem(mdf_allocator *allocator, void *ptr, size_t old_size, size_t new_size);
void mdf_free_mem(mdf_allocator *allocator, void *ptr, size_t size);
mdf_status mdf_configure_html_font(mdf_impl *impl);
enum { MDF_C89_MARK, MDF_C89_LOGO, MDF_C89_CSS, MDF_C89_JS };
const unsigned char *mdf_html_c89_asset(int asset, size_t *len);
int html_write_c89_footer(mdf_impl *impl, mdf_sink *sink);
int mdf_path_relative_to(char *dst, size_t cap, const char *from_dir, const char *target_path);
int mdf_path_relative_uri(char *dst, size_t cap, const char *from_dir, const char *target_path);
void mdf_renderer_reset_session_state(mdf_renderer *self);
int mdf_renderer_is_builtin(const mdf_renderer *self);
void mdf_render_reset_state(mdf_impl *impl);
void mdf_render_release_state(mdf_impl *impl);
void mdf_set_error(mdf_renderer *self, const char *msg);
void mdf_parser_set_error(mdf_parser *self, const char *msg);
int mdf_write_all(mdf_sink *sink, const char *src, size_t len);
int mdf_write_cstr(mdf_sink *sink, const char *src);
void mdf_sink_callback_guard_init(mdf_sink_callback_guard *guard,
                                  mdf_impl *impl,
                                  mdf_sink *target,
                                  mdf_sink *wrapped);
int mdf_emit_all(mdf_impl *impl, mdf_sink *sink, const char *src, size_t len);
int mdf_emit_cstr(mdf_impl *impl, mdf_sink *sink, const char *src);
int mdf_emit_buffer_reset(mdf_impl *impl);
int mdf_emit_buffer_reserve(mdf_impl *impl, size_t need);
int mdf_emit_buffer_append(mdf_impl *impl, const char *src, size_t len);
int mdf_emit_buffer_append_cstr(mdf_impl *impl, const char *src);
int mdf_emit_buffer_commit(mdf_impl *impl, mdf_sink *sink);
int ansi_reflow_placement(mdf_impl *impl, size_t trailing_cols);
mdf_status mdf_parser_create(const mdf_options *opts, mdf_parser **out);
void mdf_parser_enable_incremental_limits(mdf_parser *self);
const mdf_theme_style *mdf_theme_resolve(const char *name);
mdf_status mdf_parser_parse(mdf_parser *self, mdf_source *source, mdf_renderer *renderer, mdf_sink *sink);
mdf_status mdf_parser_feed(mdf_parser *self, mdf_renderer *renderer, mdf_sink *sink, const char *data, size_t len);
mdf_status mdf_parser_flush(mdf_parser *self, mdf_renderer *renderer, mdf_sink *sink);
mdf_status mdf_parser_finish_document(mdf_parser *self, mdf_renderer *renderer, mdf_sink *sink);
void mdf_parser_release_stream(mdf_parser *self);
const char *mdf_parser_error(const mdf_parser *self);
void mdf_parser_destroy(mdf_parser *self);
mdf_status mdf_renderer_write_token_internal(mdf_renderer *self, const mdf_token *token, mdf_sink *sink);
mdf_status mdf_renderer_finish_internal(mdf_renderer *self, mdf_sink *sink);
mdf_status mdf_renderer_begin_internal(mdf_renderer *self, mdf_sink *sink);
mdf_status mdf_parse_stream(mdf_parser *self, mdf_source *source, mdf_renderer *renderer, mdf_sink *sink);
/* Sanitize untrusted Markdown before it is rendered into ANSI that a pager
 * may subsequently treat as styled terminal output. */
mdf_status mdf_pager_sanitize_markdown_source(mdf_source *source, mdf_sink *sink,
                                              const mdf_options *render_options);

#endif
