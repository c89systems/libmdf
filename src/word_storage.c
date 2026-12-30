#include "render_internal.h"
#include "unicode_classify.h"

static int word_fail(mdf_impl *impl, mdf_word_storage *word, const char *message)
{
    word->status = MDF_ERROR_IO;
    impl->word_error = MDF_ERROR_IO;
    strncpy(impl->error, message, sizeof(impl->error) - 1);
    impl->error[sizeof(impl->error) - 1] = '\0';
    return -1;
}

static int word_reserve(mdf_impl *impl, mdf_word_storage *word, size_t need)
{
    size_t cap;
    size_t maximum;
    char *next;

    if (need <= word->cap) return 0;
    maximum = impl->word_memory_limit + 1;
    if (need > maximum) return word_fail(impl, word, "word memory limit exceeded");
    cap = word->cap == 0 ? 64 : word->cap;
    while (cap < need) cap *= 2;
    if (cap > maximum) cap = maximum;
    next = (char *)mdf_realloc_mem(&impl->allocator, word->data, word->cap, cap);
    if (next == NULL) {
        word->status = MDF_ERROR_NOMEM;
        impl->word_error = MDF_ERROR_NOMEM;
        mdf_impl_mark_oom(impl);
        return -1;
    }
    word->data = next;
    word->cap = cap;
    return 0;
}

/* Only the beginning of a single contiguous word can establish a bare
 * address. The head also covers prefixes cut by the caller's word limit. */
static int word_prefix_matches(const unsigned char *s, size_t len, const char *prefix)
{
    size_t i;

    for (i = 0; prefix[i]; i++) {
        unsigned char c;

        if (i >= len) return 0;
        /* Schemes use ASCII case even when the host locale folds I in GIT:// to a dotless i. */
        c = s[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != prefix[i]) return 0;
    }
    return 1;
}

size_t mdf_word_url_prefix(const unsigned char *s, size_t len)
{
    if (len < 2) return 0;
    if (s[0] == '/' && s[1] == '/') return 2;
    if (s[0] == 'w' || s[0] == 'W') return word_prefix_matches(s, len, "www.") ? 4 : 0;
    if (s[0] == 'f' || s[0] == 'F') return word_prefix_matches(s, len, "ftp://") ? 6 : 0;
    if (s[0] == 'g' || s[0] == 'G') return word_prefix_matches(s, len, "git://") ? 6 : 0;
    if (s[0] != 'h' && s[0] != 'H') return 0;
    if (word_prefix_matches(s, len, "https://")) return 8;
    return word_prefix_matches(s, len, "http://") ? 7 : 0;
}

/* The storage boundary between styles is invisible to the address
 * grammar. Only whitespace within a continuation starts a fresh head. */
static size_t word_address_head_len(const mdf_word_storage *word)
{
    return word->continued && !word->head_offset && !word->head.carried ? 0 : word->head.len;
}

size_t mdf_word_address_prefix(const mdf_word_storage *word)
{
    return mdf_word_url_prefix(word->head.bytes, word_address_head_len(word));
}

/* The lexical head keeps advancing after truncation so that delimiters
 * still parse correctly. Only a prefix inside the retained range can
 * affect wrapping, including before a discarded nonbreaking space. */
size_t mdf_word_layout_url_prefix(const mdf_word_storage *word, size_t end)
{
    size_t n;

    if (word->previous_url)
        return end >= word->previous_url_offset + word->previous_url ? word->previous_url : 0;
    if (word->head.carried || end <= word->head_offset) return 0;
    n = mdf_word_address_prefix(word);
    return n <= end - word->head_offset ? n : 0;
}

/* A style may have emitted the retained prefix, or the very first
 * character may exceed the budget. Neither ends the source word. */
int mdf_word_active(const mdf_word_storage *word)
{
    return word->len || word->emitted || word->html_plain_emitted || word->truncated;
}

int mdf_word_pending_scheme(const mdf_word_storage *word)
{
    size_t n;

    n = word_address_head_len(word);
    return (n == 4 && (word_prefix_matches(word->head.bytes, 4, "ftp:") ||
                      word_prefix_matches(word->head.bytes, 4, "git:"))) ||
           (n == 5 && word_prefix_matches(word->head.bytes, 5, "http:")) ||
           (n == 6 && word_prefix_matches(word->head.bytes, 6, "https:"));
}

