#ifndef LIBMDF_WORD_STORAGE_H
#define LIBMDF_WORD_STORAGE_H

#include <stdio.h>
#include "libmdf/mdf.h"

#define MDF_WORD_MEMORY_DEFAULT MDF_WORD_BUFFER_DEFAULT_BYTES
#define MDF_WORD_MEMORY_MAX MDF_WORD_BUFFER_MAX_BYTES
#define MDF_WORD_FILE_MAX MDF_WORD_SPOOL_MAX_BYTES

enum mdf_word_entity_state {
    MDF_WORD_ENTITY_NONE, MDF_WORD_ENTITY_AMP, MDF_WORD_ENTITY_NAME, MDF_WORD_ENTITY_END
};

/* Bounded syntax state. HTML may carry it across a payload write. */
typedef struct mdf_word_head {
    unsigned char bytes[8];
    unsigned short space_prefix;
    unsigned char len;
    unsigned char past_end;
    unsigned char carried;
} mdf_word_head;

/* One undecided word. File backing is explicit and never emits input. */
typedef struct mdf_word_storage {
    char *data;
    size_t len;
    size_t emitted; /* Visible bytes already charged to this word. */
    size_t html_plain_emitted; /* Direct text that an attached style must account for. */
    size_t cap;
    FILE *file;
    size_t cache_start;
    size_t cache_len;
    int append_position;
    int truncated;
    mdf_status status;
    size_t head_offset; /* Start of the current whitespace-delimited prefix. */
    size_t previous_url_offset; /* Start of the first address before a later space. */
    mdf_word_head head;
    unsigned char identifier; /* Digits in the current operand belong to a name. */
    unsigned char continued; /* This segment starts inside an existing lexical word. */
    unsigned char entity_state; /* Lexical &name; suffix, including discarded bytes. */
    unsigned char tail[4];
    /* Lexical state beyond the cut must not change retained layout metadata. */
    unsigned char discarded_tail[4]; /* Last lexical UTF-8 character, including a split at the cut. */
    unsigned char has_question;
    unsigned char previous_url; /* First URL prefix length before nonbreaking whitespace. */
    unsigned char emitted_url; /* A style boundary already emitted this word's URL. */
    size_t numeric_colon;
    int non_ascii;
    int has_angle;
    int escaped_tail;
} mdf_word_storage;

typedef struct mdf_text_piece {
    const char *data;
    mdf_word_storage *word;
    size_t offset;
    size_t len;
} mdf_text_piece;

/* A word, or the bounded join of a word and its adjacent code segment. */
typedef struct mdf_text_view {
    mdf_text_piece parts[2];
    size_t len;
} mdf_text_view;

struct mdf_impl;
size_t mdf_word_url_prefix(const unsigned char *s, size_t len);
size_t mdf_word_address_prefix(const mdf_word_storage *word);
size_t mdf_word_layout_url_prefix(const mdf_word_storage *word, size_t end);
int mdf_word_active(const mdf_word_storage *word);
int mdf_word_pending_scheme(const mdf_word_storage *word);
void mdf_word_note_emitted_byte(mdf_word_storage *word, unsigned char byte);
int mdf_word_append(struct mdf_impl *impl, mdf_word_storage *word, const char *src, size_t len);
/* Include an earlier segment in this word's memory and spool budgets. */
int mdf_word_append_after(struct mdf_impl *impl, mdf_word_storage *word, size_t prefix_len,
                          const char *src, size_t len);
const char *mdf_word_read(struct mdf_impl *impl, mdf_word_storage *word, size_t offset, size_t *len);
int mdf_word_byte(struct mdf_impl *impl, mdf_word_storage *word, size_t offset);
int mdf_word_copy(struct mdf_impl *impl, mdf_word_storage *word, size_t offset, char *dst, size_t len);
int mdf_word_shrink(struct mdf_impl *impl, mdf_word_storage *word, size_t len);
int mdf_word_insert_markers(struct mdf_impl *impl, mdf_word_storage *word, size_t prefix_len,
                            size_t offset, char marker, size_t len);
int mdf_word_erase(struct mdf_impl *impl, mdf_word_storage *word, size_t offset, size_t len);
void mdf_word_clear(mdf_word_storage *word);
void mdf_word_destroy(struct mdf_impl *impl, mdf_word_storage *word);
mdf_text_view mdf_text_memory(const char *data, size_t len);
mdf_text_view mdf_text_word(mdf_word_storage *word);
mdf_text_view mdf_text_slice(mdf_text_view text, size_t offset, size_t len);
int mdf_text_join(mdf_text_view *out, mdf_text_view first, mdf_text_view second);
const char *mdf_text_read(struct mdf_impl *impl, mdf_text_view text, size_t offset, size_t *len);
int mdf_text_byte(struct mdf_impl *impl, mdf_text_view text, size_t offset);
size_t mdf_text_decode(struct mdf_impl *impl, mdf_text_view text, size_t offset, unsigned long *cp);
size_t mdf_text_columns(struct mdf_impl *impl, mdf_text_view text);

#endif