static void word_note_syntax(mdf_word_storage *word, unsigned char byte, size_t offset)
{
    int space;

    /* A semicolon ending an entity is part of the text in emphasis.
     * Recognize its shape without retaining or decoding the name. */
    if (byte == '&') word->entity_state = MDF_WORD_ENTITY_AMP;
    else if (word->entity_state) {
        if (word->entity_state == MDF_WORD_ENTITY_NAME && byte == ';')
            word->entity_state = MDF_WORD_ENTITY_END;
        else if (word->entity_state != MDF_WORD_ENTITY_END &&
                 ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                  (byte >= '0' && byte <= '9') || (word->entity_state == MDF_WORD_ENTITY_AMP && byte == '#')))
            word->entity_state = MDF_WORD_ENTITY_NAME;
        else word->entity_state = MDF_WORD_ENTITY_NONE;
    }

    /* A visible space restarts address recognition.
     * The layout word and its byte charge survive a nonbreaking space. */
    space = 0;
    if (word->head.space_prefix || (byte >= 0xc2 && byte <= 0xe3)) {
        space = mdf_unicode_space_step(word->head.space_prefix, byte);
        word->head.space_prefix = space > 0 ? (unsigned short)space : 0;
    }
    if ((byte <= ' ' && mdf_unicode_is_whitespace(byte)) || space < 0) {
        if (!word->previous_url) {
            word->previous_url = (unsigned char)mdf_word_layout_url_prefix(word, offset);
            word->previous_url_offset = word->head_offset;
        }
        word->head_offset = offset + 1;
        word->head.len = 0;
        word->head.past_end = 0;
        word->head.carried = 0;
        word->identifier = 0;
        return;
    }
    /* Decimal points and digits continue either a number or a name.
     * Operators start another operand, even past the retention limit. */
    if ((byte < '0' || byte > '9') && byte != '.')
        word->identifier = byte >= 0x80 || byte == '_' || (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
    if (word->head.len < sizeof(word->head.bytes)) word->head.bytes[word->head.len++] = byte;
    else word->head.past_end = 1;
}

void mdf_word_note_emitted_byte(mdf_word_storage *word, unsigned char byte)
{
    word_note_syntax(word, byte, 0);
    memmove(word->tail, word->tail + 1, sizeof(word->tail) - 1);
    word->tail[3] = byte;
    if (word->head_offset) {
        word->head_offset = 0;
        word->head.carried = 1;
    }
}

static void word_note(mdf_word_storage *word, unsigned char byte, size_t offset)
{
    word_note_syntax(word, byte, offset);
    if (byte >= 0x80) word->non_ascii = 1;
    if (byte == '<') word->has_angle = 1;
    if (byte == '?') word->has_question = 1;
    if (offset >= 2 && word->numeric_colon == 0 && word->tail[3] == ':' &&
        word->tail[2] >= '0' && word->tail[2] <= '9' && byte >= '0' && byte <= '9')
        word->numeric_colon = offset;
    memmove(word->tail, word->tail + 1, sizeof(word->tail) - 1);
    word->tail[3] = byte;
}

static int word_make_file(mdf_impl *impl, mdf_word_storage *word)
{
    word->file = tmpfile();
    if (word->file == NULL) return word_fail(impl, word, "word temporary file creation failed");
    if (word->len > 0 && fwrite(word->data, 1, word->len, word->file) != word->len)
        return word_fail(impl, word, "word temporary file write failed");
    word->append_position = 1;
    word->cache_len = 0;
    return 0;
}

/* Keep only lexical evidence beyond the cut. The retained tail still
 * describes the bytes available to layout and the emitter. */
static void word_discard(mdf_word_storage *word, const char *src, size_t len)
{
    size_t i;

    if (!word->truncated) memcpy(word->discarded_tail, word->tail, sizeof(word->tail));
    for (i = 0; i < len; i++) {
        word_note_syntax(word, (unsigned char)src[i], word->len);
        memmove(word->discarded_tail, word->discarded_tail + 1, sizeof(word->discarded_tail) - 1);
        word->discarded_tail[3] = (unsigned char)src[i];
    }
    word->truncated = 1;
}

int mdf_word_append_after(mdf_impl *impl, mdf_word_storage *word, size_t prefix_len,
                          const char *src, size_t len)
{
    size_t accepted;
    size_t maximum;
    size_t used;
    size_t i;

    if (word->status != MDF_OK) return -1;
    if (len == 0) return 0;
    word->escaped_tail = 0;
    used = prefix_len + word->len;
    maximum = impl->disable_word_spooling ? impl->word_memory_limit : MDF_WORD_FILE_MAX;
    accepted = !word->truncated && used < maximum ? maximum - used : 0;
    if (accepted > len) accepted = len;
    /* A lead byte tells us immediately whether the character can fit.
     * Only the last three bytes of capacity can start a partial rune,
     * even if its continuations arrive in later calls. */
    if (accepted && maximum - used - accepted < 3) {
        size_t remaining;

        remaining = maximum - used;
        for (i = remaining > 3 ? remaining - 3 : 0; i < accepted; i++) {
            if (utf8_expected_len((unsigned char)src[i]) > remaining - i) {
                accepted = i;
                break;
            }
        }
    }
    if (!accepted) {
        word_discard(word, src, len);
        return 0;
    }
    if (word->file == NULL && used + accepted > impl->word_memory_limit) {
        if (word_make_file(impl, word) != 0) return -1;
    }
    if (word->file != NULL) {
        if (!word->append_position && fseek(word->file, (long)word->len, SEEK_SET) != 0)
            return word_fail(impl, word, "word temporary file seek failed");
        if (fwrite(src, 1, accepted, word->file) != accepted)
            return word_fail(impl, word, "word temporary file write failed");
        word->append_position = 1;
        word->cache_len = 0;
    } else {
        if (word_reserve(impl, word, word->len + accepted + 1) != 0) return -1;
        memcpy(word->data + word->len, src, accepted);
        word->data[word->len + accepted] = '\0';
    }
    for (i = 0; i < accepted; i++) word_note(word, (unsigned char)src[i], word->len + i);
    word->len += accepted;
    if (accepted < len) word_discard(word, src + accepted, len - accepted);
    return 0;
}

int mdf_word_append(mdf_impl *impl, mdf_word_storage *word, const char *src, size_t len)
{
    return mdf_word_append_after(impl, word, word->emitted, src, len);
}

const char *mdf_word_read(mdf_impl *impl, mdf_word_storage *word, size_t offset, size_t *len)
{
    size_t available;

    if (word->status != MDF_OK || offset >= word->len) {
        *len = 0;
        return NULL;
    }
    available = word->len - offset;
    if (*len > available) *len = available;
    if (word->file == NULL) return word->data + offset;
    if (offset < word->cache_start || offset >= word->cache_start + word->cache_len) {
        if (word_reserve(impl, word, impl->word_memory_limit + 1) != 0) {
            *len = 0;
            return NULL;
        }
        word->cache_start = offset - offset % impl->word_memory_limit;
        available = word->len - word->cache_start;
        word->cache_len = available < impl->word_memory_limit ? available : impl->word_memory_limit;
        if (fseek(word->file, (long)word->cache_start, SEEK_SET) != 0 ||
            fread(word->data, 1, word->cache_len, word->file) != word->cache_len) {
            word_fail(impl, word, "word temporary file read failed");
            *len = 0;
            return NULL;
        }
        word->append_position = 0;
    }
    available = word->cache_start + word->cache_len - offset;
    if (*len > available) *len = available;
    return word->data + (offset - word->cache_start);
}

int mdf_word_byte(mdf_impl *impl, mdf_word_storage *word, size_t offset)
{
    const char *data;
    size_t len;

    if (offset >= word->len) return 0;
    if (word->file == NULL) return (unsigned char)word->data[offset];
    if (!word->head.carried && !word->head_offset && offset < sizeof(word->head.bytes)) return word->head.bytes[offset];
    if (word->len - offset <= sizeof(word->tail)) return word->tail[4 - (word->len - offset)];
    len = 1;
    data = mdf_word_read(impl, word, offset, &len);
    return len == 1 ? (unsigned char)data[0] : 0;
}

int mdf_word_copy(mdf_impl *impl, mdf_word_storage *word, size_t offset, char *dst, size_t len)
{
    const char *data;
    size_t chunk;

    if (offset > word->len || len > word->len - offset) return -1;
    while (len > 0) {
        chunk = len;
        data = mdf_word_read(impl, word, offset, &chunk);
        if (chunk == 0) return -1;
        memcpy(dst, data, chunk);
        offset += chunk;
        dst += chunk;
        len -= chunk;
    }
    return 0;
}

static int word_recount(mdf_impl *impl, mdf_word_storage *word)
{
    const char *data;
    size_t offset;
    size_t count;
    size_t i;

    memset(&word->head, 0, sizeof(word->head));
    word->entity_state = MDF_WORD_ENTITY_NONE;
    word->identifier = 0;
    memset(word->tail, 0, sizeof(word->tail));
    word->head_offset = 0;
    word->previous_url = 0;
    word->previous_url_offset = 0;
    word->has_question = 0;
    word->numeric_colon = 0;
    word->non_ascii = 0;
    word->has_angle = 0;
    offset = 0;
    while (offset < word->len) {
        count = word->len - offset;
        data = mdf_word_read(impl, word, offset, &count);
        if (count == 0) return -1;
        for (i = 0; i < count; i++) word_note(word, (unsigned char)data[i], offset + i);
        offset += count;
    }
    return 0;
}

int mdf_word_shrink(mdf_impl *impl, mdf_word_storage *word, size_t len)
{
    if (len > word->len) return -1;
    word->len = len;
    word->cache_len = 0;
    word->append_position = 0;
    if (word->file == NULL && word->data != NULL) word->data[len] = '\0';
    return word_recount(impl, word);
}

int mdf_word_insert_markers(mdf_impl *impl, mdf_word_storage *word, size_t prefix_len,
                            size_t offset, char marker, size_t len)
{
    size_t maximum;
    size_t inserted;
    size_t suffix;
    size_t total;
    size_t chunk;
    size_t from;

    if (word->status != MDF_OK) return -1;
    if (offset > word->len) return -1;
    if (len == 0) return 0;
    maximum = impl->disable_word_spooling ? impl->word_memory_limit : MDF_WORD_FILE_MAX;
    if (prefix_len >= maximum || offset >= maximum - prefix_len) return 0;
    maximum -= prefix_len + offset;
    inserted = len < maximum ? len : maximum;
    suffix = word->len - offset;
    if (suffix > maximum - inserted) {
        suffix = maximum - inserted;
        while (suffix && (mdf_word_byte(impl, word, offset + suffix) & 0xc0) == 0x80) suffix--;
        if (word->status != MDF_OK) return -1;
    }
    total = offset + inserted + suffix;
    if (!word->truncated && (inserted < len || offset + suffix < word->len)) {
        memcpy(word->discarded_tail, word->tail, sizeof(word->tail));
        if (word->len == offset) word->discarded_tail[3] = (unsigned char)marker;
        word->truncated = 1;
    }
    if (word->file == NULL && prefix_len + total > impl->word_memory_limit && word_make_file(impl, word) != 0)
        return -1;
    if (word->file == NULL) {
        if (word_reserve(impl, word, total + 1) != 0) return -1;
        memmove(word->data + offset + inserted, word->data + offset, suffix);
        memset(word->data + offset, marker, inserted);
        word->data[total] = '\0';
    } else {
        if (word_reserve(impl, word, impl->word_memory_limit + 1) != 0) return -1;
        while (suffix > 0) {
            chunk = suffix < impl->word_memory_limit ? suffix : impl->word_memory_limit;
            from = offset + suffix - chunk;
            if (fseek(word->file, (long)from, SEEK_SET) != 0 ||
                fread(word->data, 1, chunk, word->file) != chunk ||
                fseek(word->file, (long)(from + inserted), SEEK_SET) != 0 ||
                fwrite(word->data, 1, chunk, word->file) != chunk)
                return word_fail(impl, word, "word temporary file insertion failed");
            suffix -= chunk;
        }
        if (fseek(word->file, (long)offset, SEEK_SET) != 0)
            return word_fail(impl, word, "word temporary file seek failed");
        for (from = 0; from < inserted; from++) {
            if (fputc(marker, word->file) == EOF)
                return word_fail(impl, word, "word temporary file insertion failed");
        }
    }
    word->len = total;
    word->cache_len = 0;
    word->append_position = 0;
    return word_recount(impl, word);
}

int mdf_word_erase(mdf_impl *impl, mdf_word_storage *word, size_t offset, size_t len)
{
    size_t suffix;
    size_t moved;
    size_t chunk;

    if (word->status != MDF_OK || offset > word->len || len > word->len - offset) return -1;
    if (len == 0) return 0;
    suffix = word->len - offset - len;
    if (word->file == NULL) {
        memmove(word->data + offset, word->data + offset + len, suffix);
    } else {
        if (word_reserve(impl, word, impl->word_memory_limit + 1) != 0) return -1;
        moved = 0;
        while (moved < suffix) {
            chunk = suffix - moved;
            if (chunk > impl->word_memory_limit) chunk = impl->word_memory_limit;
            if (fseek(word->file, (long)(offset + len + moved), SEEK_SET) != 0 ||
                fread(word->data, 1, chunk, word->file) != chunk ||
                fseek(word->file, (long)(offset + moved), SEEK_SET) != 0 ||
                fwrite(word->data, 1, chunk, word->file) != chunk)
                return word_fail(impl, word, "word temporary file deletion failed");
            moved += chunk;
        }
    }
    return mdf_word_shrink(impl, word, word->len - len);
}

void mdf_word_clear(mdf_word_storage *word)
{
    char *data;
    size_t cap;

    data = word->data;
    cap = word->cap;
    if (word->file != NULL) fclose(word->file);
    memset(word, 0, sizeof(*word));
    word->data = data;
    word->cap = cap;
}

void mdf_word_destroy(mdf_impl *impl, mdf_word_storage *word)
{
    mdf_word_clear(word);
    mdf_free_mem(&impl->allocator, word->data, word->cap);
    word->data = NULL;
    word->cap = 0;
}

mdf_text_view mdf_text_memory(const char *data, size_t len)
{
    mdf_text_view text;

    memset(&text, 0, sizeof(text));
    text.parts[0].data = data;
    text.parts[0].len = len;
    text.len = len;
    return text;
}

mdf_text_view mdf_text_word(mdf_word_storage *word)
{
    mdf_text_view text;

    text = mdf_text_memory(word->file == NULL ? word->data : NULL, word->len);
    text.parts[0].word = word;
    return text;
}

mdf_text_view mdf_text_slice(mdf_text_view text, size_t offset, size_t len)
{
    if (offset > text.len) offset = text.len;
    if (len > text.len - offset) len = text.len - offset;
    if (offset >= text.parts[0].len) {
        offset -= text.parts[0].len;
        text.parts[0] = text.parts[1];
        memset(&text.parts[1], 0, sizeof(text.parts[1]));
    }
    text.parts[0].offset += offset;
    text.parts[0].len -= offset;
    if (text.parts[0].len > len) text.parts[0].len = len;
    text.parts[1].len = len - text.parts[0].len;
    text.len = len;
    return text;
}

int mdf_text_join(mdf_text_view *out, mdf_text_view first, mdf_text_view second)
{
    if (first.len == 0) { *out = second; return 0; }
    if (second.len == 0) { *out = first; return 0; }
    if (first.parts[1].len != 0 || second.parts[1].len != 0 ||
        second.len > (size_t)-1 - first.len) return -1;
    *out = first;
    out->parts[1] = second.parts[0];
    out->len += second.len;
    return 0;
}

const char *mdf_text_read(mdf_impl *impl, mdf_text_view text, size_t offset, size_t *len)
{
    mdf_text_piece piece;

    if (offset >= text.len) { *len = 0; return NULL; }
    piece = text.parts[0];
    if (offset >= piece.len) { offset -= piece.len; piece = text.parts[1]; }
    if (*len > piece.len - offset) *len = piece.len - offset;
    if (piece.data != NULL) return piece.data + piece.offset + offset;
    return mdf_word_read(impl, piece.word, piece.offset + offset, len);
}

int mdf_text_byte(mdf_impl *impl, mdf_text_view text, size_t offset)
{
    mdf_text_piece piece;

    if (offset >= text.len) return 0;
    piece = text.parts[0];
    if (offset >= piece.len) { offset -= piece.len; piece = text.parts[1]; }
    if (piece.data != NULL) return (unsigned char)piece.data[piece.offset + offset];
    return mdf_word_byte(impl, piece.word, piece.offset + offset);
}

size_t mdf_text_decode(mdf_impl *impl, mdf_text_view text, size_t offset, unsigned long *cp)
{
    char unit[4];
    size_t len;
    size_t i;

    if (offset >= text.len || (impl != NULL && impl->word_error != MDF_OK)) { *cp = 0; return 0; }
    if (text.parts[1].len == 0 && text.parts[0].data != NULL)
        return utf8_decode_codepoint(text.parts[0].data + text.parts[0].offset + offset,
                                     text.len - offset, cp);
    unit[0] = (char)mdf_text_byte(impl, text, offset);
    if ((unsigned char)unit[0] < 0x80) { *cp = (unsigned char)unit[0]; return 1; }
    len = text.len - offset;
    if (len > sizeof(unit)) len = sizeof(unit);
    for (i = 1; i < len; i++) unit[i] = (char)mdf_text_byte(impl, text, offset + i);
    return utf8_decode_codepoint(unit, len, cp);
}

size_t mdf_text_columns(mdf_impl *impl, mdf_text_view text)
{
    size_t offset;
    size_t cols;
    size_t adv;
    unsigned long cp;

    cols = 0;
    offset = 0;
    while (offset < text.len) {
        adv = mdf_text_decode(impl, text, offset, &cp);
        if (adv == 0) break;
        cols += utf8_display_width(cp);
        offset += adv;
    }
    return cols;
}
