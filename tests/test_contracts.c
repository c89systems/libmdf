#include <libmdf/mdf.h>

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Large table regressions legitimately produce more than 64K sink writes. */
#define MAX_RECORDS 262144

/* Ownership/failure checks use small representatives under Memcheck; native
 * runs retain the complete behavior, boundary and performance matrices. */
static int contract_memory_checks;

/* The normal build is the performance gate. Memory/thread sanitizers
 * instrument every access, so keep the same regression fixture there with a
 * bounded but sanitizer-appropriate CPU budget. */
#if defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define CONTRACT_TIMING_MULTIPLIER 3
#endif
#endif
#ifndef CONTRACT_TIMING_MULTIPLIER
#define CONTRACT_TIMING_MULTIPLIER 1
#endif

typedef struct chunk_source {
    const char *src;
    size_t len;
    size_t off;
    size_t chunk;
} chunk_source;

typedef struct record {
    char *data;
    size_t len;
} record;

typedef struct capture {
    record *writes;
    record *traces;
    size_t write_count;
    size_t write_cap;
    size_t trace_count;
    size_t trace_cap;
    char *out;
    size_t out_len;
    size_t out_cap;
    size_t write_limit;
    int failed;
} capture;

typedef struct count_sink {
    size_t bytes;
    int failed;
} count_sink;

typedef struct failing_allocator {
    size_t calls;
    size_t fail_at;
    size_t max_size;
    size_t live;
    int failed;
} failing_allocator;

static void *failing_alloc(void *userdata, size_t size)
{
    failing_allocator *allocator;
    void *ptr;

    allocator = (failing_allocator *)userdata;
    allocator->calls++;
    if (allocator->calls == allocator->fail_at ||
        (allocator->max_size != 0 && size > allocator->max_size)) {
        allocator->failed = 1;
        return NULL;
    }
    ptr = malloc(size);
    if (ptr != NULL) allocator->live++;
    return ptr;
}

static void failing_free(void *userdata, void *ptr, size_t size)
{
    failing_allocator *allocator;

    (void)size;
    allocator = (failing_allocator *)userdata;
    if (ptr != NULL) allocator->live--;
    free(ptr);
}

static int expect(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        return 1;
    }
    return 0;
}

static char *dup_bytes(const char *src, size_t len)
{
    char *dst;

    dst = (char *)malloc(len + 1);
    if (dst == NULL) {
        return NULL;
    }
    if (len != 0) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
    return dst;
}

static int capture_append_output(capture *cap, const char *src, size_t len)
{
    char *next;
    size_t next_cap;
    size_t need;

    if (cap->out_len + len + 1 < cap->out_len) {
        return -1;
    }
    need = cap->out_len + len + 1;
    if (need > cap->out_cap) {
        next_cap = cap->out_cap == 0 ? 512 : cap->out_cap;
        while (next_cap < need) {
            next_cap *= 2;
        }
        next = (char *)realloc(cap->out, next_cap);
        if (next == NULL) {
            return -1;
        }
        cap->out = next;
        cap->out_cap = next_cap;
    }
    if (len != 0) {
        memcpy(cap->out + cap->out_len, src, len);
    }
    cap->out_len += len;
    cap->out[cap->out_len] = '\0';
    return 0;
}

static int capture_record(record **records, size_t *count, size_t *capacity,
                          const char *src, size_t len)
{
    record *next;
    size_t next_cap;

    if (*count >= MAX_RECORDS) {
        return -1;
    }
    if (*count == *capacity) {
        next_cap = *capacity == 0 ? 16 : *capacity * 2;
        if (next_cap > MAX_RECORDS) {
            next_cap = MAX_RECORDS;
        }
        next = (record *)realloc(*records, next_cap * sizeof((*records)[0]));
        if (next == NULL) {
            return -1;
        }
        *records = next;
        *capacity = next_cap;
    }
    (*records)[*count].data = dup_bytes(src, len);
    if ((*records)[*count].data == NULL) {
        return -1;
    }
    (*records)[*count].len = len;
    (*count)++;
    return 0;
}

static int capture_write(void *userdata, const char *src, size_t len)
{
    capture *cap;

    cap = (capture *)userdata;
    if ((cap->write_limit > 0 && cap->write_count >= cap->write_limit) ||
        capture_record(&cap->writes, &cap->write_count, &cap->write_cap, src, len) != 0 ||
        capture_append_output(cap, src, len) != 0) {
        cap->failed = 1;
        return -1;
    }
    return 0;
}

static int capture_trace(void *userdata, mdf_format format, const char *src, size_t len)
{
    capture *cap;

    (void)format;
    cap = (capture *)userdata;
    if (capture_record(&cap->traces, &cap->trace_count, &cap->trace_cap, src, len) != 0) {
        cap->failed = 1;
        return -1;
    }
    return 0;
}

static int reject_capture_write(void *userdata, const char *src, size_t len)
{
    capture *cap;

    (void)src;
    (void)len;
    cap = (capture *)userdata;
    cap->failed = 1;
    return -1;
}

static int count_write(void *userdata, const char *src, size_t len)
{
    count_sink *count;

    (void)src;
    count = (count_sink *)userdata;
    if (len > (size_t)-1 - count->bytes) {
        count->failed = 1;
        return -1;
    }
    count->bytes += len;
    return 0;
}

static void capture_free(capture *cap)
{
    size_t i;

    for (i = 0; i < cap->write_count; i++) {
        free(cap->writes[i].data);
    }
    for (i = 0; i < cap->trace_count; i++) {
        free(cap->traces[i].data);
    }
    free(cap->writes);
    free(cap->traces);
    free(cap->out);
    memset(cap, 0, sizeof(*cap));
}

static size_t chunk_read(void *userdata, char *dst, size_t cap, int *err)
{
    chunk_source *src;
    size_t n;

    (void)err;
    src = (chunk_source *)userdata;
    if (src->off >= src->len) {
        return 0;
    }
    n = src->len - src->off;
    if (n > src->chunk) {
        n = src->chunk;
    }
    if (n > cap) {
        n = cap;
    }
    memcpy(dst, src->src + src->off, n);
    src->off += n;
    return n;
}

static mdf_status render_capture_limited(mdf_format format, mdf_options *opts,
                                         const char *markdown, size_t chunk,
                                         size_t write_limit, capture *cap)
{
    mdf *inst;
    mdf_source source;
    mdf_sink sink;
    chunk_source source_data;
    mdf_status st;

    inst = NULL;
    memset(cap, 0, sizeof(*cap));
    cap->write_limit = write_limit;
    opts->write_trace.userdata = cap;
    opts->write_trace.emit = capture_trace;
    st = mdf_create(format, opts, &inst);
    if (st != MDF_OK) {
        return st;
    }
    source_data.src = markdown;
    source_data.len = strlen(markdown);
    source_data.off = 0;
    source_data.chunk = chunk;
    source.userdata = &source_data;
    source.read = chunk_read;
    sink.userdata = cap;
    sink.write = capture_write;
    st = mdf_render(inst, &source, &sink);
    inst->destroy(inst);
    return st;
}

static mdf_status render_capture(mdf_format format, mdf_options *opts,
                                 const char *markdown, size_t chunk, capture *cap)
{
    return render_capture_limited(format, opts, markdown, chunk, 0, cap);
}

static mdf_status incremental_capture_limited(mdf_format format, mdf_options *opts, const char *markdown,
                                              size_t fragment, size_t write_limit, capture *cap)
{
    mdf *inst;
    mdf_sink sink;
    mdf_status st;
    size_t len;
    size_t off;
    size_t n;

    inst = NULL;
    memset(cap, 0, sizeof(*cap));
    cap->write_limit = write_limit;
    opts->write_trace.userdata = cap;
    opts->write_trace.emit = capture_trace;
    sink.userdata = cap;
    sink.write = capture_write;
    st = mdf_create(format, opts, &inst);
    if (st == MDF_OK && format == MDF_FORMAT_HTML) st = mdf_set_html_title(inst, "mdf");
    len = strlen(markdown);
    off = 0;
    while (st == MDF_OK && off < len) {
        n = len - off;
        if (n > fragment) {
            n = fragment;
        }
        st = mdf_feed(inst, markdown + off, n, &sink);
        if (st == MDF_OK) {
            st = mdf_flush(inst, &sink);
        }
        off += n;
    }
    if (st == MDF_OK) {
        st = mdf_finish_document(inst, &sink);
    }
    if (inst != NULL) {
        inst->destroy(inst);
    }
    return st;
}

static mdf_status incremental_capture_format(mdf_format format, mdf_options *opts, const char *markdown,
                                             size_t fragment, capture *cap)
{
    return incremental_capture_limited(format, opts, markdown, fragment, 0, cap);
}

static mdf_status incremental_capture(mdf_options *opts, const char *markdown,
                                      size_t fragment, capture *cap)
{
    return incremental_capture_format(MDF_FORMAT_ANSI, opts, markdown, fragment, cap);
}

static mdf_status render_count(mdf_format format, mdf_options *opts, const char *markdown,
                               size_t chunk, count_sink *count)
{
    mdf *inst;
    mdf_source source;
    mdf_sink sink;
    chunk_source source_data;
    mdf_status st;

    inst = NULL;
    memset(count, 0, sizeof(*count));
    st = mdf_create(format, opts, &inst);
    if (st != MDF_OK) {
        return st;
    }
    source_data.src = markdown;
    source_data.len = strlen(markdown);
    source_data.off = 0;
    source_data.chunk = chunk;
    source.userdata = &source_data;
    source.read = chunk_read;
    sink.userdata = count;
    sink.write = count_write;
    st = mdf_render(inst, &source, &sink);
    inst->destroy(inst);
    return st;
}

static int expect_trace_matches_writes(const capture *cap, const char *msg)
{
    size_t i;

    if (cap->write_count != cap->trace_count) {
        fprintf(stderr, "FAIL: %s: write_count=%lu trace_count=%lu\n",
                msg,
                (unsigned long)cap->write_count,
                (unsigned long)cap->trace_count);
        return 1;
    }
    for (i = 0; i < cap->write_count; i++) {
        if (cap->writes[i].len != cap->traces[i].len ||
            memcmp(cap->writes[i].data, cap->traces[i].data, cap->writes[i].len) != 0) {
            fprintf(stderr, "FAIL: %s: mismatch at emission %lu\n", msg, (unsigned long)i);
            return 1;
        }
    }
    return 0;
}

static int expect_capture_writes_equal(const capture *actual, const capture *expected,
                                       const char *msg)
{
    size_t i;

    if (actual->write_count != expected->write_count) {
        fprintf(stderr, "FAIL: %s: write_count=%lu expected=%lu\n", msg,
                (unsigned long)actual->write_count,
                (unsigned long)expected->write_count);
        return 1;
    }
    for (i = 0; i < actual->write_count; i++) {
        if (actual->writes[i].len != expected->writes[i].len ||
            memcmp(actual->writes[i].data, expected->writes[i].data,
                   actual->writes[i].len) != 0) {
            fprintf(stderr, "FAIL: %s: write %lu differs\n", msg,
                    (unsigned long)i);
            return 1;
        }
    }
    return 0;
}

static int expect_write_sequence(const capture *cap, const char *const *expected, size_t expected_count, const char *msg)
{
    size_t i;

    if (cap->write_count != expected_count) {
        fprintf(stderr, "FAIL: %s: write_count=%lu expected=%lu\n",
                msg,
                (unsigned long)cap->write_count,
                (unsigned long)expected_count);
        return 1;
    }
    for (i = 0; i < expected_count; i++) {
        size_t expected_len;

        expected_len = strlen(expected[i]);
        if (cap->writes[i].len != expected_len ||
            memcmp(cap->writes[i].data, expected[i], expected_len) != 0) {
            fprintf(stderr,
                    "FAIL: %s: write %lu expected [%s] got [%.*s]\n",
                    msg,
                    (unsigned long)i,
                    expected[i],
                    (int)cap->writes[i].len,
                    cap->writes[i].data);
            return 1;
        }
    }
    return 0;
}

static int expect_output_equals(const capture *cap, const char *expected, const char *msg)
{
    if (cap->out == NULL || strcmp(cap->out, expected) != 0) {
        fprintf(stderr,
                "FAIL: %s: expected [%s] got [%s]\n",
                msg,
                expected,
                cap->out == NULL ? "" : cap->out);
        return 1;
    }
    return 0;
}

static int record_contains(const record *rec, const char *needle)
{
    size_t needle_len;
    size_t i;

    needle_len = strlen(needle);
    if (needle_len == 0 || needle_len > rec->len) {
        return 0;
    }
    for (i = 0; i + needle_len <= rec->len; i++) {
        if (memcmp(rec->data + i, needle, needle_len) == 0) {
            return 1;
        }
    }
    return 0;
}

static int expect_no_write_contains(const capture *cap, const char *needle, const char *msg)
{
    size_t i;

    for (i = 0; i < cap->write_count; i++) {
        if (record_contains(&cap->writes[i], needle)) {
            fprintf(stderr, "FAIL: %s: found in write %lu\n", msg, (unsigned long)i);
            return 1;
        }
    }
    return 0;
}

static int expect_write_contains(const capture *cap, const char *needle, const char *msg)
{
    size_t i;

    for (i = 0; i < cap->write_count; i++) {
        if (record_contains(&cap->writes[i], needle)) {
            return 0;
        }
    }
    fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
}

static char *strip_ansi(const char *src)
{
    size_t len;
    size_t i;
    size_t out_len;
    char *out;

    len = strlen(src);
    out = (char *)malloc(len + 1);
    if (out == NULL) {
        return NULL;
    }
    i = 0;
    out_len = 0;
    while (i < len) {
        if ((unsigned char)src[i] == 0x1b) {
            i++;
            if (i < len && src[i] == '[') {
                i++;
                while (i < len && (src[i] < '@' || src[i] > '~')) {
                    i++;
                }
                if (i < len) {
                    i++;
                }
            } else if (i < len && src[i] == ']') {
                i++;
                while (i < len) {
                    if (src[i] == '\007') {
                        i++;
                        break;
                    }
                    if ((unsigned char)src[i] == 0x1b && i + 1 < len && src[i + 1] == '\\') {
                        i += 2;
                        break;
                    }
                    i++;
                }
            } else if (i < len) {
                i++;
            }
        } else {
            out[out_len++] = src[i++];
        }
    }
    out[out_len] = '\0';
    return out;
}

static int expect_line_margins(const char *raw, int left, int max_cols, const char *msg)
{
    char *visible;
    const char *line;
    const char *end;
    size_t len;
    size_t pos;
    int cols;
    int fails;
    int i;

    visible = strip_ansi(raw);
    if (visible == NULL) {
        fprintf(stderr, "FAIL: %s: out of memory\n", msg);
        return 1;
    }
    fails = 0;
    line = visible;
    while (*line != '\0') {
        end = strchr(line, '\n');
        if (end == NULL) {
            end = line + strlen(line);
        }
        len = (size_t)(end - line);
        if (len == 0) {
            if (end[0] == '\0') {
                break;
            }
            line = end + 1;
            continue;
        }
        cols = 0;
        pos = 0;
        while (pos < len) {
            unsigned char c;

            c = (unsigned char)line[pos];
            if (c < 0x80) {
                pos++;
            } else if ((c & 0xe0) == 0xc0 && pos + 1 < len) {
                pos += 2;
            } else if ((c & 0xf0) == 0xe0 && pos + 2 < len) {
                pos += 3;
            } else if ((c & 0xf8) == 0xf0 && pos + 3 < len) {
                pos += 4;
            } else {
                pos++;
            }
            cols++;
        }
        if (cols > max_cols) {
            fprintf(stderr, "FAIL: %s: line too wide: %lu > %d: %.*s\n",
                    msg,
                    (unsigned long)cols,
                    max_cols,
                    (int)len,
                    line);
            fails++;
        }
        for (i = 0; i < left; i++) {
            if ((size_t)i >= len || line[i] != ' ') {
                fprintf(stderr, "FAIL: %s: missing left margin: %.*s\n", msg, (int)len, line);
                fails++;
                break;
            }
        }
        if (end[0] == '\0') {
            break;
        }
        line = end + 1;
    }
    free(visible);
    return fails;
}

static int expect_no_styled_line_without_margin(const char *raw, const char *msg)
{
    const char *p;

    if (raw[0] == '\033') {
        fprintf(stderr, "FAIL: %s: first line starts with style before margin\n", msg);
        return 1;
    }
    p = raw;
    while ((p = strstr(p, "\n\033")) != NULL) {
        fprintf(stderr, "FAIL: %s: wrapped line starts with style before margin\n", msg);
        return 1;
    }
    return 0;
}

static int expect_not_contains(const char *haystack, const char *needle, const char *msg)
{
    if (haystack != NULL && strstr(haystack, needle) != NULL) {
        fprintf(stderr, "FAIL: %s: found %s\n", msg, needle);
        return 1;
    }
    return 0;
}

static int expect_contains(const char *haystack, const char *needle, const char *msg)
{
    if (haystack == NULL || strstr(haystack, needle) == NULL) {
        fprintf(stderr, "FAIL: %s: missing %s\n", msg, needle);
        return 1;
    }
    return 0;
}

static int test_stream_trace_contract(void)
{
    static const char plain_markdown[] = "Alpha Beta\n";
    static const char *const plain_writes[] = {
        "Alpha",
        " ",
        "Beta",
        "\n",
    };
    static const char heading_markdown[] = "# Alpha Beta\n";
    static const char *const heading_writes[] = {
        "\033[1;32m#",
        " ",
        "\033[0m",
        "\033[1;32mAlpha",
        " ",
        "Beta",
        "\033[0m",
        "\n",
    };
    static const char markdown[] =
        "# The Outcome-Based Agile Framework\n"
        "\n"
        "> **Common Misreadings** imply lack of autonomy.\n"
        "- [Agile Manifesto](https://agilemanifesto.org/) links remain styled.\n"
        "\n"
        "Outcomes, not outputs. Always.\n";
    mdf_options opts;
    capture cap;
    mdf_status st;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, plain_markdown, 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "plain one-byte stream render succeeds");
    fails += expect_trace_matches_writes(&cap, "plain one-byte stream writes match traces");
    fails += expect_write_sequence(&cap,
                                   plain_writes,
                                   sizeof(plain_writes) / sizeof(plain_writes[0]),
                                   "plain one-byte stream emits each decided word boundary");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, plain_markdown, sizeof(plain_markdown), &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "plain full-chunk stream render succeeds");
    fails += expect_trace_matches_writes(&cap, "plain full-chunk stream writes match traces");
    fails += expect_write_sequence(&cap,
                                   plain_writes,
                                   sizeof(plain_writes) / sizeof(plain_writes[0]),
                                   "plain full-chunk stream emits each decided word boundary");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    st = render_capture(MDF_FORMAT_ANSI, &opts, heading_markdown, 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled heading one-byte stream render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled heading one-byte stream writes match traces");
    fails += expect_write_sequence(&cap,
                                   heading_writes,
                                   sizeof(heading_writes) / sizeof(heading_writes[0]),
                                   "styled heading one-byte stream emits exact decisions");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    st = render_capture(MDF_FORMAT_ANSI, &opts, heading_markdown, sizeof(heading_markdown), &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled heading full-chunk stream render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled heading full-chunk stream writes match traces");
    fails += expect_write_sequence(&cap,
                                   heading_writes,
                                   sizeof(heading_writes) / sizeof(heading_writes[0]),
                                   "styled heading full-chunk stream emits exact decisions");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 34;
    opts.osc8 = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "stream trace contract render succeeds");
    fails += expect_trace_matches_writes(&cap, "stream trace contract writes match traces");
    fails += expect_no_write_contains(&cap,
                                      "The Outcome-Based Agile Framework",
                                      "heading is not fake-streamed as one sink write");
    fails += expect_no_write_contains(&cap,
                                      "Common Misreadings imply lack",
                                      "blockquote styled text is not coalesced across words");
    capture_free(&cap);

    {
        static const char *const expected[] = {"Hello"};
        mdf *inst;
        mdf_sink sink;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        fails += expect(st == MDF_OK && inst != NULL,
                        "incremental flush trace renderer creates");
        if (inst != NULL) {
            st = mdf_feed(inst, "Hello ", strlen("Hello "), &sink);
            fails += expect(st == MDF_OK && cap.write_count == 1,
                            "incremental feed emits a word closed by real input");
            fails += expect_write_sequence(&cap,
                                           expected,
                                           sizeof(expected) / sizeof(expected[0]),
                                           "incremental feed emits the closed word exactly once");
            if (st == MDF_OK) {
                st = mdf_flush(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "incremental flush succeeds without manufacturing a decision");
            fails += expect_trace_matches_writes(&cap,
                                                 "incremental flush writes match traces");
            fails += expect(cap.write_count == 1,
                            "incremental flush does not emit after a feed decision");
            if (st == MDF_OK) {
                st = mdf_finish_document(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "incremental EOF resolves the pending decision");
            fails += expect_output_equals(&cap, "Hello\n",
                                          "incremental EOF emits the final decision once");
            fails += expect_trace_matches_writes(&cap,
                                                 "incremental EOF writes match traces");
            inst->destroy(inst);
        }
        capture_free(&cap);
    }

    {
        mdf *inst;
        mdf_sink sink;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.width = 12;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        fails += expect(st == MDF_OK && inst != NULL,
                        "incremental wrapped-decision renderer creates");
        if (inst != NULL) {
            st = mdf_feed(inst, "12345 abc", strlen("12345 abc"), &sink);
            if (st == MDF_OK) {
                st = mdf_flush(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "incremental flush retains a trailing undecided suffix");
            fails += expect_trace_matches_writes(&cap,
                                                 "incremental partial-suffix flush writes match traces");
            fails += expect_no_write_contains(&cap, "abc",
                                              "incremental flush does not emit an incomplete suffix");
            if (st == MDF_OK) {
                st = mdf_feed(inst, "defghi", strlen("defghi"), &sink);
            }
            if (st == MDF_OK) {
                st = mdf_finish_document(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "incremental wrapped partial suffix finishes");
            fails += expect_trace_matches_writes(&cap,
                                                 "incremental wrapped suffix writes match traces");
            fails += expect_output_equals(&cap, "12345\nabcdefghi\n",
                                          "incremental flush preserves one-shot decision wrapping");
            inst->destroy(inst);
        }
        capture_free(&cap);
    }

    {
        static const char markdown[] = "Hello world";
        capture baseline;

        memset(&baseline, 0, sizeof(baseline));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, strlen("Hello "), &baseline);
        fails += expect(st == MDF_OK && baseline.failed == 0,
                        "baseline word-boundary render succeeds");
        fails += expect_trace_matches_writes(&baseline,
                                             "baseline word-boundary writes match traces");
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = incremental_capture(&opts, markdown, strlen("Hello "), &cap);
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "incremental word-boundary render succeeds");
        fails += expect_trace_matches_writes(&cap,
                                             "incremental word-boundary writes match traces");
        fails += expect_capture_writes_equal(&cap, &baseline,
                                             "feed word-boundary decisions match normal streaming");
        capture_free(&cap);
        capture_free(&baseline);
    }
    {
        static const char markdown[] = "*hello *[\n\n";
        capture baseline;

        memset(&baseline, 0, sizeof(baseline));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 1, &baseline);
        fails += expect(st == MDF_OK && baseline.failed == 0,
                        "baseline unresolved inline render succeeds");
        fails += expect_output_equals(&baseline, "hello *[\n", "preserve the unresolved nested opener");
        fails += expect_trace_matches_writes(&baseline,
                                             "baseline unresolved inline writes match traces");
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = incremental_capture(&opts, markdown, 1, &cap);
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "incremental unresolved inline render succeeds");
        fails += expect_trace_matches_writes(&cap,
                                             "incremental unresolved inline writes match traces");
        fails += expect_capture_writes_equal(&cap, &baseline,
                                             "incremental unresolved inline decisions match baseline");
        capture_free(&cap);
        capture_free(&baseline);
    }
    {
        mdf *inst;
        mdf_sink sink;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        fails += expect(st == MDF_OK && inst != NULL,
                        "incremental tab-boundary renderer creates");
        if (inst != NULL) {
            st = mdf_feed(inst, "hello\t", strlen("hello\t"), &sink);
            if (st == MDF_OK) {
                st = mdf_flush(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "incremental tab boundary flush succeeds");
            fails += expect(cap.out_len == 0,
                            "incremental flush retains a trailing tab decision");
            if (st == MDF_OK) {
                st = mdf_feed(inst, "\n", 1, &sink);
            }
            if (st == MDF_OK) {
                st = mdf_finish_document(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "incremental tab-boundary document finishes");
            fails += expect_output_equals(&cap, "hello\n",
                                          "incremental trailing tab matches ordinary line rendering");
            fails += expect_trace_matches_writes(&cap,
                                                 "incremental tab boundary writes match traces");
            inst->destroy(inst);
        }
        capture_free(&cap);
    }
    {
        mdf *inst;
        mdf_sink sink;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        fails += expect(st == MDF_OK && inst != NULL,
                        "incremental unresolved-delimiter renderer creates");
        if (inst != NULL) {
            st = mdf_feed(inst, "hello* ", strlen("hello* "), &sink);
            if (st == MDF_OK) {
                st = mdf_flush(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.out_len == 0,
                            "incremental flush retains delimiter plus trailing space");
            if (st == MDF_OK) {
                st = mdf_finish_document(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "incremental unresolved-delimiter document finishes");
            fails += expect_output_equals(&cap, "hello*\n",
                                          "incremental delimiter flush matches immediate EOF");
            fails += expect_trace_matches_writes(&cap,
                                                 "incremental delimiter flush writes match traces");
            inst->destroy(inst);
        }
        capture_free(&cap);
    }
    {
        mdf *inst;
        mdf_sink sink;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.width = 12;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        fails += expect(st == MDF_OK && inst != NULL,
                        "incremental pending-tab wrapping renderer creates");
        if (inst != NULL) {
            st = mdf_feed(inst, "helloabcde\t", strlen("helloabcde\t"), &sink);
            if (st == MDF_OK) {
                st = mdf_flush(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.out_len == 0,
                            "incremental flush retains a tab-dependent wrap decision");
            if (st == MDF_OK) {
                st = mdf_feed(inst, "world\n", strlen("world\n"), &sink);
            }
            if (st == MDF_OK) {
                st = mdf_finish_document(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "incremental pending-tab wrapping document finishes");
            fails += expect_output_equals(&cap, "helloabcde\two\nrld\n",
                                          "incremental pending tab preserves the one-shot wrap");
            fails += expect_trace_matches_writes(&cap,
                                                 "incremental pending-tab wrap writes match traces");
            inst->destroy(inst);
        }
        capture_free(&cap);
    }
    {
        static const char markdown[] = "#  ";
        capture baseline;
        mdf *inst;
        mdf_sink sink;

        memset(&baseline, 0, sizeof(baseline));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, strlen(markdown), &baseline);
        fails += expect(st == MDF_OK && baseline.failed == 0,
                        "baseline empty heading render succeeds");
        fails += expect_trace_matches_writes(&baseline,
                                             "baseline empty heading writes match traces");
        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        fails += expect(st == MDF_OK && inst != NULL,
                        "incremental empty-heading renderer creates");
        if (inst != NULL) {
            st = mdf_feed(inst, markdown, strlen(markdown), &sink);
            if (st == MDF_OK) {
                st = mdf_flush(inst, &sink);
            }
            if (st == MDF_OK) {
                st = mdf_finish_document(inst, &sink);
            }
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "incremental empty-heading document finishes");
            fails += expect_output_equals(&cap, "# \n",
                                          "incremental empty heading retains trailing whitespace to EOF");
            fails += expect_trace_matches_writes(&cap,
                                                 "incremental empty heading writes match traces");
            fails += expect_capture_writes_equal(&cap, &baseline,
                                                 "incremental empty heading decisions match baseline");
            inst->destroy(inst);
        }
        capture_free(&cap);
        capture_free(&baseline);
    }
    {
        static const char markdown[] = "> hello*\n\nworld";
        capture one_byte;
        capture whole;

        memset(&one_byte, 0, sizeof(one_byte));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 1, &one_byte);
        fails += expect(st == MDF_OK && one_byte.failed == 0,
                        "one-byte deferred quote render succeeds");
        fails += expect_trace_matches_writes(&one_byte,
                                             "one-byte deferred quote writes match traces");
        fails += expect_output_equals(&one_byte, "> hello\n*\nworld\n",
                                      "one-byte deferred quote preserves block structure");
        memset(&whole, 0, sizeof(whole));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, strlen(markdown), &whole);
        fails += expect(st == MDF_OK && whole.failed == 0,
                        "whole deferred quote render succeeds");
        fails += expect_trace_matches_writes(&whole,
                                             "whole deferred quote writes match traces");
        fails += expect_capture_writes_equal(&one_byte, &whole,
                                             "source-read boundaries preserve deferred quote decisions");
        capture_free(&one_byte);
        capture_free(&whole);
    }
    {
        static const char markdown[] = "b_ ";
        capture baseline;

        memset(&baseline, 0, sizeof(baseline));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, strlen(markdown), &baseline);
        fails += expect(st == MDF_OK && baseline.failed == 0,
                        "baseline trailing inline whitespace EOF render succeeds");
        fails += expect_trace_matches_writes(&baseline,
                                             "baseline trailing inline whitespace EOF writes match traces");
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = incremental_capture(&opts, markdown, strlen(markdown), &cap);
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "incremental trailing inline whitespace EOF render succeeds");
        fails += expect_output_equals(&cap, "b_\n",
                                      "incremental trailing inline whitespace matches EOF rendering");
        fails += expect_trace_matches_writes(&cap,
                                             "incremental trailing inline whitespace EOF writes match traces");
        fails += expect_capture_writes_equal(&cap, &baseline,
                                             "incremental trailing inline whitespace EOF decisions match baseline");
        capture_free(&cap);
        capture_free(&baseline);
    }
    {
        static const char markdown[] = "hello_ \nworld";
        capture baseline;

        memset(&baseline, 0, sizeof(baseline));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, strlen(markdown), &baseline);
        fails += expect(st == MDF_OK && baseline.failed == 0,
                        "baseline trailing inline whitespace newline render succeeds");
        fails += expect_trace_matches_writes(&baseline,
                                             "baseline trailing inline whitespace newline writes match traces");
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        st = incremental_capture(&opts, markdown, strlen("hello_ "), &cap);
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "incremental trailing inline whitespace newline render succeeds");
        fails += expect_output_equals(&cap, "hello_ world\n",
                                      "incremental trailing inline whitespace matches newline rendering");
        fails += expect_trace_matches_writes(&cap,
                                             "incremental trailing inline whitespace newline writes match traces");
        fails += expect_capture_writes_equal(&cap, &baseline,
                                             "incremental trailing inline whitespace newline decisions match baseline");
        capture_free(&cap);
        capture_free(&baseline);
    }
    {
        static const char markdown[] = "1. abc\n`";
        capture one_byte;
        capture whole;

        memset(&one_byte, 0, sizeof(one_byte));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.width = 5;
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 1, &one_byte);
        fails += expect(st == MDF_OK && one_byte.failed == 0,
                        "one-byte deferred list render succeeds");
        fails += expect_trace_matches_writes(&one_byte,
                                             "one-byte deferred list writes match traces");
        memset(&whole, 0, sizeof(whole));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.width = 5;
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, strlen(markdown), &whole);
        fails += expect(st == MDF_OK && whole.failed == 0,
                        "whole deferred list render succeeds");
        fails += expect_trace_matches_writes(&whole,
                                             "whole deferred list writes match traces");
        fails += expect_capture_writes_equal(&one_byte, &whole,
                                             "source-read boundaries preserve deferred list decisions");
        capture_free(&one_byte);
        capture_free(&whole);
    }
    return fails;
}

static int feed_checked_byte(mdf *inst, mdf_sink *sink, capture *cap, const char *byte)
{
    size_t writes;
    size_t traces;

    if (mdf_feed(inst, byte, 1, sink) != MDF_OK) {
        return expect(0, "one-byte feed succeeds");
    }
    writes = cap->write_count;
    traces = cap->trace_count;
    return expect(mdf_flush(inst, sink) == MDF_OK &&
                  cap->write_count == writes && cap->trace_count == traces,
                  "flush leaves sink writes and traces unchanged between bytes");
}

static int feed_bytewise(mdf *inst, mdf_sink *sink, capture *cap, const char *text)
{
    int fails;

    fails = 0;
    for (; *text != '\0'; text++) {
        fails += feed_checked_byte(inst, sink, cap, text);
    }
    return fails;
}

typedef struct ansi_decision_golden {
    const char *input;
    int width;
    int styled;
    size_t limit;
    size_t resize_at;
    size_t at[32];
    const char *writes[32];
} ansi_decision_golden;

static int check_ansi_decision_goldens(const ansi_decision_golden *cases, size_t n,
                                       int left, int right, int osc8, int bytewise)
{
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < n; i++) {
        size_t j;
        size_t count;
        int failed;

        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.width = cases[i].width;
        opts.margin_left = left;
        opts.margin_right = right;
        opts.ansi_mode = cases[i].styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        opts.osc8 = osc8;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        failed = cases[i].limit && mdf_set_word_buffer(inst, cases[i].limit, 1) != MDF_OK;
        count = 0;
        j = 0;
        while (!failed && cases[i].input[j]) {
            if (bytewise) {
                failed += feed_checked_byte(inst, &sink, &cap, cases[i].input + j);
                j++;
            } else {
                size_t end;

                end = j < cases[i].resize_at ? cases[i].resize_at : strlen(cases[i].input);
                failed += expect(mdf_feed(inst, cases[i].input + j, end - j, &sink) == MDF_OK, "golden feed");
                j = end;
            }
            while (cases[i].at[count] && cases[i].at[count] <= j) count++;
            failed += expect_write_sequence(&cap, cases[i].writes, count, "golden at deciding byte");
            failed += expect_trace_matches_writes(&cap, "golden trace at deciding byte");
            if (!failed && j == cases[i].resize_at) {
                failed += expect(mdf_set_width(inst, 6) == MDF_OK, "resize after word boundary");
                failed += expect(cap.write_count == count && cap.trace_count == count, "resize emits nothing");
            }
        }
        if (!failed) {
            failed += expect(mdf_finish_document(inst, &sink) == MDF_OK, "golden finishes");
            while (cases[i].writes[count]) count++;
            failed += expect_write_sequence(&cap, cases[i].writes, count, "golden at EOF");
            failed += expect_trace_matches_writes(&cap, "golden trace at EOF");
        }
        if (failed) fprintf(stderr, "ANSI decision golden %lu (%s) after byte %lu: %s\n",
                            (unsigned long)i, bytewise ? "bytewise" : "bulk", (unsigned long)j, cases[i].input);
        fails += failed;
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_ansi_decision_goldens(int bytewise)
{
    static const ansi_decision_golden cases[] = {
#include "../testdata/goldens/streaming/ansi-decisions.golden"
    };
    static const ansi_decision_golden inset[] = {
#include "../testdata/goldens/streaming/fenced-code-margins.golden"
#include "../testdata/goldens/streaming/word-margins.golden"
    };
    static const ansi_decision_golden links[] = {
#include "../testdata/goldens/streaming/osc8-labels.golden"
    };
    int fails;

    fails = check_ansi_decision_goldens(cases, sizeof(cases) / sizeof(cases[0]), 0, 0, 0, bytewise);
    fails += check_ansi_decision_goldens(inset, sizeof(inset) / sizeof(inset[0]), 2, 1, 0, bytewise);
    return fails + check_ansi_decision_goldens(links, sizeof(links) / sizeof(links[0]), 0, 0, 1, bytewise);
}

static int test_mixed_markdown_stream_decisions(void)
{
    /* Each fragment's final byte resolves the listed writes. NULL supplies EOF. */
    static const struct {
        const char *feed;
        const char *writes[5];
    } steps[] = {
        {"# ", {"\033[1;32m#", " ", "\033[0m"}},
        {"Plan ", {"\033[1;32mPlan"}},
        {"Today\n", {" ", "Today", "\033[0m", "\n"}},
        {"\n1. B", {"\n", "\033[36m1.", "\033[0m"}},
        {"uild ", {" ", "Build"}},
        {"**bold** ", {" ", "\033[1m\033[1;37mbold"}},
        {"*small* ", {"\033[0m ", "\033[3m\033[34msmall"}},
        {"[docs](https://x)", {"\033[0m"}},
        /* Look past the link for punctuation attached to the final label word. */
        {" n", {" ", "\033]8;;https://x\033\\", "\033[4m\033[1;34mdocs\033]8;;\033\\\033[0m"}},
        {"ow.\n", {" ", "now."}},
        {"2. ", {"\n"}},
        {"K", {"\033[36m2.", "\033[0m"}},
        {"eep ", {" ", "Keep"}},
        {"words ", {" ", "words"}},
        {"flowing\n", {" ", "flowing"}},
        {"\nP", {"\n", "\n"}},
        {"lain ", {"Plain"}},
        {"text ", {" ", "text"}},
        {"follows", {NULL}},
        {NULL, {" ", "follows", "\n"}},
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    size_t total;
    int fails;

    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 1;
    opts.width = 80;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) {
        return expect(0, "mixed Markdown stream renderer creates");
    }
    total = 0;
    fails = 0;
    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        const char *byte;
        size_t count;
        int step_fails;

        step_fails = 0;
        if (steps[i].feed == NULL) {
            step_fails += expect(mdf_finish_document(inst, &sink) == MDF_OK,
                                 "mixed Markdown stream finishes");
        } else {
            for (byte = steps[i].feed; *byte != '\0'; byte++) {
                step_fails += feed_checked_byte(inst, &sink, &cap, byte);
                if (byte[1] != '\0') {
                    step_fails += expect(cap.write_count == 0 && cap.trace_count == 0,
                                         "mixed Markdown emits only when the boundary is known");
                }
            }
        }
        count = 0;
        while (steps[i].writes[count] != NULL) {
            count++;
        }
        step_fails += expect_write_sequence(&cap, steps[i].writes, count,
                                             "mixed Markdown writes match the decisions at this byte");
        step_fails += expect_trace_matches_writes(&cap, "mixed Markdown traces match sink writes");
        if (step_fails != 0) {
            fprintf(stderr, "mixed Markdown boundary %lu: [%s]\n", (unsigned long)(i + 1),
                    steps[i].feed != NULL ? steps[i].feed : "EOF");
        }
        fails += step_fails;
        total += cap.write_count;
        capture_free(&cap);
    }
    fails += expect(total == 40, "mixed Markdown emits 40 sink writes over the whole document");
    inst->destroy(inst);
    return fails;
}

static int check_line_boundary(mdf_options *opts, const char *input, const char *expected)
{
    capture whole;
    capture fed;
    int failed;
    char *plain;

    failed = render_capture(MDF_FORMAT_ANSI, opts, input, strlen(input), &whole) != MDF_OK;
    failed |= incremental_capture(opts, input, 1, &fed) != MDF_OK;
    if (!failed) {
        failed |= expect_trace_matches_writes(&whole, input);
        failed |= expect_trace_matches_writes(&fed, input);
        failed |= expect_capture_writes_equal(&fed, &whole, input);
    }
    plain = whole.out ? strip_ansi(whole.out) : NULL;
    failed |= !plain || strcmp(plain, expected) != 0;
    if (failed)
        fprintf(stderr, "line boundary w=%d styled=%d input=%s\nwanted=%s\ngot=%s\n",
                opts->width, opts->ansi_mode, input, expected, plain ? plain : "(none)");
    free(plain);
    capture_free(&whole);
    capture_free(&fed);
    return failed;
}

/* The visible text is independent of which marker owns each layer.
 * Exercise adjacent and separated closing runs, and make the next
 * segment observable with both a single feed and bytewise input. */
static int check_nested_boundaries(mdf_options *opts)
{
    static const char *const marks[] = {"*", "**", "_", "__"};
    static const char *const words[] = {"src/*.c", "2*3=6", "foo_bar"};
    static const char *const names[] = {"v2", "v2.1", "x123456789", "r2d2", "id_45", "β3"};
    static const size_t count = sizeof(marks) / sizeof(marks[0]);
    size_t i;
    size_t j;
    size_t k;
    char input[96];
    char expected[sizeof(input) + 1];

    for (i = 1; i < count; i++) {
        for (j = 0; j < sizeof(names) / sizeof(names[0]); j++) {
            sprintf(input, "%srelease *%s*3%s normal", marks[i], names[j], marks[i]);
            sprintf(expected, "release %s3 normal\n", names[j]);
            if (check_line_boundary(opts, input, expected)) return 1;
            sprintf(input, "%ssee *old %s*3 now%s end", marks[i], names[j], marks[i]);
            sprintf(expected, "see old %s3 now end\n", names[j]);
            if (check_line_boundary(opts, input, expected)) return 1;
            sprintf(input, "*a __b *%s*3 c__ d* end", names[j]);
            sprintf(expected, "a b %s3 c d end\n", names[j]);
            if (check_line_boundary(opts, input, expected)) return 1;
        }
        sprintf(input, "%ssee *x=12.5*2*4=100* now%s end", marks[i], marks[i]);
        if (check_line_boundary(opts, input, "see x=12.5*2*4=100 now end\n")) return 1;
    }
    for (i = 0; i < 2; i++) {
        char run[25];

        for (j = 1; j < sizeof(run); j++) {
            memset(run, i ? '*' : '_', j);
            run[j] = '\0';
            sprintf(input, "Name: %s", run);
            sprintf(expected, "%s\n", input);
            if (check_line_boundary(opts, input, expected)) return 1;
            sprintf(input, "*ID: %s x* Y", run);
            sprintf(expected, "ID: %s x Y\n", run);
            if (check_line_boundary(opts, input, expected)) return 1;
            sprintf(input, "ID: %s OK", run);
            sprintf(expected, "%s\n", input);
            if (check_line_boundary(opts, input, expected)) return 1;
            sprintf(input, "ID: %s\302\240OK", run);
            sprintf(expected, "%s\n", input);
            if (check_line_boundary(opts, input, expected)) return 1;
        }
    }
    for (i = 0; i < count; i++) {
        for (j = 0; j < count; j++) {
            const char *a;
            const char *b;

            a = marks[i];
            b = marks[j];
            sprintf(input, "%sCalc %sa[0]*2+b[1]*3%s%s next", a, b, b, a);
            if (check_line_boundary(opts, input, "Calc a[0]*2+b[1]*3 next\n")) return 1;
            sprintf(input, "%sFiles %s[a-z]*.txt%s%s next", a, b, b, a);
            if (check_line_boundary(opts, input, "Files [a-z]*.txt next\n")) return 1;
            if (a[0] != b[0]) {
                const char *prefix;

                prefix = b[0] == '_' ? "a_b" : "a\\*b";
                sprintf(input, "%s-%s%sfoo%s%s rest", prefix, a, b, b, a);
                /* An attached strong span consumes one inner pair.
                 * Keep surplus copies as in a**__ab__**. */
                if (a[1] && b[1]) sprintf(expected, "a%cb-%cfoo%c rest\n", b[0], b[0], b[0]);
                else sprintf(expected, "a%cb-foo rest\n", b[0]);
                if (check_line_boundary(opts, input, expected)) return 1;
                sprintf(input, "%s%s-(%sfoo%s)%s rest", a, prefix, b, b, a);
                sprintf(expected, "a%cb-(foo) rest\n", b[0]);
                if (check_line_boundary(opts, input, expected)) return 1;
            }
            if (j == 0 && a[0] == '_') {
                sprintf(input, "%ssrc/*.test_js files%s next", a, a);
                if (check_line_boundary(opts, input, "src/*.test_js files next\n")) return 1;
                sprintf(input, "%s2*3_total is six%s next", a, a);
                if (check_line_boundary(opts, input, "2*3_total is six next\n")) return 1;
                sprintf(input, "%sSee src/*.test_js and 2*3_total%s", a, a);
                if (check_line_boundary(opts, input, "See src/*.test_js and 2*3_total\n")) return 1;
            }
            if (j == 0) {
                sprintf(input, "%sFiles (*test.go) here%s end", a, a);
                if (check_line_boundary(opts, input, "Files (*test.go) here end\n")) return 1;
            }
            sprintf(input, "%sFiles %simages (*.png)%s here%s end", a, b, b, a);
            if (check_line_boundary(opts, input, "Files images (*.png) here end\n")) return 1;
            sprintf(input, "%sFiles %simages (*test.go)%s here%s end", a, b, b, a);
            if (check_line_boundary(opts, input, "Files images (*test.go) here end\n")) return 1;
            sprintf(input, "%sFiles %s(*test.go*)%s here%s end", a, b, b, a);
            if (check_line_boundary(opts, input, "Files (test.go) here end\n")) return 1;
            sprintf(input, "%sFiles %s(*test()*)%s here%s end", a, b, b, a);
            if (check_line_boundary(opts, input, "Files (test()) here end\n")) return 1;
            if (strcmp(b, "**") == 0) {
                sprintf(input, "%sFiles **images data-*.csv** here%s end", a, a);
                if (check_line_boundary(opts, input, "Files images data-*.csv here end\n")) return 1;
            }
            if (b[0] == '*') {
                sprintf(input, "%sFiles %slogs_*.txt%s here%s end", a, b, b, a);
                if (check_line_boundary(opts, input, "Files logs_*.txt here end\n")) return 1;
                sprintf(input, "%sFiles %snew logs_*.界%s here%s end", a, b, b, a);
                if (check_line_boundary(opts, input, "Files new logs_*.界 here end\n")) return 1;
            }
            /* Different marker types keep the wildcard separate from
             * the opening run, even at the start of the first word. */
            if (b[0] == '_') {
                sprintf(input, "%sUse %s*.c%s, please%s now", a, b, b, a);
                if (check_line_boundary(opts, input, "Use *.c, please now\n")) return 1;
                sprintf(input, "%sUse %sfile *.c%s, please%s now", a, b, b, a);
                if (check_line_boundary(opts, input, "Use file *.c, please now\n")) return 1;
            }
            for (k = 0; k < sizeof(words) / sizeof(words[0]); k++) {
                sprintf(input, "%sSee %sfiles %s%s today%s plain", a, b, words[k], b, a);
                sprintf(expected, "See files %s today plain\n", words[k]);
                if (check_line_boundary(opts, input, expected)) return 1;
            }
            for (k = 0; k < count; k++) {
                const char *c;

                c = marks[k];
                sprintf(input, "%sa %sb %sfoo__bar%s d%s e%s f", a, b, c, c, b, a);
                if (check_line_boundary(opts, input, "a b foo__bar d e f\n")) return 1;
                sprintf(input, "%sa %sb %sfoo____β%s d%s e%s f", a, b, c, c, b, a);
                if (check_line_boundary(opts, input, "a b foo____β d e f\n")) return 1;
                sprintf(input, "%sa %sb %sc%s%s%s f", a, b, c, c, b, a);
                if (check_line_boundary(opts, input, "a b c f\n")) return 1;
                sprintf(input, "%sa %sb %sc%s%s d%s f", a, b, c, c, b, a);
                if (check_line_boundary(opts, input, "a b c d f\n")) return 1;
                sprintf(input, "%sa %sb %sc%s d%s e%s f", a, b, c, c, b, a);
                if (check_line_boundary(opts, input, "a b c d e f\n")) return 1;
                sprintf(input, "%sa %sb(%sc%s)%s end%s f", a, b, c, c, b, a);
                if (check_line_boundary(opts, input, "a b(c) end f\n")) return 1;
                sprintf(input, "%sa %sb(%s$5%s)%s end%s f", a, b, c, c, b, a);
                if (check_line_boundary(opts, input, "a b($5) end f\n")) return 1;
                sprintf(input, "%sa %sb(%s`c`%s)%s end%s f", a, b, c, c, b, a);
                if (check_line_boundary(opts, input, "a b(c) end f\n")) return 1;
            }
        }
    }
    return 0;
}

static int check_indented_quote_boundaries(mdf_options *opts)
{
    static const char *const prefixes[] = {"", "> ", "> > ", "> > > "};
    static const size_t count = sizeof(prefixes) / sizeof(prefixes[0]);
    size_t i;
    size_t j;
    size_t k;
    int pad;
    char input[96];
    char expected[96];

    for (i = 0; i < count; i++) {
        for (j = 1; j < count; j++) {
            for (k = 1; k < count; k++) {
                int n;

                n = (int)strlen(prefixes[j]) - 1;
                sprintf(expected, "%sfoo\n\n%.*s\n%send\n", prefixes[i], n, prefixes[j], prefixes[k]);
                for (pad = 0; pad <= 1; pad++) {
                    sprintf(input, "%s    foo\n%.*s\n%send\n", prefixes[i], n + pad, prefixes[j], prefixes[k]);
                    if (check_line_boundary(opts, input, expected)) return 1;
                }
            }
        }
    }
    return 0;
}

static int check_list_block_boundaries(mdf_options *opts)
{
    static const char *const probes[] = {"[x] ", "[ ] ", "[X] ", "    "};
    static const char *const quotes[] = {"> ", "> > "};
    static const char *const items[] = {"- ", "1. ", "12. "};
    static const struct { const char *source; const char *visible; } words[] = {
        {"**note**", "note"}, {"123", "123"}, {"1)abc", "1)abc"}, {"123.", "123."},
        {"`x`", "x"}, {"#tag", "#tag"}, {"-word", "-word"}, {"1x", "1x"}, {"+text", "+text"}
    };
    size_t i;
    size_t j;
    size_t k;
    char input[320];
    char expected[96];

    /* The same prose can continue a quote lazily, resume a parent
     * list or start a paragraph outside both. Probe all three owners. */
    for (i = 1; i <= 3; i++) {
        for (j = 0; j < sizeof(words) / sizeof(words[0]); j++) {
            sprintf(input, "> 7. first\n%*s%s\n> 1. new", (int)i, "", words[j].source);
            sprintf(expected, "> 7. first\n%s\n\n> 1. new\n", words[j].visible);
            if (check_line_boundary(opts, input, expected)) return 1;
        }
    }
    if (check_line_boundary(opts, "> 7. first\noutside\n> 1. new", "> 7. first outside\n> 8. new\n") ||
        check_line_boundary(opts, "> 7. first\n>   inside\n> 1. new", "> 7. first inside\n> 8. new\n") ||
        check_line_boundary(opts, "1. outer\n   > 7. first\n   outside\n1. new",
                            "1. outer\n   > 7. first\n   outside\n2. new\n")) return 1;
    /* A dedent changes the structural tab boundary on the first code
     * line. It must consume the same columns as later lines. */
    for (i = 7; i <= 9; i++) {
        for (j = 0; j < 4; j++) {
            sprintf(input, "%.*s. item\n\n%*s\tfoo\n%*s\tbar", (int)i, "123456789",
                    (int)j + 4, "", (int)j + 4, "");
            sprintf(expected, "%.*s. item\n\n%*s\tfoo\n%*s\tbar\n", (int)i, "123456789", (int)j, "", (int)j, "");
            if (check_line_boundary(opts, input, expected)) return 1;
        }
    }
    if (check_line_boundary(opts, "1. a\n   1234567. b\n\n       \tx\n       \ty",
                            "1. a\n  1234567. b\n\n   \tx\n   \ty\n") ||
        check_line_boundary(opts, "1. a\n   1234567. b\n\n   \t\tx\n   \t\ty",
                            "1. a\n  1234567. b\n\n    x\n    y\n")) return 1;
    for (i = 0; i <= 3; i++) {
        const char *separator;

        separator = i & 1 ? " " : "";
        sprintf(input, "1. foo\n   > quote\n%s>%s\n1. end", i < 2 ? "" : "   ", separator);
        sprintf(expected, "1. foo\n   > quote\n\n%d. end\n", i < 2 ? 1 : 2);
        if (check_line_boundary(opts, input, expected)) return 1;
    }
    /* The marker fits the line prefix. Its task or extra separator
     * can take the content past column 255 without changing ownership. */
    for (i = 248; i <= 253; i++) {
        for (j = 0; j < sizeof(probes) / sizeof(probes[0]); j++) {
            sprintf(input, "1. parent\n%*s- %schild\n\n   para\n1. next", (int)i, "", probes[j]);
            sprintf(expected, "1. parent\n\n   - %schild\n\n   para\n2. next\n",
                    probes[j][0] == '[' ? probes[j] : "");
            if (check_line_boundary(opts, input, expected)) return 1;
        }
    }
    for (i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        const char *item;
        int pad;

        item = items[i];
        pad = (int)strlen(item);
        sprintf(input, "%s**Note:**foo\n\n%*s- nested", item, pad, "");
        sprintf(expected, "%sNote:foo\n\n%*s- nested\n", item, pad, "");
        if (check_line_boundary(opts, input, expected)) return 1;
        sprintf(input, "%s*open\n%*s- nested", item, pad, "");
        sprintf(expected, "%sopen\n%s%*s- nested\n", item, i ? "\n" : "", pad, "");
        if (check_line_boundary(opts, input, expected)) return 1;
        sprintf(input, "%s*open\n\n%*snext", item, pad, "");
        sprintf(expected, "%sopen\n\n%*snext\n", item, pad, "");
        if (check_line_boundary(opts, input, expected)) return 1;
        sprintf(input, "%s*open\n%*sstill* end", item, pad, "");
        sprintf(expected, "%sopen still end\n", item);
        if (check_line_boundary(opts, input, expected)) return 1;
        for (j = 0; j < sizeof(quotes) / sizeof(quotes[0]); j++) {
            const char *q;
            int n;

            q = quotes[j];
            n = (int)strlen(q) - 1;
            sprintf(input, "%s%sone\ncontinued text", q, item);
            if (j) sprintf(expected, "%s%sone\n%s%*scontinued text\n", q, item, q, pad, "");
            else sprintf(expected, "%s%sone continued text\n", q, item);
            if (check_line_boundary(opts, input, expected)) return 1;
            sprintf(input, "%s%sa\n%.*s\n%s%*s```mdf-bar-chart\n%s%*s```\n\npara",
                    q, item, n, q, q, pad, "", q, pad, "");
            sprintf(expected, "%s%sa\n%.*s\n%schart: no data\n\npara\n", q, item, n, q, q);
            if (check_line_boundary(opts, input, expected)) return 1;
            sprintf(input, "%s%sa\n%.*s\n%s%*s```\n%s%*sx\n%s%*s```\n\npara",
                    q, item, n, q, q, pad, "", q, pad, "", q, pad, "");
            sprintf(expected, "%s%sa\n%.*s\n%s%*sx\n\npara\n", q, item, n, q, q, pad, "");
            if (check_line_boundary(opts, input, expected)) return 1;
            for (k = 0; k < sizeof(words) / sizeof(words[0]); k++) {
                sprintf(input, "%s%sabc\n%.*s\n%s%*s%s", q, item, n, q, q, pad, "", words[k].source);
                sprintf(expected, "%s%sabc\n%.*s\n%s%*s%s\n", q, item, n, q, q, pad, "", words[k].visible);
                if (check_line_boundary(opts, input, expected)) return 1;
            }
        }
        for (j = 0; j <= 1; j++) {
            for (k = 0; k <= 2; k++) {
                int n;

                n = sprintf(input, "%sa%s\n%*s```\n%*sx\n%*s```\n%.*s", item, j ? "  " : "",
                            pad, "", pad, "", pad, "", (int)k, "\n\n");
                strcpy(input + n, "para");
                sprintf(expected, "%sa\n%*sx\n\npara\n", item, pad, "");
                if (check_line_boundary(opts, input, expected)) return 1;
                sprintf(input + n, "%sb", item);
                sprintf(expected, "%sa\n%*sx\n\n%sb\n", item, pad, "", i == 0 ? "- " : i == 1 ? "2. " : "13. ");
                if (check_line_boundary(opts, input, expected)) return 1;
                sprintf(input + n, "%*stext", pad, "");
                sprintf(expected, "%sa\n%*sx\n\n%*stext\n", item, pad, "", pad, "");
                if (check_line_boundary(opts, input, expected)) return 1;
            }
        }
    }
    return 0;
}

static int test_line_boundaries(void)
{
    static const char *const quotes[] = {"", "> ", "> > "};
    static const char *const items[] = {"", "- ", "1. ", "- [x] "};
    static const struct { const char *markdown; const char *visible; } words[] = {
        {"foo", "foo"}, {"`xyz`", "xyz"}, {"[abc](x)", "abc (x)"}, {"**foo**", "foo"},
        {"é", "é"}, {"<https://x>", "https://x"}
    };
    static const char *const blocks[] = {"", "- next\n", "# next\n", "\nnext\n"};
    static const char *const rules[] = {"---", "----", "***", "****", "___", "____"};
    static const mdf_table_buffer_mode modes[] = {MDF_TABLE_BUFFER_FULL, MDF_TABLE_BUFFER_ROW};
    static const int widths[] = {32, 40, 80};
    mdf_options opts;
    char input[96];
    char expected[96];
    size_t i;
    size_t q;
    size_t w;
    size_t n;
    int styled;
    int pad;

    mdf_options_init(&opts);
    opts.osc8 = 0;
    for (styled = 0; styled < 2; styled++) {
        opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        opts.margin_left = 1;
        opts.margin_right = 1;
        for (pad = 0; pad <= 2; pad++) {
            opts.margin_left = pad;
            for (n = 4; n <= 12; n++) {
                static const char *const styles[] = {"**", "*", "`"};
                char base[24];

                opts.width = (int)n + pad + opts.margin_right;
                memset(base, 'a', n - 4);
                strcpy(base + n - 4, "cafe");
                for (i = 0; i < sizeof(styles) / sizeof(styles[0]); i++) {
                    const char *marks;

                    marks = i ? "\314\201\314\202" : "\314\201";
                    sprintf(input, "[%s%s%s%sine](u)", styles[i], base, styles[i], marks);
                    sprintf(expected, "%*s%s%s\n%*sine%s%*s(u)\n", pad, "", base, marks, pad, "",
                            n < 7 ? "\n" : " ", n < 7 ? pad : 0, "");
                    if (check_line_boundary(&opts, input, expected)) return 1;
                }
            }
        }
        opts.margin_left = 1;
        opts.width = 6;
        if (check_line_boundary(&opts, "9. a\n1. b\n   1. c", " 9. a\n 10.\n b\n 1. c\n") ||
            check_line_boundary(&opts, "999999999. a\n1. b", " 9999\n 9999\n 9. a\n 1000\n 0000\n 00.\n b\n")) return 1;
        opts.width = 8;
        if (check_line_boundary(&opts, "9. a\n1. b\n   1. c", " 9. a\n 10. b\n     1.\n c\n")) return 1;
        opts.width = 12;
        if (check_line_boundary(&opts, "> 1. a\n>    > b\n>    cdefg hijkl\n> 1. d",
                                " > 1. a\n >    > b\n >    cdefg\n >    hijkl\n > 2. d\n")) return 1;
        opts.width = 44;
        if (check_line_boundary(&opts, "1. parent\n   18446744073709551616. first\n   1. next",
                                " 1. parent 18446744073709551616. first\n   1. next\n") ||
            check_line_boundary(&opts, "999999999. a\n1. b", " 999999999. a\n 1000000000. b\n") ||
            check_line_boundary(&opts, "0000000001. text\n1. a", " 0000000001. text\n\n 1. a\n")) return 1;
        opts.margin_right = 0;
        opts.width = 22;
        opts.margin_left = 3;
        if (check_line_boundary(&opts, "  - a\n\n    > q\n\n    > r",
                                "     - a\n\n       > q\n         >\n       > r\n")) return 1;
        opts.width = 14;
        opts.margin_left = 0;
        opts.margin_right = 0;
        if (check_line_boundary(&opts, "> > 1. one\ncontinued text",
                                "> > 1. one\n> >    continued\n> >    text\n")) return 1;
        opts.margin_left = 6;
        opts.margin_right = 2;
        if (check_line_boundary(&opts, "- a\n  > q\n\n  > r", "      - a\n        > q\n          >\n        > r\n")) return 1;
        opts.margin_left = 0;
        opts.margin_right = 1;
        for (opts.width = 6; opts.width <= 8; opts.width++) {
            if (check_line_boundary(&opts, "9. a\n1. b  \n     c", opts.width < 8 ?
                    "9. a\n10. b\n  c\n" : "9. a\n10. b\n      c\n")) return 1;
        }
        opts.width = 8;
        if (check_line_boundary(&opts, "> 9. a\n> 1. b  \n>      c", "> 9. a\n> 10. b\n>   c\n")) return 1;
        if (check_line_boundary(&opts, "> 9. a\n> 1. b\n>\n>      c", "> 9. a\n> 10. b\n>\n>   c\n")) return 1;
        for (pad = 0; pad <= 1; pad++) {
            opts.margin_left = pad;
            for (opts.margin_right = 0; opts.margin_right <= 1; opts.margin_right++) {
                opts.width = 4 + pad + opts.margin_right;
                if (check_line_boundary(&opts, "> > *x `abcde` y*",
                                        pad ? " > >\n > > x\n > > …\n > > y\n" : "> >\n> > x\n> > …\n> > y\n") ||
                    check_line_boundary(&opts, "> > `界界`", pad ? " > >\n > > …\n" : "> >\n> > …\n")) return 1;
            }
        }
        opts.margin_left = 0;
        opts.margin_right = 1;
        opts.width = 8;
        opts.width = 7;
        if (check_line_boundary(&opts, "- [x] a  \n  b", "- [x]\na\nb\n") ||
            check_line_boundary(&opts, "- [x] a  \n      b", "- [x]\na\nb\n") ||
            check_line_boundary(&opts, "- [x] a\n\n      b", "- [x]\na\n\nb\n")) return 1;
        /* Six columns leave no content after a two-space indent and
         * two quote prefixes. Seven columns fit both and one character. */
        for (opts.width = 7; opts.width <= 8; opts.width++) {
            const char *quoted;

            quoted = opts.width == 7 ? "- x\n> > a\n> > b\n" : "- x\n  > > a\n  > > b\n";
            if (check_line_boundary(&opts, "- x\n  > > a\n  > > b", quoted) ||
                check_line_boundary(&opts, "- x\n  >   > a\n  >    > b", quoted) ||
                check_line_boundary(&opts, "- x\n  > >     a\n  > >     b", quoted) ||
                check_line_boundary(&opts, "- x\n  > > ```\n  > > a\n  > > b\n  > > ```", quoted) ||
                check_line_boundary(&opts, "- [x] a\n\n          a\n          b",
                                    opts.width == 7 ? "- [x]\na\n\na\nb\n" : "- [x] a\n\n      a\n      b\n")) return 1;
        }
        opts.width = 8;
        opts.margin_left = 1;
        if (check_line_boundary(&opts, "- x\n  > - y\n  >   > z", " - x\n   > -\n   > y\n > > z\n") ||
            check_line_boundary(&opts, "- a\n  > - x\n  >\n  >       a\n  >       b",
                                " - a\n   > -\n   > x\n   >\n   > a\n   > b\n")) return 1;
        opts.margin_left = 0;
        opts.width = 9;
        if (check_line_boundary(&opts, "1. ab(`a + b`)", "1.\n   ab(\n   a + b\n   )\n")) return 1;
        if (styled) {
            capture code;
            int failed;

            failed = incremental_capture(&opts, "1. ab(`a + b`)", 1, &code) != MDF_OK;
            failed |= expect_contains(code.out, "ab(\n   \033[35ma + b\033[0m\n   )", "only the code is colored");
            capture_free(&code);
            if (failed) return 1;
        }
        opts.margin_right = 0;
        for (opts.width = 19; opts.width <= 21; opts.width++) {
            const char *phrase;
            const char *wrapped;
            capture code;
            int failed;

            phrase = "(`type(scope): summary`).";
            wrapped = opts.width < 21 ? "(type(scope):\n summary).\n" : "(type(scope): summary\n).\n";
            if (check_line_boundary(&opts, phrase, wrapped)) return 1;
            failed = incremental_capture(&opts, phrase, 1, &code) != MDF_OK;
            failed |= expect(code.out && !strcmp(code.out, styled && opts.width == 21 ?
                             "(\033[35mtype(scope): summary\033[0m\n).\n" : wrapped),
                             "only an overlong standalone parenthesized phrase wraps in plain style");
            capture_free(&code);
            if (failed) return 1;
        }
        for (opts.width = 16; opts.width <= 20; opts.width++) {
            if (check_line_boundary(&opts, "> 1. item\n>    > text more text more",
                                    "> 1. item\n>    > text more\n>    > text more\n")) return 1;
        }
    }
    for (w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
        opts.width = widths[w];
        for (styled = 0; styled < 2; styled++) {
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            for (pad = 0; pad <= 3; pad++) {
                sprintf(input, "    code\n>%*s\n> b", pad, "");
                if (check_line_boundary(&opts, input, "code\n\n>\n> b\n")) return 1;
                sprintf(input, "    code\n>%*s\n>     second", pad, "");
                if (check_line_boundary(&opts, input, "code\n\n>\n> second\n")) return 1;
                sprintf(input, "- a\n\n      code\n>%*s\n> > b", pad, "");
                if (check_line_boundary(&opts, input, "- a\n\n  code\n\n>\n> > b\n")) return 1;
                sprintf(input, "> a\n>%*s\n>\n> b", pad, "");
                if (check_line_boundary(&opts, input, "> a\n>\n>\n> b\n")) return 1;
                sprintf(input, "> a\n>\n>%*s\n>\n> b", pad, "");
                if (check_line_boundary(&opts, input, "> a\n>\n>\n>\n> b\n")) return 1;
                sprintf(input, "> a\n>%*s\n\n> b", pad, "");
                if (check_line_boundary(&opts, input, "> a\n\n> b\n")) return 1;
                sprintf(input, "- a\n  - b\n    > q\n  >%*s\n  > r\n\nend", pad, "");
                if (check_line_boundary(&opts, input, "- a\n  - b\n    > q\n  >\n  > r\n\nend\n")) return 1;
                sprintf(input, "- a\n  - b\n    > q\n  >%*s\nend\n\nmore", pad, "");
                if (check_line_boundary(&opts, input, "- a\n  - b\n    > q\n\nend\n\nmore\n")) return 1;
            }
            if (check_line_boundary(&opts, "**/var/log**//application/*name*", "/var/log//application/name\n") ||
                check_line_boundary(&opts, "**see *dir*//app/_name_ end**", "see dir//app/name end\n") ||
                check_line_boundary(&opts, "*see **dir**//app/*name* end*", "see dir//app/name end\n") ||
                check_line_boundary(&opts, "*dir*//app/_name_", "dir//app/name\n") ||
                check_line_boundary(&opts, "**dir**www.site/*file*", "dirwww.site/file\n") ||
                check_line_boundary(&opts, "**dir** //app/*name*", "dir //app/*name*\n") ||
                check_line_boundary(&opts, "**dir**\302\240//app/*name*", "dir\302\240//app/*name*\n") ||
                check_line_boundary(&opts, "*dir*\342\200\203www.site/*file*", "dir\342\200\203www.site/*file*\n")) return 1;
            for (n = 0; n <= 1; n++) {
                mdf_options links;

                links = opts;
                links.osc8 = (int)n;
                if (check_line_boundary(&links, "*See [guide](url)*2nd edition",
                                        n && styled ? "See guide2nd edition\n" : "See guide (url)2nd edition\n") ||
                    check_line_boundary(&links, "*See [guide2](url)*2nd edition",
                                        n && styled ? "See guide22nd edition\n" : "See guide2 (url)2nd edition\n") ||
                    check_line_boundary(&links, "*See <https://x/2>*2nd edition", "See https://x/22nd edition\n") ||
                    check_line_boundary(&links, "*See <https://x/>*.txt after", "See https://x/.txt after\n") ||
                    check_line_boundary(&links, "*See `code2`*2nd edition", "See code22nd edition\n")) return 1;
            }
            if (check_nested_boundaries(&opts) || check_list_block_boundaries(&opts) ||
                check_indented_quote_boundaries(&opts) ||
                check_line_boundary(&opts, "*Use _*. next", "Use _. next\n") ||
                check_line_boundary(&opts, "*foo _bar（*€5*）_* f", "foo bar（€5） f\n") ||
                check_line_boundary(&opts, "*foo _bar(*<https://a.com>*)_* f", "foo bar(https://a.com) f\n")) return 1;
            if (check_line_boundary(&opts, "**See *docs/*.** next", "See docs/. next\n") ||
                check_line_boundary(&opts, "**See *docs/*. end** next", "See docs/. end next\n") ||
                check_line_boundary(&opts, "**See *docs/*.c* end** next", "See docs/*.c end next\n") ||
                check_line_boundary(&opts, "*See **files src/*.c** today* plain", "See files src/*.c today plain\n") ||
                check_line_boundary(&opts, "**See ***files src/*.界*** today** plain", "See files src/*.界 today plain\n") ||
                check_line_boundary(&opts, "*See __files src/*.c__ today* plain", "See files src/*.c today plain\n") ||
                check_line_boundary(&opts, "*See __files 2*3=6__ today* plain", "See files 2*3=6 today plain\n") ||
                check_line_boundary(&opts, "*one**two docs/*. plain", "onetwo docs/. plain\n") ||
                check_line_boundary(&opts, "__*src/*.界*__ next", "src/*.界 next\n")) return 1;
            if (check_line_boundary(&opts, "**Use <https://a.com>_** tail", "Use https://a.com_ tail\n") ||
                check_line_boundary(&opts, "**Use `code`_** tail", "Use code_ tail\n") ||
                check_line_boundary(&opts, "**Use [word](url)_** tail", "Use word (url)_ tail\n") ||
                check_line_boundary(&opts, "**Use `code`_yes_** tail", "Use codeyes tail\n") ||
                check_line_boundary(&opts, "**Use word_yes_** tail", "Use word_yes_ tail\n")) return 1;
            if (check_line_boundary(&opts, "> 9. a\n> 1. b\n>\n>      more\n> 1. c",
                                    "> 9. a\n> 10. b\n>\n>       more\n> 11. c\n") ||
                check_line_boundary(&opts, "> 1. a\n> 100. b\n>\n>        more\n> 1. c",
                                    "> 1. a\n> 2. b\n>\n>      more\n> 3. c\n") ||
                check_line_boundary(&opts, "> - a\n>\n>     more\n> - b", "> - a\n>\n>     more\n> - b\n") ||
                check_line_boundary(&opts, "> 9. a\n> 1. b\n>    > x\n>      more\n> 1. c",
                                    "> 9. a\n> 10. b\n>     > x\n>       more\n> 11. c\n") ||
                check_line_boundary(&opts, "9. a\n1. b\n\n     more\n1. c", "9. a\n10. b\n\n    more\n11. c\n") ||
                check_line_boundary(&opts, "> 9. a\n> 1. b\n>      more\n> 1. c", "> 9. a\n> 10. b more\n> 11. c\n")) return 1;
            if (check_line_boundary(&opts, "> 1. a\n>    > b\n>    c\n> 1. d", "> 1. a\n>    > b\n>    c\n> 2. d\n") ||
                check_line_boundary(&opts, "> - a\n>   > b\n>   c\n> - d", "> - a\n>   > b\n>   c\n> - d\n") ||
                check_line_boundary(&opts, "> 1. a\n>    > b\n>    > > x\n>    c\n>    cont\n> 1. d",
                                    "> 1. a\n>    > b\n>    > > x\n>    c cont\n> 2. d\n")) return 1;
            if (check_line_boundary(&opts, "> ```\n> code\n>\t```\n**after**", "> code\n\nafter\n") ||
                check_line_boundary(&opts, ">\t```\n>\tcode\n>\t```\n**after**", ">   code\n\nafter\n") ||
                check_line_boundary(&opts, "> ```\n>\t  ```\n> code\n>\t ```\n**after**",
                                    ">     ```\n> code\n\nafter\n") ||
                check_line_boundary(&opts, " >\t```\n >\tcode\n >\t```\n**after**", ">  code\n\nafter\n") ||
                check_line_boundary(&opts, "> > ```\n> >\tcode\n> >\t```\n**after**", "> > code\n\nafter\n") ||
                check_line_boundary(&opts, ">\t>\t```\n>\t>\tcode\n>\t>\t```\n**after**",
                                    "> >   code\n\nafter\n")) return 1;
            if (check_line_boundary(&opts, "> **a `b\n> def** end", "> a `b def end\n") ||
                check_line_boundary(&opts, "> **a ``b`\n> def** end", "> a ``b` def end\n") ||
                check_line_boundary(&opts, "> **a `b`\n> def** end", "> a b def end\n") ||
                check_line_boundary(&opts, "> **a `b**\n> def", "> a `b def\n") ||
                check_line_boundary(&opts, "> **a `b\n# def", "> a `b\n# def\n") ||
                check_line_boundary(&opts, "> **a `b\n\ndef", "> a `b\n\ndef\n")) return 1;
            if (check_line_boundary(&opts, "- a\n  > 100. b  \n  text\n  > 9. c\n- d",
                                    "- a\n  > 100. b\n  text\n  > 9. c\n- d\n") ||
                check_line_boundary(&opts, "1. a\n   > 100. b  \n   text\n   > 9. c\n1. d",
                                    "1. a\n   > 100. b\n   text\n   > 9. c\n2. d\n") ||
                check_line_boundary(&opts, "1. a\n   > # head\n   >\n   > next\n1. b",
                                    "1. a\n   > # head\n   >\n   > next\n2. b\n") ||
                check_line_boundary(&opts, "1. a\n   > # head\n   > \nplain", "1. a\n   > # head\n\nplain\n") ||
                check_line_boundary(&opts, "1. a\n   > # head\n   >\nplain", "1. a\n   > # head\n\nplain\n") ||
                check_line_boundary(&opts, "1. a\n   > # head\n   > \n   > next\n1. b",
                                    "1. a\n   > # head\n   >\n   > next\n2. b\n")) return 1;
            if (check_line_boundary(&opts, "- one\n  > two\n> - fresh\n> - second",
                                    "- one\n  > two\n>\n> - fresh\n> - second\n") ||
                check_line_boundary(&opts, "1. one\n   > two\n> 1. fresh\n> 1. second",
                                    "1. one\n   > two\n>\n> 1. fresh\n> 2. second\n") ||
                check_line_boundary(&opts, "- one\n  > **two\n> - fresh\n> - second",
                                    "- one\n  > two\n>\n> - fresh\n> - second\n") ||
                check_line_boundary(&opts, "- one\n  > two\n> fresh\n> second", "- one\n  > two\n\n> fresh second\n") ||
                check_line_boundary(&opts, "- one\n  > two\n  > three", "- one\n  > two three\n")) return 1;
            if (opts.width >= 40) {
                /* Four source columns per level become two printed columns.
                 * Numbering can still widen at the deepest level. */
                char deep[768];
                char visible[512];
                int level;

                for (i = 0; i < 3; i++) {
                    const char *marker;

                    marker = i ? "1." : "-";
                    deep[0] = visible[0] = '\0';
                    for (level = 0; level < (i == 2 ? 15 : 16); level++) {
                        sprintf(deep + strlen(deep), "%*s%s x\n", 4 * level, "", marker);
                        sprintf(visible + strlen(visible), "%*s%s x\n", 2 * level, "", marker);
                    }
                    if (i == 2) {
                        for (level = 9; level <= 11; level++) {
                            sprintf(deep + strlen(deep), "%60s%d. x\n", "", level == 9 ? 9 : 1);
                            sprintf(visible + strlen(visible), "%30s%d. x\n", "", level);
                        }
                    }
                    if (check_line_boundary(&opts, deep, visible)) return 1;
                }
            }
            if (check_line_boundary(&opts, "42  \nunits", "42\nunits\n") ||
                check_line_boundary(&opts, "> 42  \n> units", "> 42\n> units\n") ||
                check_line_boundary(&opts, "- total:  \n  42  \n  units", "- total:\n  42\n  units\n") ||
                check_line_boundary(&opts, "- total:  \n  42 \n  units", "- total:\n  42 units\n") ||
                check_line_boundary(&opts, "- total:  \n  42\t  \n  units", "- total:\n  42\n  units\n") ||
                check_line_boundary(&opts, "- total:  \n  42 \t \n  units", "- total:\n  42 units\n") ||
                check_line_boundary(&opts, "- [  \n  units", "- [\n  units\n") ||
                check_line_boundary(&opts, "- total:  \n  42  kg\n  units", "- total:\n  42 kg units\n") ||
                check_line_boundary(&opts, "> - total:  \n>   42  \n>   units", "> - total:\n>   42\n>   units\n") ||
                check_line_boundary(&opts, "1. total  \n   42  \n   units", "1. total\n   42\n   units\n")) return 1;
            if (check_line_boundary(&opts, "- [", "- [\n") ||
                check_line_boundary(&opts, "- [x", "- [x\n") ||
                check_line_boundary(&opts, "- [x]", "- [x]\n") ||
                check_line_boundary(&opts, "> - [X]", "> - [X]\n") ||
                check_line_boundary(&opts, "- [x]\n", "- [x]\n")) return 1;
            if (check_line_boundary(&opts, "- fill in\n_\nthen continue", "- fill in _ then continue\n") ||
                check_line_boundary(&opts, "- fill in\n  __\n  then continue", "- fill in __ then continue\n") ||
                check_line_boundary(&opts, "fill in _ and __ here", "fill in _ and __ here\n") ||
                check_line_boundary(&opts, "two * three ** four", "two * three ** four\n")) return 1;
            if (check_line_boundary(&opts, "> variable_\n> _italic_ end", "> variable_ italic end\n") ||
                check_line_boundary(&opts, "> variable__\n__strong__ end", "> variable__ strong end\n") ||
                check_line_boundary(&opts, "> - name_\n>   _value_ end", "> - name_ value end\n") ||
                check_line_boundary(&opts, "> **a variable_\n> _italic_ end** ok", "> a variable_ italic end ok\n") ||
                check_line_boundary(&opts, "> **one [ref]\n> three** end", "> one [ref] three end\n") ||
                check_line_boundary(&opts, "> **one [ref] \n> three** end", "> one [ref] three end\n") ||
                check_line_boundary(&opts, "> **[ref]\n> three** end", "> [ref] three end\n") ||
                check_line_boundary(&opts, "> *one [ref\n> three* end", "> one [ref three end\n") ||
                check_line_boundary(&opts, "> **one [ref](x\n> three** end", "> one [ref](x three end\n") ||
                check_line_boundary(&opts, "> **one [ref]\nthree** end", "> one [ref] three end\n") ||
                check_line_boundary(&opts, "> **one [ref]  \n> three** end", "> one [ref]\n> three end\n") ||
                check_line_boundary(&opts, "> *one <ref\n> three* end", "> one <ref three end\n") ||
                check_line_boundary(&opts, "> **one [ref](x)\n> three** end", "> one ref (x) three end\n") ||
                check_line_boundary(&opts, "> **one [ref]\n# Three", "> one [ref]\n# Three\n") ||
                check_line_boundary(&opts, "> **one [ref]\n\nthree** end", "> one [ref]\n\nthree** end\n")) return 1;
            if (check_line_boundary(&opts, "> hi  \n\n> I\n> am here", "> hi\n\n> I am here\n") ||
                check_line_boundary(&opts, "> hi\n\n> I\n> am here", "> hi\n\n> I am here\n") ||
                check_line_boundary(&opts, "> hi\n\n> I\nam here", "> hi\n\n> I am here\n") ||
                check_line_boundary(&opts, "> hi\n>\n> I\n> agree", "> hi\n>\n> I agree\n") ||
                check_line_boundary(&opts, "> hi\n\n> > A\n> > B", "> hi\n\n> > A\n> > B\n")) return 1;
            for (i = 0; i < 2; i++) {
                char op;

                op = i ? '<' : '>';
                sprintf(input, "1. list\n\n   %c= 5\n\n1. next", op);
                sprintf(expected, "1. list\n\n   %c= 5\n\n2. next\n", op);
                if (check_line_boundary(&opts, input, expected)) return 1;
                sprintf(input, "> 1. list\n>\n>    %c= 5\n> 1. next", op);
                sprintf(expected, "> 1. list\n>\n>    %c= 5\n> 2. next\n", op);
                if (check_line_boundary(&opts, input, expected)) return 1;
            }
            if (check_line_boundary(&opts, "plain\n---\nworld", "plain\n\nworld\n") ||
                check_line_boundary(&opts, "> - item\n  ---\nworld", "> - item\nworld\n") ||
                check_line_boundary(&opts, "> - item\n> ---\n> next", "> - item --- next\n") ||
                check_line_boundary(&opts, "> - item\n--\nworld", "> - item -- world\n") ||
                check_line_boundary(&opts, "> - item\n---word\nworld", "> - item ---word world\n") ||
                check_line_boundary(&opts, "> - item\n**bold**\nworld", "> - item bold world\n") ||
                check_line_boundary(&opts, "1. a\n   > 10. b\n   >     > ```\n   >     > abc\n   >     > def\n   >     > ```\n   > 1. c\n1. d",
                                     "1. a\n   > 10. b\n   >     > abc\n   >     > def\n\n   > 11. c\n2. d\n") ||
                check_line_boundary(&opts, "1. a\n   > 10. b\n   >     > 100. c\n   >     >      > ```\n   >     >      > abc\n   >     >      > def\n   >     >      > ```\n   >     > 1. d\n   > 1. e\n1. f",
                                     "1. a\n   > 10. b\n   >     > 100. c\n   >     >      > abc\n   >     >      > def\n\n   >     > 101. d\n   > 11. e\n2. f\n") ||
                check_line_boundary(&opts, "1. a\n   > 10. b\n   >     > 100. c\n   >     >      ```\n   >     >      abc\n   >     >      def\n   >     >      ```\n   >     > 1. d\n   > 1. e\n1. f",
                                     "1. a\n   > 10. b\n   >     > 100. c\n   >     >      abc\n   >     >      def\n\n   >     > 101. d\n   > 11. e\n2. f\n") ||
                check_line_boundary(&opts, "1. a\n   > 10. b\n   >     > # title\n   > 1. c\n1. d",
                                     "1. a\n   > 10. b\n   >     > # title\n   > 11. c\n2. d\n") ||
                check_line_boundary(&opts, "1. a\n   > 10. b\n   >     > abc\n   > 1. c\n1. d",
                                     "1. a\n   > 10. b\n   >     > abc\n   > 11. c\n2. d\n") ||
                check_line_boundary(&opts, "1. a\n   ```\n   x\n\n   y\n   ```\n1. b",
                                     "1. a\n   x\n\n   y\n\n2. b\n") ||
                check_line_boundary(&opts, "1. a\n   ```\n   x\n   \n   y\n   ```\n1. b",
                                     "1. a\n   x\n\n   y\n\n2. b\n") ||
                check_line_boundary(&opts, "10. item\n\n\t\t**one**\n\t\t**two**\n\t\t**three**\n1. next",
                                     "10. item\n\n    **one**\n    **two**\n    **three**\n\n11. next\n") ||
                check_line_boundary(&opts, "first\n\tsecond\nthird",
                                     "first\n\nsecond\n\nthird\n") ||
                check_line_boundary(&opts, "first\n    second\nthird",
                                     "first\n\nsecond\n\nthird\n") ||
                check_line_boundary(&opts, "1. A\n   > # title\n\n1. B",
                                     "1. A\n   > # title\n2. B\n") ||
                check_line_boundary(&opts, "1. A\n   > ```\n   > foo\n   > ```\n\n1. B",
                                     "1. A\n   > foo\n\n\n2. B\n") ||
                check_line_boundary(&opts, "1. a\n\n       **abc**\n       - foo\n       # foo\n       ```\n       > foo\n       end\n1. b",
                                     "1. a\n\n   **abc**\n   - foo\n   # foo\n   ```\n   > foo\n   end\n\n2. b\n") ||
                check_line_boundary(&opts, "1. p\n   1. c\n   1. d\n1. n\n   1. e",
                                           "1. p\n  1. c\n  2. d\n2. n\n  1. e\n") ||
                check_line_boundary(&opts, "7) a\n   2) b\n      3) c\n   2) d\n7) e\n",
                                           "7) a\n  2) b\n    3) c\n  3) d\n8) e\n") ||
                check_line_boundary(&opts, "1. p\n   1. c\n\n1. n", "1. p\n  1. c\n\n2. n\n") ||
                check_line_boundary(&opts, "> 1. p\n>    1. sub\n> 1. next", "> 1. p\n>   1. sub\n> 2. next\n") ||
                check_line_boundary(&opts, "1. A\n   1. C\n      1. D\n\n   after\n\n1. B",
                                     "1. A\n  1. C\n    1. D\n\n   after\n\n2. B\n") ||
                check_line_boundary(&opts, "1. A\n   1. C\n      1. D\n\n      after\n\n   1. D\n1. B",
                                     "1. A\n  1. C\n    1. D\n\n     after\n\n  2. D\n2. B\n") ||
                check_line_boundary(&opts, "1. A\n   - [x] foo\n\n   after\n\n1. B",
                                     "1. A\n\n   - [x] foo\n\n   after\n\n2. B\n") ||
                check_line_boundary(&opts, "- item\n\n  > # title", "- item\n\n  > # title\n") ||
                check_line_boundary(&opts, "1. item\n\n   > - x\n   > - y\n1. next",
                                     "1. item\n\n   > - x\n   > - y\n2. next\n") ||
                check_line_boundary(&opts, "> 1. a\n   - next", "> 1. a\n  - next\n") ||
                check_line_boundary(&opts, "- [a] foo\n\n  bar", "- [a] foo\n\n  bar\n") ||
                check_line_boundary(&opts, "- [a](url) foo\n\n  bar", "- a (url) foo\n\n  bar\n") ||
                check_line_boundary(&opts, "- [X] foo\n\n      bar", "- [X] foo\n\n      bar\n") ||
                check_line_boundary(&opts, "- [ ] foo\n\n      bar", "- [ ] foo\n\n      bar\n") ||
                check_line_boundary(&opts, "1. A\n   1. B\n\n2024\n\n1. C", "1. A\n  1. B\n\n2024\n\n1. C\n") ||
                check_line_boundary(&opts, "1. A\n   1. B\n\n   2024\n\n1. C", "1. A\n  1. B\n\n   2024\n\n2. C\n") ||
                check_line_boundary(&opts, "1. A\n   1. B\n2024", "1. A\n  1. B 2024\n") ||
                check_line_boundary(&opts, "1. A\n   1. B\n\n1)\n\n1. C", "1. A\n  1. B\n\n1)\n\n1. C\n") ||
                check_line_boundary(&opts, "1. a\n   > 10. b\n   >     ```text\n   >     **raw**\n   >     ```\n   > 1. c",
                                     "1. a\n   > 10. b\n   >     **raw**\n\n   > 11. c\n") ||
                check_line_boundary(&opts, "10. a\n\t> 10. b\n\t> \t```\n\t> \t**raw**\n\t> \t```\n\t> \tinside\n\t> 1. c\n1. d",
                                     "10. a\n    > 10. b\n    >     **raw**\n\n    >     inside\n    > 11. c\n11. d\n") ||
                check_line_boundary(&opts, "10. item\n\t**inside paragraph**\n1. next",
                                     "10. item inside paragraph\n11. next\n") ||
                check_line_boundary(&opts, "10. item\n\n \t**inside paragraph**\n1. next",
                                     "10. item\n\n    inside paragraph\n11. next\n") ||
                check_line_boundary(&opts, "1. a\n\t- b\n1. c", "1. a\n\n   - b\n2. c\n") ||
                check_line_boundary(&opts, "1. a\n   ```\n\tcode\n    code\n   ```\n1. b",
                                     "1. a\n    code\n    code\n\n2. b\n") ||
                check_line_boundary(&opts, "10. A\n\t```\n\tcode\n\t```\n1. B",
                                     "10. A\n    code\n\n11. B\n") ||
                check_line_boundary(&opts, "10. A\n    1. B\n    > ```\n    > hi\n    > ```\n1. C\n\n**after**",
                                     "10. A\n  1. B\n    > hi\n\n11. C\n\nafter\n") ||
                check_line_boundary(&opts, "1. foo\n   ```\n   code\n   ```\n   inside paragraph\n\n1. start",
                                     "1. foo\n   code\n\n   inside paragraph\n\n2. start\n") ||
                check_line_boundary(&opts, "- outer\n  > - inner\n\n> outside",
                                     "- outer\n  > - inner\n\n> outside\n") ||
                check_line_boundary(&opts, "- outer\n  > - inner\n\n > outside",
                                     "- outer\n  > - inner\n\n> outside\n") ||
                check_line_boundary(&opts, "- outer\n  > 1. inner\n\n> # outside\n> test",
                                     "- outer\n  > 1. inner\n\n> # outside\n> test\n") ||
                check_line_boundary(&opts, "10. first\n    > - item\n    > - next\n1. second\n",
                                     "10. first\n    > - item\n    > - next\n11. second\n") ||
                check_line_boundary(&opts, "10. first\n    > - [x] item\n    > 1. next\n1. second\n",
                                     "10. first\n    > - [x] item\n    > 1. next\n11. second\n") ||
                check_line_boundary(&opts, "1. A\n\n   # part\n\n1. B", "1. A\n\n   # part\n\n2. B\n") ||
                check_line_boundary(&opts, "1. A\n   1. C\n\noutside\n\n1. B",
                                     "1. A\n  1. C\n\noutside\n\n1. B\n") ||
                check_line_boundary(&opts, "> 1. p\n1. n", "> 1. p\n1. n\n")) return 1;
            for (q = 1; q < sizeof(quotes) / sizeof(quotes[0]); q++) {
                for (i = 0; i <= 3; i++) {
                    const char *prefix;

                    prefix = quotes[q];
                    sprintf(input, "%s1. First\n%.*s%*s\n%s1. Second", prefix, (int)strlen(prefix) - 1,
                            prefix, (int)i, "", prefix);
                    sprintf(expected, "%s1. First\n%.*s\n%s2. Second\n", prefix, (int)strlen(prefix) - 1,
                            prefix, prefix);
                    if (check_line_boundary(&opts, input, expected)) return 1;
                }
            }
            if (check_line_boundary(&opts, "> 1. First\n> \n>    More text\n> 1. Second",
                                          "> 1. First\n>\n>    More text\n> 2. Second\n") ||
                check_line_boundary(&opts, "- First\n\n  > Note\n\n      **literal**\n      next\n- Second",
                                    "- First\n\n  > Note\n\n  **literal**\n  next\n\n- Second\n") ||
                check_line_boundary(&opts, "10. First\n\n    > Note\n\n    ```\n    **literal**\n    ```\n1. Second",
                                    "10. First\n\n    > Note\n\n    **literal**\n\n11. Second\n") ||
                check_line_boundary(&opts, "1. First\n   > Note\n\n   More text\n1. Second",
                                    "1. First\n   > Note\n\n   More text\n2. Second\n")) return 1;
            if (check_line_boundary(&opts, "> a\n\n>     code", "> a\n\n> code\n") ||
                check_line_boundary(&opts, "> a\n>\n>     code", "> a\n>\n> code\n") ||
                check_line_boundary(&opts, "- a\n  >     one\n  >     two", "- a\n  > one\n  > two\n") ||
                check_line_boundary(&opts, "- a\n  > note\n  >     one\n  >     two",
                                    "- a\n  > note\n  > one\n  > two\n") ||
                check_line_boundary(&opts, "1. a\n   > >     one\n   > >     two\n1. b",
                                    "1. a\n   > > one\n   > > two\n\n2. b\n") ||
                check_line_boundary(&opts, "1. before\n   > 1. inside\n\n> - fresh\n\n7. after",
                                    "1. before\n   > 1. inside\n\n> - fresh\n\n7. after\n") ||
                check_line_boundary(&opts, "1. before\n   > 1. inside\n\n   > - fresh\n\n7. after",
                                    "1. before\n   > 1. inside\n\n   > - fresh\n\n2. after\n")) return 1;
            if (check_line_boundary(&opts, "> - first\n>   # Heading\n> - next\n",
                                    "> - first\n> # Heading\n> - next\n") ||
                check_line_boundary(&opts, "- build\n  > ```make\n  > \t@make all\n  > \t@make test\n  > ```\n- last",
                                    "- build\n  > \t@make all\n  > \t@make test\n\n- last\n") ||
                check_line_boundary(&opts, "1. item\n   > ```\n   > \tfoo\n   > ```", "1. item\n   > \tfoo\n") ||
                check_line_boundary(&opts, "> 1. item\n>    ```\n> \tfoo\n>    ```", "> 1. item\n>     foo\n") ||
                check_line_boundary(&opts, "> 9. a\n> 1. b\n>    - child",
                                    "> 9. a\n> 10. b\n>     - child\n") ||
                check_line_boundary(&opts, "> 9. a\n> 1. b\n>    1. child",
                                    "> 9. a\n> 10. b\n>     1. child\n") ||
                check_line_boundary(&opts, "9. a\n1. b\n   > note\n   - child",
                                    "9. a\n10. b\n    > note\n\n    - child\n") ||
                check_line_boundary(&opts, "> 9. a\n> 1. b\n>    > note\n>    - child",
                                    "> 9. a\n> 10. b\n>     > note\n>     - child\n") ||
                check_line_boundary(&opts, "> - parent\n>   ```\n>   one\n> two\n>   three\n>   ```",
                                    "> - parent\n>   one\n>   two\n>   three\n") ||
                check_line_boundary(&opts, "> 9. a\n> 1. b\n>    ```\n> one\n>      two\n>    ```",
                                    "> 9. a\n> 10. b\n>     one\n>       two\n") ||
                check_line_boundary(&opts, "> 9. a\n> 1. b\n>    ```\n>    code\n>      indent\n>    ```\n>    after",
                                    "> 9. a\n> 10. b\n>     code\n>       indent\n\n>     after\n") ||
                check_line_boundary(&opts, "> 1. a\n> 100. b\n>      ```\n>       code\n>      ```\n>      after",
                                    "> 1. a\n> 2. b\n>     code\n\n>    after\n") ||
                check_line_boundary(&opts, "> > 8. first\n> >    continued once again\n> > 1. last",
                                    "> > 8. first\n> >    continued once again\n> > 9. last\n") ||
                check_line_boundary(&opts, "> > > - a\n> > >   b c\n> > > - d",
                                    "> > > - a\n> > >   b c\n> > > - d\n") ||
                check_line_boundary(&opts, "> - a\n>   > b c\n> - d", "> - a\n>   > b c\n> - d\n") ||
                check_line_boundary(&opts, "> > 8. first\n> >    ## Heading\n> > 1. next",
                                    "> > 8. first\n> > ## Heading\n> > 9. next\n") ||
                check_line_boundary(&opts, "> - first\n>   #tag\n> - next",
                                    "> - first #tag\n> - next\n")) return 1;
            if (check_line_boundary(&opts, "- item\n  >     \t@make\n", "- item\n  > \t@make\n") ||
                check_line_boundary(&opts, "- item\n  > \t@a\n  > \t\t@b", "- item\n  > @a\n  > \t@b\n") ||
                check_line_boundary(&opts, "> - item\n>   >     \t@make\n", "> - item\n>   > \t@make\n") ||
                check_line_boundary(&opts, "1. a\n   > 1. b\n   >    >     \t@make\n   > 1. c\n1. d",
                                    "1. a\n   > 1. b\n   >    > \t@make\n\n   > 2. c\n2. d\n")) return 1;
            if (check_line_boundary(&opts, "9. a\n   - child\n1. b  \n   continued\n1. c\n",
                                    "9. a\n\n   - child\n10. b\n    continued\n11. c\n") ||
                check_line_boundary(&opts, "9. a\n1. b  \ncontinued  \n   again  \n    extra\n1. c",
                                    "9. a\n10. b\n    continued\n    again\n     extra\n11. c\n") ||
                check_line_boundary(&opts, "1. a\n100. b  \n      continued\n1. c",
                                    "1. a\n2. b\n    continued\n3. c\n") ||
                check_line_boundary(&opts, "> 9. a\n> 1. b  \n>      continued\n> 1. c",
                                    "> 9. a\n> 10. b\n>       continued\n> 11. c\n") ||
                check_line_boundary(&opts, "> > 9. a\n> > 1. b  \n> >      continued\n> > 1. c",
                                    "> > 9. a\n> > 10. b\n> >       continued\n> > 11. c\n")) return 1;
            for (q = 2; q <= 4; q++) {
                const char *prefix;

                prefix = &"> > > > "[2 * (4 - q)];
                for (n = 0; n <= 3; n++) {
                    sprintf(input, "%s8. one\n%s%*s```foo``` tail\n%s1. two\n",
                            prefix, prefix, (int)n, "", prefix);
                    sprintf(expected, "%s8. one\n%s   foo tail\n%s9. two\n", prefix, prefix, prefix);
                    if (check_line_boundary(&opts, input, expected)) return 1;
                }
            }
            if (check_line_boundary(&opts, "one\n```two```\nthree", "one two three\n") ||
                check_line_boundary(&opts, "- one\n  ```two```\n- three", "- one two\n- three\n") ||
                check_line_boundary(&opts, "1. one\n   ````two````\n1. three", "1. one two\n2. three\n") ||
                check_line_boundary(&opts, "> one\n```two``` three", "> one two three\n") ||
                check_line_boundary(&opts, "> one\n> ```two```\n> three", "> one two three\n") ||
                check_line_boundary(&opts, "> - one\n>   ```two```\n> - three", "> - one two\n> - three\n")) return 1;
            if (check_line_boundary(&opts, "- ```abc``` more text\n- **second**", "- abc more text\n- second\n") ||
                check_line_boundary(&opts, "10. ````a``b```` more\n1. **second**", "10. a``b more\n11. second\n") ||
                check_line_boundary(&opts, "> - ```a b``` next", "> - a b next\n") ||
                check_line_boundary(&opts, "```abc``` more text\n\n**next**", "abc more text\n\nnext\n")) return 1;
            if (check_line_boundary(&opts, "10. ```sh\n    echo **hi**\n    second\n    ```\n11. next\n",
                                    "10. echo **hi**\n    second\n\n11. next\n") ||
                check_line_boundary(&opts, "1.   ```sh\n     a\n     b\n     ```\n", "1. a\n   b\n") ||
                check_line_boundary(&opts, "> - ```\n>   a\n>   b\n>   ```\n> - next", "> - a\n>   b\n\n> - next\n") ||
                check_line_boundary(&opts, "- `x` ok\n1. ``ab`` end", "- x ok\n1. ab end\n")) return 1;
            if (check_line_boundary(&opts, "    start\n    >\n    end\n", "start\n>\nend\n") ||
                check_line_boundary(&opts, "\tstart\n\t>", "start\n>\n") ||
                check_line_boundary(&opts, "100. a\n\t**item**\n100. b", "100. a\n**item**\n\n100. b\n") ||
                check_line_boundary(&opts, "100. a\n    **item**\n100. b", "100. a\n**item**\n\n100. b\n") ||
                check_line_boundary(&opts, "100. a\n     **item**\n100. b", "100. a item\n101. b\n") ||
                check_line_boundary(&opts, "100. a\n\t- task\n100. b", "100. a\n  - task\n101. b\n") ||
                check_line_boundary(&opts, ">     start\n>     >\n>     end", "> start\n> >\n> end\n") ||
                check_line_boundary(&opts, "- a\n\n      start\n      >\n      end\n- b",
                                    "- a\n\n  start\n  >\n  end\n\n- b\n") ||
                check_line_boundary(&opts, "1. a\n   100. b\n\n       example\n        **code**",
                                    "1. a\n  100. b\n\n   example\n    **code**\n")) return 1;
            if (check_line_boundary(&opts, "> > 8. first\n> text\n> > 1. second",
                                    "> > 8. first\n> text\n> > 1. second\n") ||
                check_line_boundary(&opts, "> 8. first\n> > 7. inner\n> 1. next", "> 8. first\n> > 7. inner\n> 1. next\n") ||
                check_line_boundary(&opts, "> 8. first\n>    > 7. inner\n> 1. next", "> 8. first\n>    > 7. inner\n> 9. next\n") ||
                check_line_boundary(&opts, "> > 8. first\n> > > 7. inner\n> > 1. next",
                                    "> > 8. first\n> > > 7. inner\n> > 1. next\n") ||
                check_line_boundary(&opts, "1. outer\n   > 8. first\n   > > 7. inner\n   > 1. next\n1. last",
                                    "1. outer\n   > 8. first\n   > > 7. inner\n   > 1. next\n2. last\n") ||
                check_line_boundary(&opts, "> > 8. first\n>\n> > 1. second",
                                    "> > 8. first\n>\n> > 1. second\n") ||
                check_line_boundary(&opts, "> > 8. first\n> >\n> > 1. second",
                                    "> > 8. first\n> >\n> > 9. second\n") ||
                check_line_boundary(&opts, "> 8. first\n>    > 7. inner\n>\n>    > 1. second\n> 1. finish",
                                    "> 8. first\n>    > 7. inner\n>\n>    > 1. second\n> 9. finish\n") ||
                check_line_boundary(&opts, "1. a\n   > 8. first\n   >    ```\n   >    foo\n   >    ```\n\n   > 1. second\n1. b",
                                    "1. a\n   > 8. first\n   >    foo\n\n\n   > 1. second\n2. b\n") ||
                check_line_boundary(&opts, "> 8. first\n>    ```\n>    foo\n>    ```\n>\n> 1. second",
                                    "> 8. first\n>    foo\n\n>\n> 9. second\n")) return 1;
            opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
            for (n = 0; n < sizeof(modes) / sizeof(modes[0]); n++) {
                opts.table_buffer_mode = modes[n];
                if (check_line_boundary(&opts,
                        "1. outer\n   5. sub\n      > 8. inner\n   >    | h |\n   >    |---|\n   >    | r |\n   1. next\n1. end",
                        "1. outer\n  5. sub\n     > 8. inner\n   >    +---+\n   >    | h |\n   >    +---+\n   >    | r |\n   >    +---+\n  1. next\n2. end\n") ||
                    check_line_boundary(&opts,
                        "1. outer\n   5. sub\n      > 8. inner\n      >    | h |\n      >    |---|\n      >    | r |\n   1. next\n1. end",
                        "1. outer\n  5. sub\n     > 8. inner\n     >    +---+\n     >    | h |\n     >    +---+\n     >    | r |\n     >    +---+\n  6. next\n2. end\n")) return 1;
                if (check_line_boundary(&opts, ">\t|a|b|\n>\t|---|---|\n>\t|1|2|",
                        ">   +---+---+\n>   | a | b |\n>   +---+---+\n>   | 1 | 2 |\n>   +---+---+\n") ||
                    check_line_boundary(&opts, ">\t>\t|h|\n>\t>\t|---|\n>\t>\t|b|",
                        "> >   +---+\n> >   | h |\n> >   +---+\n> >   | b |\n> >   +---+\n") ||
                    check_line_boundary(&opts, "> >\t|h|\n> >\t|---|\n> >\t|b|",
                        "> > +---+\n> > | h |\n> > +---+\n> > | b |\n> > +---+\n")) return 1;
                if (check_line_boundary(&opts, "1. *.md files\n   | H |\n   |---|\n   | b |\n1. next",
                        "1. .md files\n   +---+\n   | H |\n   +---+\n   | b |\n   +---+\n2. next\n") ||
                    check_line_boundary(&opts, "> 1. *.md files\n>    | H |\n>    |---|\n>    | b |\n> 1. next",
                        "> 1. .md files\n>    +---+\n>    | H |\n>    +---+\n>    | b |\n>    +---+\n> 2. next\n") ||
                    check_line_boundary(&opts, "- *.md files\n\n  |a|\n  |b|\n- next",
                        "- .md files\n\n  +---+\n  | a |\n  | b |\n  +---+\n- next\n") ||
                    check_line_boundary(&opts, "Files\n| H |\n|---|\n| b |\nNotes",
                        "Files\n\n+---+\n| H |\n+---+\n| b |\n+---+\nNotes\n") ||
                    check_line_boundary(&opts,
                        "1. first\n   > 8. inner\n   >    | h |\n   >    |---|\n   >    | b |\n\n   > 1. new\n1. last",
                        "1. first\n   > 8. inner\n   >    +---+\n   >    | h |\n   >    +---+\n   >    | b |\n   >    +---+\n\n   > 1. new\n2. last\n") ||
                    check_line_boundary(&opts, "> 8. first\n>    |a|\n>    |b|\n \n> 1. second",
                        "> 8. first\n>    +---+\n>    | a |\n>    | b |\n>    +---+\n\n> 1. second\n") ||
                    check_line_boundary(&opts, "> 8. first\n>    |a|\n>    |b|\n> \n> 1. second",
                        "> 8. first\n>    +---+\n>    | a |\n>    | b |\n>    +---+\n>\n> 9. second\n")) return 1;
                if (check_line_boundary(&opts,
                        "- Item\n\n  > Note\n\n      | A |\n      | --- |\n      | B |\n- Next",
                        "- Item\n\n  > Note\n\n  | A |\n  | --- |\n  | B |\n\n- Next\n") ||
                    check_line_boundary(&opts,
                        "- Item\n\n  > Note\n\n  | A |\n  | --- |\n  | B |\n- Next",
                        "- Item\n\n  > Note\n\n  +---+\n  | A |\n  +---+\n  | B |\n  +---+\n- Next\n") ||
                    check_line_boundary(&opts,
                        "> 1. Item\n> \n>        | A |\n>        | --- |\n>        | B |\n> 1. Next",
                        "> 1. Item\n>\n>    | A |\n>    | --- |\n>    | B |\n\n> 2. Next\n")) return 1;
                if (check_line_boundary(&opts,
                        "1. a\n   > 1. b\n   >    | h |\n   >    |---|\n   >    | x |\n   > 1. c\n1. d",
                        "1. a\n   > 1. b\n   >    +---+\n   >    | h |\n   >    +---+\n   >    | x |\n   >    +---+\n   > 2. c\n2. d\n") ||
                    check_line_boundary(&opts,
                        "10. a\n\t> 10. b\n\t> \t| h |\n\t> \t|---|\n\t> \t| x |\n\t> \tinside\n\t> 1. c\n1. d",
                        "10. a\n    > 10. b\n    >     +---+\n    >     | h |\n    >     +---+\n    >     | x |\n    >     +---+\n    >     inside\n    > 11. c\n11. d\n") ||
                    check_line_boundary(&opts,
                        "1. a\n\n   | h |\n   |---|\n   | b |\n\n   after\n\n1. b",
                        "1. a\n\n   +---+\n   | h |\n   +---+\n   | b |\n   +---+\n\n   after\n\n2. b\n") ||
                    check_line_boundary(&opts,
                        "10. item\n\n\t| h |\n\t|---|\n\t| b |\n\n1. next",
                        "10. item\n\n    +---+\n    | h |\n    +---+\n    | b |\n    +---+\n\n11. next\n") ||
                    check_line_boundary(&opts,
                        "> 1. a\n>    | h |\n>    |---|\n>    | b |\n>    after\n> 1. b",
                        "> 1. a\n>    +---+\n>    | h |\n>    +---+\n>    | b |\n>    +---+\n>    after\n> 2. b\n") ||
                    check_line_boundary(&opts,
                        "1. a\n   > | h |\n   > |---|\n   > | b |",
                        "1. a\n   > +---+\n   > | h |\n   > +---+\n   > | b |\n   > +---+\n") ||
                    check_line_boundary(&opts,
                        "1. item\n\t> > | h |\n\t> > |---|\n\t> > | b |\n1. next",
                        "1. item\n   > > +---+\n   > > | h |\n   > > +---+\n   > > | b |\n   > > +---+\n2. next\n") ||
                    check_line_boundary(&opts, ">>> | a |\n> > > | b |",
                        "> > > +---+\n> > > | a |\n> > > | b |\n> > > +---+\n") ||
                    check_line_boundary(&opts,
                        "> > | X |\n> > |---|\n> > | 1 |\n> | A |\n> |---|\n> | 2 |",
                        "> > +---+\n> > | X |\n> > +---+\n> > | 1 |\n> > +---+\n"
                        "> +---+\n> | A |\n> +---+\n> | 2 |\n> +---+\n") ||
                    check_line_boundary(&opts,
                        "| X |\n| 1 |\n> | A |\n> | 2 |\n| Y |\n| 3 |\n",
                        "+---+\n| X |\n| 1 |\n+---+\n> +---+\n> | A |\n> | 2 |\n> +---+\n"
                        "+---+\n| Y |\n| 3 |\n+---+\n") ||
                    check_line_boundary(&opts,
                        "> 1. item\n>    > text\n>    > | h |\n>    > |---|\n>    > | b |",
                        "> 1. item\n>    > text\n>    > +---+\n>    > | h |\n>    > +---+\n>    > | b |\n>    > +---+\n") ||
                    check_line_boundary(&opts, "> | a |\n| b |\n|---|\n| c |\n\noutside",
                        "> | a |\n\n+---+\n| b |\n+---+\n| c |\n+---+\n\noutside\n") ||
                    check_line_boundary(&opts, "> text\n| b |\n| c |\n\noutside",
                        "> text\n\n+---+\n| b |\n| c |\n+---+\n\noutside\n") ||
                    check_line_boundary(&opts, "| expr | value |\n| test | x<y",
                        "+------+-------+\n| expr | value |\n| test | x<y   |\n+------+-------+\n") ||
                    check_line_boundary(&opts, "| expr | value |\n| x<y | a<b |\n",
                        "+------+-------+\n| expr | value |\n| x<y  | a<b   |\n+------+-------+\n") ||
                    check_line_boundary(&opts, "|op|meaning|\n|---|---|\n>|greater\n=|equal\n",
                        "+----+---------+\n| op | meaning |\n+----+---------+\n| >  | greater |\n| =  | equal   |\n+----+---------+\n") ||
                    check_line_boundary(&opts, "> |op|meaning|\n>> | shift\n> >|greater",
                        "> +----+---------+\n> | op | meaning |\n> | >  | shift   |\n> | >  | greater |\n> +----+---------+\n") ||
                    check_line_boundary(&opts, "|x|y|\n|1|2|\n>|a|b|\n>|3|4|",
                        "+---+---+\n| x | y |\n| 1 | 2 |\n+---+---+\n> +---+---+\n> | a | b |\n> | 3 | 4 |\n> +---+---+\n") ||
                    check_line_boundary(&opts, "| x | y |\n|---|---|\n>=5 | yes\n<5 | no",
                        "+-----+-----+\n| x   | y   |\n+-----+-----+\n| >=5 | yes |\n| <5  | no  |\n+-----+-----+\n") ||
                    check_line_boundary(&opts, "> | h | h |\n> |---|---|\n>x | y\n> z | y\n",
                        "> +---+---+\n> | h | h |\n> +---+---+\n> | x | y |\n> | z | y |\n> +---+---+\n") ||
                    check_line_boundary(&opts, "> > | h | h |\n>>|---|---|\n>>x | y\n> >z | y",
                        "> > +---+---+\n> > | h | h |\n> > +---+---+\n> > | x | y |\n> > | z | y |\n> > +---+---+\n") ||
                    check_line_boundary(&opts, "> | x | y |\n>|---|---|\n>>=5 | yes\n>>5 | no",
                        "> +-----+-----+\n> | x   | y   |\n> +-----+-----+\n> | >=5 | yes |\n> | >5  | no  |\n> +-----+-----+\n") ||
                    check_line_boundary(&opts, "> | x | y |\n> |---|---|\n> >=5 | yes\n> >5 | no",
                        "> +-----+-----+\n> | x   | y   |\n> +-----+-----+\n> | >=5 | yes |\n> | >5  | no  |\n> +-----+-----+\n") ||
                    check_line_boundary(&opts, "| expr | value |\n| --- | --- |\n>> 2 | right\n<< 2 | left",
                        "+------+-------+\n| expr | value |\n+------+-------+\n| >> 2 | right |\n| << 2 | left  |\n+------+-------+\n") ||
                    check_line_boundary(&opts, "> | x | y |\n> |---|---|\n> >> 2 | r\n> > 5 | l",
                        "> +------+---+\n> | x    | y |\n> +------+---+\n> | >> 2 | r |\n> | > 5  | l |\n> +------+---+\n") ||
                    check_line_boundary(&opts, "| expr | value |\n| --- | --- |\n>     >=5 | yes\n<5 | no",
                        "+-------+-------+\n| expr  | value |\n+-------+-------+\n| > >=5 | yes   |\n| <5    | no    |\n+-------+-------+\n") ||
                    check_line_boundary(&opts, "> | expr | value |\n> | --- | --- |\n> >     >=5 | yes\n> <5 | no",
                        "> +-------+-------+\n> | expr  | value |\n> +-------+-------+\n> | > >=5 | yes   |\n> | <5    | no    |\n> +-------+-------+\n") ||
                    check_line_boundary(&opts, "| a |\n|---|\n| b |\n>     > | *hi* |\n> > | more |",
                        "+---+\n| a |\n+---+\n| b |\n+---+\n> > | *hi* |\n\n> > | more |\n") ||
                    check_line_boundary(&opts, "| a |\n|---|\n| b |\n>     > | *hi* |\n> | more |",
                        "+---+\n| a |\n+---+\n| b |\n+---+\n> > | *hi* |\n\n> | more |\n") ||
                    check_line_boundary(&opts, "| expr | value |\n| --- | --- |\n>     2 | right\n< 2 | left",
                        "+------+-------+\n| expr | value |\n+------+-------+\n| > 2  | right |\n| < 2  | left  |\n+------+-------+\n") ||
                    check_line_boundary(&opts, "> | x | y |\n> |---|---|\n> >>\t2 | r\n> >     5 | l",
                        "> +-----+---+\n> | x   | y |\n> +-----+---+\n> | >>\t2 | r |\n> | > 5 | l |\n> +-----+---+\n") ||
                    check_line_boundary(&opts, "| a |\n|---|\n| b |\n>     | *hi* |\n> | more |",
                        "+---+\n| a |\n+---+\n| b |\n+---+\n> | *hi* |\n\n> | more |\n") ||
                    check_line_boundary(&opts, "| a |\n|---|\n| b |\n> \t| *hi* |\n> | more |",
                        "+---+\n| a |\n+---+\n| b |\n+---+\n> | *hi* |\n\n> | more |\n") ||
                    check_line_boundary(&opts, "> | a |\n> |---|\n> | b |\n> >     | *hi* |\n> > | more |",
                        "> +---+\n> | a |\n> +---+\n> | b |\n> +---+\n> > | *hi* |\n\n> > | more |\n") ||
                    check_line_boundary(&opts, "| a |\n|---|\n| b |\n>> | c |\n>> |---|\n>> | d |",
                        "+---+\n| a |\n+---+\n| b |\n+---+\n> > +---+\n> > | c |\n> > +---+\n> > | d |\n> > +---+\n") ||
                    check_line_boundary(&opts, "| x | y |\n|---|---|\n>>= | r\n<<= | l",
                        "+-----+---+\n| x   | y |\n+-----+---+\n| >>= | r |\n| <<= | l |\n+-----+---+\n") ||
                    check_line_boundary(&opts, "> > | x | y |\n>> |---|---|\n> > >>= | r\n>> <<= | l",
                        "> > +-----+---+\n> > | x   | y |\n> > +-----+---+\n> > | >>= | r |\n> > | <<= | l |\n> > +-----+---+\n") ||
                    check_line_boundary(&opts, "> 8. first\n>    | A |\n>    |---|\n>    | a |\n> | B |\n> |---|\n> | b |\n> 1. next",
                        "> 8. first\n>    +---+\n>    | A |\n>    +---+\n>    | a |\n>    +---+\n"
                        "> +---+\n> | B |\n> +---+\n> | b |\n> +---+\n> 1. next\n") ||
                    check_line_boundary(&opts, "> 9. a\n> 1. b\n>    | h |\n>    |---|\n>    | x |\n>    after",
                        "> 9. a\n> 10. b\n>     +---+\n>     | h |\n>     +---+\n>     | x |\n>     +---+\n>     after\n") ||
                    check_line_boundary(&opts, "9. a\n1. b\n   | h |\n   |---|\n   | x |\n   after",
                        "9. a\n10. b\n    +---+\n    | h |\n    +---+\n    | x |\n    +---+\n    after\n") ||
                    check_line_boundary(&opts, "> 100. item\n>     | h |\n>     |---|\n>     | x |",
                        "> 100. item\n> | h |\n> |---|\n> | x |\n") ||
                    check_line_boundary(&opts, "> 100. item\n>      | h |\n>      |---|\n>      | x |",
                        "> 100. item\n>      +---+\n>      | h |\n>      +---+\n>      | x |\n>      +---+\n") ||
                    check_line_boundary(&opts, "> | h |\nnext", "> | h | next\n") ||
                    check_line_boundary(&opts, "> | h |\n", "> | h |\n") ||
                    check_line_boundary(&opts, "| a |\n| b |", "+---+\n| a |\n| b |\n+---+\n") ||
                    check_line_boundary(&opts,
                        "1. a\n   1. c\n   | h |\n   |---|\n   | b |\n\n   ```\n   code\n   ```\n1. b",
                        "1. a\n  1. c\n   +---+\n   | h |\n   +---+\n   | b |\n   +---+\n\n   code\n\n2. b\n") ||
                    check_line_boundary(&opts,
                        "1. start\n   - item\n\n| x | y |\n|---|---|\n| a | b |\n\n1. again",
                        "1. start\n\n   - item\n\n+---+---+\n| x | y |\n+---+---+\n| a | b |\n+---+---+\n\n1. again\n") ||
                    check_line_boundary(&opts,
                        "1. start\n   1. item\n\n   | x | y |\n   |---|---|\n   | a | b |\n\n1. again",
                        "1. start\n  1. item\n\n   +---+---+\n   | x | y |\n   +---+---+\n   | a | b |\n   +---+---+\n\n2. again\n"))
                    return 1;
            }
            for (q = 0; q < sizeof(quotes) / sizeof(quotes[0]); q++) {
                for (i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
                    pad = (int)strlen(items[i]);
                    for (n = 0; n < sizeof(words) / sizeof(words[0]); n++) {
                        sprintf(input, "%s%s*hi  \n%s%*s%s next* end",
                                quotes[q], items[i], quotes[q], pad, "", words[n].markdown);
                        sprintf(expected, "%s%shi\n%s%*s%s next end\n",
                                quotes[q], items[i], quotes[q], pad, "", words[n].visible);
                        if (check_line_boundary(&opts, input, expected)) return 1;
                    }
                    if (!pad) continue;
                    sprintf(expected, "%s%sitem\nworld\n", quotes[q], items[i]);
                    for (n = 0; n < sizeof(rules) / sizeof(rules[0]); n++) {
                        sprintf(input, "%s%sitem\n%s\nworld\n", quotes[q], items[i], rules[n]);
                        if (check_line_boundary(&opts, input, expected)) return 1;
                    }
                    for (n = 0; n < sizeof(blocks) / sizeof(blocks[0]); n++) {
                        sprintf(input, "%s%sabc  \n%s", quotes[q], items[i], blocks[n]);
                        sprintf(expected, "%s%sabc\n%s", quotes[q], items[i], blocks[n]);
                        if (check_line_boundary(&opts, input, expected)) return 1;
                    }
                }
            }
        }
    }
    for (opts.width = 16; opts.width <= 21; opts.width++) {
        for (styled = 0; styled < 2; styled++) {
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            if (check_line_boundary(&opts, "> > 8. first\n> >    continued once again\n> > 1. last",
                                    opts.width == 16 ? "> > 8. first\n> >    continued\n> >    once\n> >    again\n> > 9. last\n" :
                                    opts.width < 21 ? "> > 8. first\n> >    continued\n> >    once again\n> > 9. last\n" :
                                                     "> > 8. first\n> >    continued once\n> >    again\n> > 9. last\n")) return 1;
        }
    }
    opts.margin_right = 1;
    for (opts.width = 8; opts.width <= 10; opts.width++) {
        for (styled = 0; styled < 2; styled++) {
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            pad = opts.width - 3;
            sprintf(expected, "> a\n> %.*s\n> %s\n", pad, "abcdefgh", &"abcdefgh"[pad]);
            if (check_line_boundary(&opts, "> a  \n> abcdefgh\n", expected) ||
                check_line_boundary(&opts, "> a  \n> **abcdefgh**\n", expected)) return 1;
            pad -= 2;
            sprintf(expected, "> > a\n> > %.*s\n> > %s\n", pad, "abcdef", &"abcdef"[pad]);
            if (check_line_boundary(&opts, "> > a  \n> > abcdef\n", expected)) return 1;
        }
    }
    for (q = 1; q <= 2; q++) {
        static const char *const rows[] = {"1\n0\n0\n.\na\n", "10\n0.\na\n", "100\n. a\n", "100.\na\n"};

        for (opts.margin_left = 0; opts.margin_left <= 2; opts.margin_left += 2) {
            for (pad = 1; pad <= 4; pad++) {
                const char *p;
                size_t off;

                opts.width = opts.margin_left + (int)strlen(quotes[q]) + pad + opts.margin_right;
                sprintf(input, "%s100. a", quotes[q]);
                off = 0;
                for (p = rows[pad - 1]; *p; p = strchr(p, '\n') + 1)
                    off += (size_t)sprintf(expected + off, "%*s%s%.*s\n", opts.margin_left, "",
                                           quotes[q], (int)(strchr(p, '\n') - p), p);
                for (styled = 0; styled < 2; styled++) {
                    opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
                    if (check_line_boundary(&opts, input, expected)) return 1;
                }
            }
        }
    }
    opts.margin_left = 0;
    opts.width = 10;
    if (check_line_boundary(&opts, "> a  \n> 界界界界\n", "> a\n> 界界界\n> 界\n")) return 1;
    opts.width = 12;
    if (check_line_boundary(&opts, "1. a\n   > 10. b\n   >     > ```\n   >     > abc\n   >     > def\n   >     > ```\n   > 1. c\n1. d",
                            "1. a\n   > 10. b\n   > > abc\n   > > def\n\n   > 11. c\n2. d\n")) return 1;
    for (opts.width = 5; opts.width <= 11; opts.width++) {
        for (styled = 0; styled < 2; styled++) {
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            sprintf(expected, "%s%s", opts.width < 7 ? "100.\na\n" : "100. a\n",
                    opts.width < 9 ? "> hi\n" : opts.width == 9 ? "     > h\n     > i\n" : "     > hi\n");
            if (check_line_boundary(&opts, "100. a\n     > hi", expected)) return 1;
        }
    }
    for (opts.width = 9; opts.width <= 12; opts.width++) {
        for (styled = 0; styled < 2; styled++) {
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            if (check_line_boundary(&opts, "1. A\n   1. C\n\n   after more text\n\n1. B",
                                     "1. A\n  1. C\n\n   after\n   more\n   text\n\n2. B\n")) return 1;
        }
    }
    return 0;
}

static int test_list_stream_decisions(void)
{
    static const char *const markers[][2] = {
        {"-", "-"},
        {"1.", "2."},
    };
    size_t i;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(markers) / sizeof(markers[0]); i++) {
        const char *writes[] = {
            NULL, " ", "A", " ", "Beta", " ", "Tail", "\n",
            NULL, " ", "D", " ", "Echo", " ", "Final", "\n",
        };
        mdf_options opts;
        mdf_sink sink;
        mdf *inst;
        capture cap;

        writes[0] = markers[i][0];
        writes[8] = markers[i][1];
        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.width = 80;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) {
            fails += expect(0, "list stream renderer creates");
            continue;
        }
        fails += feed_bytewise(inst, &sink, &cap, markers[i][0]);
        fails += feed_bytewise(inst, &sink, &cap, " A ");
        fails += expect_write_sequence(&cap, writes, 3,
                                        "first list word reaches the sink at its space");
        fails += expect_trace_matches_writes(&cap, "first list word traces match sink writes");
        fails += feed_bytewise(inst, &sink, &cap, "Beta ");
        fails += expect_write_sequence(&cap, writes, 5,
                                        "two decided words reach the sink before the item newline");
        fails += feed_bytewise(inst, &sink, &cap, "Tail\n");
        fails += expect_write_sequence(&cap, writes, 7, "newline commits the final list word before the next item");
        fails += expect_trace_matches_writes(&cap, "last word on the list line matches its trace");
        fails += feed_bytewise(inst, &sink, &cap, markers[i][1]);
        fails += feed_bytewise(inst, &sink, &cap, " D Echo ");
        fails += expect_write_sequence(&cap, writes, 13,
                                        "second item streams while the list is still open");
        fails += expect_trace_matches_writes(&cap, "open list traces match sink writes");
        fails += feed_bytewise(inst, &sink, &cap, "Final\n");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "list stream finishes");
        fails += expect_write_sequence(&cap, writes, sizeof(writes) / sizeof(writes[0]),
                                        "complete list emits exactly one write per expected decision");
        fails += expect_trace_matches_writes(&cap, "complete list traces match sink writes");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_list_punctuation_decisions(void)
{
    static const struct {
        const char *punctuation;
        const char *following;
        const char *word;
        const char *wrapped;
        int width;
    } cases[] = {
        {"!", "b", "a!", "b", 4},
        {"?", "b", "a?", "b", 4},
        {"?", "\342\200\224" "b", "a?", "\342\200\224" "b", 4},
        {".", "B", "a.B", NULL, 80},
        {".", "b", "a.b", NULL, 80},
        {"!", "\"b", "a!\"b", NULL, 80},
        {"?", "\342\200\235" "b", "a?\342\200\235" "b", NULL, 80},
    };
    size_t i;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *wide[] = {"-", " ", NULL, " ", "buffer", "\n"};
        const char *narrow[] = {
            "-", " ", NULL, "\n", "  ", "b", "\n", "  ",
            "b", "u", "\n", "  ", "f", "f", "\n", "  ", "e", "r", "\n",
        };
        mdf_options opts;
        mdf_sink sink;
        mdf *inst;
        capture cap;

        wide[2] = cases[i].word;
        narrow[2] = cases[i].word;
        narrow[5] = cases[i].wrapped;
        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.width = cases[i].width;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) {
            fails += expect(0, "list punctuation renderer creates");
            continue;
        }
        fails += feed_bytewise(inst, &sink, &cap, "- a");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].punctuation);
        fails += expect_write_sequence(&cap, wide, 1, "punctuation waits for the following byte");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].following);
        fails += expect_write_sequence(&cap, narrow, cases[i].wrapped != NULL ? 3 : 1,
                                        "the following byte resolves the punctuation boundary");
        fails += expect_trace_matches_writes(&cap, "live list punctuation traces match sink writes");
        fails += feed_bytewise(inst, &sink, &cap, " buffer\n");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "list punctuation stream finishes");
        if (cases[i].width == 4) {
            fails += expect_write_sequence(&cap, narrow, sizeof(narrow) / sizeof(narrow[0]),
                                            "sentence punctuation keeps the first word on the marker line");
        } else {
            fails += expect_write_sequence(&cap, wide, sizeof(wide) / sizeof(wide[0]),
                                            "dotted words and quotes after punctuation stay attached");
        }
        fails += expect_trace_matches_writes(&cap, "finished list punctuation traces match sink writes");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_attached_emphasis_separator(void)
{
    static const struct {
        const char *prefix;
        const char *first;
        const char *word;
    } cases[] = {
        {"- x!\342\200\235", "-", "x!\342\200\235" "text"},
        {"- x!\"", "-", "x!\"text"},
        {"- ax", "-", "axtext"},
        {"Near ax", "Near", "axtext"},
    };
    size_t i;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *writes[] = {NULL, " ", NULL, "\n"};
        mdf_options opts;
        mdf_sink sink;
        mdf *inst;
        capture cap;

        writes[0] = cases[i].first;
        writes[2] = cases[i].word;
        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.width = 80;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) {
            fails += expect(0, "attached emphasis renderer creates");
            continue;
        }
        fails += feed_bytewise(inst, &sink, &cap, cases[i].prefix);
        fails += expect_write_sequence(&cap, writes, 1, "the next word's separator is still pending");
        fails += feed_bytewise(inst, &sink, &cap, "*text*\n");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "attached emphasis stream finishes");
        fails += expect_write_sequence(&cap, writes, sizeof(writes) / sizeof(writes[0]),
                                        "attached emphasis keeps its separator and the word stays together");
        fails += expect_trace_matches_writes(&cap, "attached emphasis traces match sink writes");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_long_mixed_stream(void)
{
    /* Zero-based deciding byte and cumulative writes in the first block.
     * Each subsequent heading also resolves two pending line breaks. */
    static const size_t decisions[][2] = {
        {1, 3}, {6, 4}, {10, 8}, {14, 11}, {17, 13}, {26, 15}, {33, 17}, {50, 18},
        {52, 21}, {56, 23}, {58, 24}, {59, 26}, {61, 28}, {67, 30}, {69, 32}, {74, 33}, {79, 35}, {85, 37}
    };
    static const char block[] = "# Plan now\n\n- Try **bold** *soft* [docs](https://x) here\n- Go again\n\nPlain text ends.\n\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    size_t j;
    size_t gap;
    size_t peak;
    size_t total;
    int fails;

    fails = 0;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 1;
    opts.width = 80;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
    gap = peak = total = 0;
    for (i = 0; i < 2048 && !fails; i++) {
        size_t step;
        size_t expected;

        step = expected = 0;
        for (j = 0; j < sizeof(block) - 1; j++) {
            size_t before;

            before = cap.write_count;
            fails += feed_checked_byte(inst, &sink, &cap, block + j);
            gap++;
            if (gap > peak) peak = gap;
            if (step < sizeof(decisions) / sizeof(decisions[0]) && j == decisions[step][0]) {
                expected = decisions[step++][1] + (i ? 2 : 0);
            }
            if (cap.write_count != expected) {
                fprintf(stderr, "mixed block %lu byte %lu\n", (unsigned long)i, (unsigned long)j);
            }
            if (cap.write_count > before) gap = 0;
            fails += expect(cap.write_count == expected && cap.trace_count == expected,
                            "mixed stream emits exactly at each deciding byte");
        }
        fails += expect_trace_matches_writes(&cap, "long mixed stream preserves each sink write");
        total += cap.write_count;
        capture_free(&cap);
    }
    fails += expect(peak == sizeof("[docs](https://x)") - 1 && total == 79870,
                    "longest gap covers exactly the link, starting after the italic word's space");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "long mixed stream finishes");
    fails += expect_trace_matches_writes(&cap, "long mixed stream EOF preserves sink writes");
    inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

/* Sentences share an open paragraph. Each space commits its word and
 * the preceding separator, even when the word ends in punctuation. */
static int test_paragraph_and_row_latency(void)
{
    static const char *const words[] = {"Time", "will", "tell.", "Yes!"};
    static const int widths[] = {10, 20, 40, 80, 120};
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.table_buffer_mode = MDF_TABLE_BUFFER_ROW;
    opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(widths) / sizeof(widths[0]) && !fails; i++) {
        mdf *inst;
        size_t j;
        size_t col;

        col = 0;
        opts.width = widths[i];
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
        for (j = 0; j < 2048 && !fails; j++) {
            const char *writes[2];
            const char *word;
            size_t n;

            n = 0;
            word = words[j % 4];
            if (col && col + 1 + strlen(word) > (size_t)opts.width) {
                writes[n++] = "\n";
                col = 0;
            } else if (col) {
                writes[n++] = " ";
                col++;
            }
            writes[n++] = word;
            col += strlen(word);
            fails += feed_bytewise(inst, &sink, &cap, word);
            fails += expect(!cap.write_count && !cap.trace_count, "paragraph word still open");
            fails += feed_checked_byte(inst, &sink, &cap, " ");
            fails += expect_write_sequence(&cap, writes, n, "space commits exactly one paragraph word");
            fails += expect_trace_matches_writes(&cap, "paragraph word matches sink trace");
            capture_free(&cap);
        }
        fails += feed_bytewise(inst, &sink, &cap, "\n\n| Head |\n| --- |\n| First |\n");
        fails += expect_output_equals(&cap, "\n\n+-------+\n| Head  |\n+-------+\n| First |\n",
                                      "first row decides table widths");
        fails += expect_trace_matches_writes(&cap, "first row matches sink trace");
        capture_free(&cap);
        for (j = 0; j < 256 && !fails; j++) {
            fails += feed_bytewise(inst, &sink, &cap, "| Later |");
            fails += expect(!cap.write_count && !cap.trace_count, "row still open");
            fails += feed_checked_byte(inst, &sink, &cap, "\n");
            fails += expect_output_equals(&cap, "| Later |\n", "row newline immediately commits just this row");
            fails += expect_trace_matches_writes(&cap, "row matches sink trace");
            capture_free(&cap);
        }
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish row stream");
        fails += expect_output_equals(&cap, "+-------+\n", "only bottom border remains at EOF");
        fails += expect_trace_matches_writes(&cap, "bottom border matches sink trace");
        capture_free(&cap);
        inst->destroy(inst);
    }
    return fails;
}

static int test_fenced_code_margins(void)
{
    static const char *const inputs[] = {
        "```\n    - abcdef/xyz\n   # abcdef/xyz\n 123. abcdef/xyz\n  2) abcdef/xyz\n```\n",
        "> ```\n> aaaaa/xyz/abcde/1234\n> ```\n",
        "> > ```\n> > aaaa/xyz\n> > ```\n",
        "> > > ```\n> > > aa/xyz\n> > > ```\n",
        "- x\n  ```\n  aaa/bb/cccccc\n  ```\n"
    };
    mdf_options opts;
    capture whole;
    capture fed;
    size_t i;
    int styled;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.osc8 = 0;
    opts.margin_left = 2;
    opts.margin_right = 1;
    for (styled = 0; styled <= 1; styled++) {
        opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        for (opts.width = 6; opts.width <= 17; opts.width++) {
            for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
                fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, inputs[i], 4096, &whole) == MDF_OK, inputs[i]);
                fails += expect(incremental_capture(&opts, inputs[i], 1, &fed) == MDF_OK, inputs[i]);
                fails += expect(whole.out_len > 0, "wrapped code reaches the sink");
                if (whole.out) fails += expect_line_margins(whole.out, opts.margin_left, opts.width - opts.margin_right, inputs[i]);
                fails += expect_capture_writes_equal(&fed, &whole, inputs[i]);
                fails += expect_trace_matches_writes(&whole, inputs[i]);
                fails += expect_trace_matches_writes(&fed, inputs[i]);
                capture_free(&whole);
                capture_free(&fed);
            }
        }
    }
    return fails;
}

static int test_stream_overlong_code(void)
{
    static const char *const writes[] = {"a", "b", "c", "d", "…", "\n", "x", "y", ".", "z", "\n", "next", "\n"};
    static const char *const inset[] = {
        "  ", "a", "b", "c", "d", "…", "\n", "  ", "x", "y", ".", "z", "\n", "  ", "abcde", "\n",
        "  ", "a", "b", "c", "…", "\n"
    };
    static const char accents[] = "\314\201\314\201\314\201\314\201\314\201\314\201\314\201\314\201";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.width = 5;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
    fails = feed_bytewise(inst, &sink, &cap, "```text\nabcd\347\225");
    fails += expect(cap.write_count == 0, "partial UTF-8 cannot decide a code overflow");
    fails += feed_checked_byte(inst, &sink, &cap, "\214");
    fails += expect_write_sequence(&cap, writes, 5, "wide rune resolves ellipsis before a delimiter or newline");
    for (i = 0; i < 65537 && !fails; i++) {
        fails += expect(mdf_feed(inst, "abcdefghijklmnop", 16, &sink) == MDF_OK &&
                        cap.write_count == 5 && cap.trace_count == 5, "elided tail consumes no decision storage");
    }
    fails += feed_bytewise(inst, &sink, &cap, "/xy.");
    fails += expect_write_sequence(&cap, writes, 9, "first complete segment after ellipsis emits at delimiter");
    fails += feed_bytewise(inst, &sink, &cap, "z\nnext\n```\n");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "long fenced line finishes");
    fails += expect_write_sequence(&cap, writes, 13, "normal code decisions resume on the next line");
    fails += expect_trace_matches_writes(&cap, "overlong code writes match trace");
    inst->destroy(inst);
    capture_free(&cap);

    /* The sixth column decides elision even if no subsequent byte adds width. */
    opts.margin_left = 2;
    for (opts.margin_right = 0; opts.margin_right <= 1; opts.margin_right++) {
        opts.width = 7 + opts.margin_right;
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += feed_bytewise(inst, &sink, &cap, "```text\nabcde");
        fails += expect(cap.write_count == 0, "five code columns still fit between margins");
        fails += feed_checked_byte(inst, &sink, &cap, "f");
        fails += expect_write_sequence(&cap, inset, 6, "overflow emits with the left margin reserved once");
        for (i = 0; i < 65537 && !fails; i++) {
            fails += expect(mdf_feed(inst, accents, sizeof(accents) - 1, &sink) == MDF_OK &&
                            cap.write_count == 6 && cap.trace_count == 6, "skip over 1 MiB of hidden combining marks");
        }
        fails += feed_bytewise(inst, &sink, &cap, "/xy.");
        fails += expect_write_sequence(&cap, inset, 11, "resume segments at the next delimiter with margins");
        fails += feed_bytewise(inst, &sink, &cap, "z\nabcde\nabc界");
        fails += expect_write_sequence(&cap, inset, 16, "exact fit after overflow stays one code emission");
        fails += feed_checked_byte(inst, &sink, &cap, "X");
        fails += expect_write_sequence(&cap, inset, 21, "wide rune cannot occupy the ellipsis column");
        fails += feed_bytewise(inst, &sink, &cap, "\n```\n");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish inset code");
        fails += expect_write_sequence(&cap, inset, 22, "inset code finishes without replay");
        fails += expect_trace_matches_writes(&cap, "inset code trace matches writes");
        inst->destroy(inst);
        capture_free(&cap);
    }
    opts.width = 9;
    opts.margin_right = 0;
    fails += expect(incremental_capture(&opts, "- item\n\n```\nabcdefgh/abcdef\n```\n", 1, &cap) == MDF_OK,
                    "fenced code after a list renders with margins");
    fails += expect_output_equals(&cap, "  - item\n\n  abcdef…\n  abcdef\n", "an outside fence reserves only the margin");
    fails += expect_trace_matches_writes(&cap, "indented code trace matches writes");
    capture_free(&cap);
    return fails;
}

static int test_syntax_retention(void)
{
    enum { limit = 1048576 };
    static const char *const open[] = {"ready [", "ready [abc](", "ready `"};
    mdf_options opts;
    capture cap;
    capture whole;
    char *source;
    size_t i;
    size_t len;
    int fails;
    mdf_sink sink;
    mdf *inst;

    source = (char *)malloc(limit + 64);
    if (!source) return 1;
    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.width = 80;
    for (i = 0; i < sizeof(open) / sizeof(open[0]); i++) {
        len = strlen(open[i]);
        memcpy(source, open[i], len);
        /* The label and destination share the budget. */
        memset(source + len, 'a', limit + 1);
        source[len + limit + 1 - (i == 1 ? 3 : 0)] = '\0';
        memset(&cap, 0, sizeof(cap));
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) {
            free(source);
            return 1;
        }
        len = strlen(source) - 1;
        source[len] = '\0';
        fails += feed_bytewise(inst, &sink, &cap, source);
        source[len] = 'a';
        fails += expect(mdf_feed(inst, source + len, 1, &sink) == MDF_ERROR_PARSE &&
                        strstr(inst->error(inst), "retention limit") != NULL,
                        "one byte beyond the syntax budget fails explicitly");
        fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, source, 4096, &whole) == MDF_ERROR_PARSE,
                        "source callbacks enforce the same syntax bound");
        fails += expect(cap.write_count == 1, "only prior decisions reach the sink");
        fails += expect_trace_matches_writes(&cap, "retention failure preserves sink and trace");
        fails += expect_trace_matches_writes(&whole, "source failure preserves sink and trace");
        fails += expect_capture_writes_equal(&cap, &whole, "retention failure is independent of fragmentation");
        capture_free(&cap);
        capture_free(&whole);
        fails += expect(mdf_reset(inst) == MDF_OK, "reset after retention failure");
        fails += feed_bytewise(inst, &sink, &cap, "next ");
        fails += expect_output_equals(&cap, "next", "new document emits immediately after failure");
        fails += expect_trace_matches_writes(&cap, "reset restores trace contract");
        inst->destroy(inst);
        capture_free(&cap);
    }
    free(source);
    return fails;
}

static int test_truncated_word_decisions(void)
{
    static const struct {
        const char *pending;
        const char *lookahead;
        const char *tail;
        size_t limit;
        const char *writes[6];
    } cases[] = {
        {"https://[::1]:8080/path", " ", "ok next", 5, {"https", " ", "ok", " ", "next", "\n"}},
        {"https://[::1](x)", " ", "ok next", 4, {"http", " ", "ok", " ", "next", "\n"}},
        {"x\302\240https://[::1](x)", " ", "ok next", 4, {"x\302\240h", " ", "ok", " ", "next", "\n"}},
        {"www.x/*_bar_*.txt", " ", "ok next", 8, {"www.x/*_", " ", "ok", " ", "next", "\n"}},
        {"www.x/*_*.txt", " ", "ok next", 8, {"www.x/*_", " ", "ok", " ", "next", "\n"}},
        {"www.a*b*c_aa_", " ", "ok next", 8, {"www.a*b*", " ", "ok", " ", "next", "\n"}},
        {"www.a*b*c_aa___", " ", "ok next", 8, {"www.a*b*", " ", "ok", " ", "next", "\n"}},
        {"www.a*bc_x*_1", " ", "ok next", 8, {"www.a*bc", " ", "ok", " ", "next", "\n"}},
        {"abcd**_ef", " ", "gh_** next", 4, {"abcd", " ", "gh", " ", "next", "\n"}},
        {"*Use\357\274\232*", "*", "*both*** go* next", 3, {"Use", " ", "go", " ", "nex", "\n"}},
        {"**Note:**", "*", "important*** go** next", 4, {"Note", " ", "go", " ", "next", "\n"}},
        {"*abcd", "[", "0][1][2]* ok next", 4, {"abcd", " ", "ok", " ", "next", "\n"}},
        {"*abcd", "<", "xyz>* ok next", 4, {"abcd", " ", "ok", " ", "next", "\n"}},
        {"*abcd", "[", "a b]* next", 4, {"abcd", " ", "b]", " ", "next", "\n"}},
        {"*abcd", "[", "x](y)*", 4, {"abcd", "x", " ", "(y)", "\n"}},
        {"*abcd", "<", "https://x>word* next", 4, {"abcd", "https://x", "word", " ", "next", "\n"}},
        {"*ab*?", " ", "xyz end", 4, {"ab?", " ", "xyz", " ", "end", "\n"}},
        {"*ab*?", "n", "ext end", 4, {"ab?", "next", " ", "end", "\n"}},
        {"**ab**?!", "n", "ext end", 4, {"ab?!", "next", " ", "end", "\n"}},
        {"*ab*,", "n", "ext end", 4, {"ab,", "next", " ", "end", "\n"}},
        {"*ab*:", "n", "ext end", 4, {"ab:", "next", " ", "end", "\n"}},
        {"a.b?", "o", "ne:two ok", 4, {"a.b?", "one:", "two", " ", "ok", "\n"}},
        {"abcdef,", "h", "i ok", 4, {"abcd", "hi", " ", "ok", "\n"}},
        {"abcdef;", "h", "i ok", 4, {"abcd", "hi", " ", "ok", "\n"}},
        {"abcdef:", "h", "i ok", 4, {"abcd", "hi", " ", "ok", "\n"}},
        {"abcdef?", "h", "i ok", 4, {"abcd", "hi", " ", "ok", "\n"}},
        {"abcdef!?", "h", "i ok", 4, {"abcd", "hi", " ", "ok", "\n"}},
        {"http://example.com", " ", "ok next", 4, {"http", " ", "ok", " ", "next", "\n"}},
        {"www.example.com?foo", " ", "ok no", 3, {"www", " ", "ok", " ", "no", "\n"}},
        {"WWW.example.com?foo", " ", "ok no", 3, {"WWW", " ", "ok", " ", "no", "\n"}},
        {"//test?foo", " ", "a b", 1, {"/", " ", "a", " ", "b", "\n"}},
        {"https://x?query", " ", "ok next", 4, {"http", " ", "ok", " ", "next", "\n"}},
        {"example.com/path?", "h", "i ok", 4, {"exam", "hi", " ", "ok", "\n"}},
        {"abcdef\\,hi", " ", "ok next", 4, {"abcd", " ", "ok", " ", "next", "\n"}}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    size_t count;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += expect(mdf_set_word_buffer(inst, cases[i].limit, 1) == MDF_OK, "disable spooling");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].pending);
        fails += expect(!cap.write_count && !cap.trace_count, "overflow alone cannot emit a word");
        fails += feed_checked_byte(inst, &sink, &cap, cases[i].lookahead);
        fails += expect_write_sequence(&cap, cases[i].writes, 1, cases[i].pending);
        fails += expect_trace_matches_writes(&cap, "first byte resolving overflow emits the prefix");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].tail);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish truncated word");
        count = cases[i].writes[5] ? 6 : 5;
        fails += expect_write_sequence(&cap, cases[i].writes, count, cases[i].pending);
        fails += expect_trace_matches_writes(&cap, "later words have independent budgets");
        inst->destroy(inst);
        capture_free(&cap);
    }
    {
        static const char *const writes[] = {"abc", " ", "end", "\n"};

        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += expect(mdf_set_word_buffer(inst, 3, 1) == MDF_OK, "set three-byte word limit");
        fails += feed_bytewise(inst, &sink, &cap, "abc*de*f");
        fails += expect_write_sequence(&cap, writes, 1, "attached style emitted the retained prefix");
        fails += expect(mdf_set_word_buffer(inst, 3, 1) == MDF_ERROR_INVALID,
                        "already emitted bytes still count until the word ends");
        fails += feed_bytewise(inst, &sink, &cap, "zz ");
        fails += expect_write_sequence(&cap, writes, 1, "no additional output from the truncated tail");
        fails += expect(inst->set_word_buffer(inst, 4, 0) == MDF_OK, "space releases the word budget");
        fails += feed_bytewise(inst, &sink, &cap, "end ");
        fails += expect_write_sequence(&cap, writes, 3, "new word emits at the next space");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish after reconfiguration");
        fails += expect_write_sequence(&cap, writes, 4, "reconfiguration preserves the separator");
        fails += expect_trace_matches_writes(&cap, "reconfiguration preserves sink and trace");
        inst->destroy(inst);
        capture_free(&cap);
    }
    {
        static const char *const words[] = {"é", "界", "😀"};
        static const char *const writes[] = {" ", "after", "\n"};
        size_t limit;

        for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
            for (limit = 1; limit < strlen(words[i]); limit++) {
                memset(&cap, 0, sizeof(cap));
                if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
                fails += expect(inst->set_word_buffer(inst, limit, 1) == MDF_OK, "limit below first rune");
                fails += feed_bytewise(inst, &sink, &cap, words[i]);
                fails += feed_bytewise(inst, &sink, &cap, "abc");
                fails += expect(mdf_set_word_buffer(inst, 10, 1) == MDF_ERROR_INVALID,
                                "fully discarded word still prevents reconfiguration");
                fails += feed_bytewise(inst, &sink, &cap, "more ");
                fails += expect(!cap.write_count && !cap.trace_count, "discarded suffix stays discarded");
                fails += expect(mdf_set_word_buffer(inst, 10, 1) == MDF_OK,
                                "real separator releases an empty retained prefix");
                fails += feed_bytewise(inst, &sink, &cap, "after ");
                fails += expect_write_sequence(&cap, writes, 2, "next word uses the new configuration");
                fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish after discarded word");
                fails += expect_write_sequence(&cap, writes, 3, "discarded prefix preserves source separator");
                fails += expect_trace_matches_writes(&cap, "discarded word sink and trace agree");
                inst->destroy(inst);
                capture_free(&cap);
            }
        }
    }
    return fails;
}

static int test_spooled_url_wrapping(void)
{
    static const struct {
        const char *input;
        int width, right;
        const char *prefix, *at_space, *finished;
    } cases[] = {
        /* Seven-byte reads put the scheme's two slashes in separate cache windows. */
        {"- https://x/aabc", 9, 1, "-", "- https:\n  //x/\n  aabc", "- https:\n  //x/\n  aabc\n  end\n"},
        /* A hard break cannot turn a path component into a new address. */
        {"# /var/log//application/logs", 10, 0, "# ", "# /var/log\n  //applic\n  ation/lo\n  gs",
         "# /var/log\n  //applic\n  ation/lo\n  gs end\n"},
        {"# /var/logwww.example.org", 10, 0, "# ", "# /var/log\n  www.exam\n  ple.org",
         "# /var/log\n  www.exam\n  ple.org\n  end\n"},
        {"# //application/logs", 10, 0, "# ", "# //application/logs", "# //application/logs\n  end\n"}
    };
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    mdf *inst;
    size_t i, limit;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        opts.width = cases[i].width;
        opts.margin_right = cases[i].right;
        for (limit = 0; limit <= 9; limit++) {
            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
            fails += expect(mdf_set_word_buffer(inst, limit, 0) == MDF_OK, "configure URL cache");
            fails += feed_bytewise(inst, &sink, &cap, cases[i].input);
            fails += expect_output_equals(&cap, cases[i].prefix, cases[i].input);
            fails += feed_checked_byte(inst, &sink, &cap, " ");
            fails += expect_output_equals(&cap, cases[i].at_space, cases[i].input);
            fails += expect_trace_matches_writes(&cap, "URL chunks match traces at the decision");
            fails += feed_bytewise(inst, &sink, &cap, "end");
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish spooled URL");
            fails += expect_output_equals(&cap, cases[i].finished, cases[i].input);
            fails += expect_trace_matches_writes(&cap, "spooled URL preserves sink and trace");
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_one_column_continuations(void)
{
    static const char *const quote[] = {
        ">", "\n", "> ", "界\314\201\314\210", "\n", "> ", "界\314\201", "\n"
    };
    /* Four-byte file reads split these marks from the base, but must
     * never insert a newline or another quote prefix between them. */
    static const char *const file_quote[] = {
        ">", "\n", "> ", "界", "\314\201\314\210", "\n", "> ", "界", "\314\201", "\n"
    };
    static const char *const writes[] = {
        "  ", "#", " ", "\n",
        "  ", "  ", "中", "\n", "  ", "  ", "文", "\n",
        "  ", "  ", "中", "\n", "  ", "  ", "文", "\n",
        "  ", "  ", "中", "\n", "  ", "  ", "文", "\n",
        "  ", "  ", "中", "\n", "  ", "  ", "文", "\n"
    };
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    mdf *inst;
    int spooled;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (spooled = 0; spooled <= 1; spooled++) {
        const char *const *expected;
        size_t count;

        opts.width = 5;
        opts.margin_left = 2;
        opts.margin_right = 0;
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        if (spooled) fails += expect(mdf_set_word_buffer(inst, 5, 0) == MDF_OK, "split across file reads");
        fails += feed_bytewise(inst, &sink, &cap, "# 中文中文中文中文");
        fails += expect_write_sequence(&cap, writes, 3, "only the heading marker is decided");
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        fails += expect_write_sequence(&cap, writes, 35, "each wide character advances one line");
        fails += expect_trace_matches_writes(&cap, "wide word emits at the space");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "wide heading finishes");
        fails += expect_write_sequence(&cap, writes, 36, "only the final newline remains");
        fails += expect_trace_matches_writes(&cap, "wide continuation traces match whole UTF-8 writes");
        inst->destroy(inst);
        capture_free(&cap);

        expected = spooled ? file_quote : quote;
        count = spooled ? 10 : 8;
        opts.width = 4;
        opts.margin_left = 0;
        opts.margin_right = 1;
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        if (spooled) fails += expect(mdf_set_word_buffer(inst, 4, 0) == MDF_OK, "split inside combining mark");
        fails += feed_bytewise(inst, &sink, &cap, "> 界\314\201\314\210界\314\201");
        fails += expect_write_sequence(&cap, quote, 1, "only the quote marker is decided");
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        fails += expect_write_sequence(&cap, expected, count - 1, "oversized bases keep their combining marks");
        fails += expect_trace_matches_writes(&cap, "quote decisions at the space");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "narrow quote finishes");
        fails += expect_write_sequence(&cap, expected, count, "one continuation per marked character");
        fails += expect_trace_matches_writes(&cap, "marked characters match their sink writes");
        inst->destroy(inst);
        capture_free(&cap);
    }
    fails += expect(incremental_capture(&opts, "> *界\314\201\314\210界\314\201*", 1, &cap) == MDF_OK,
                    "narrow emphasis renders");
    fails += expect_write_sequence(&cap, quote, 8, "emphasis uses the same marked character boundaries");
    fails += expect_trace_matches_writes(&cap, "narrow emphasis trace matches writes");
    capture_free(&cap);
    fails += expect(incremental_capture(&opts, "> [界\314\201界](hi)", 1, &cap) == MDF_OK,
                    "narrow link label renders");
    fails += expect_contains(cap.out, "> 界\314\201\n> 界", "link label keeps its accent");
    fails += expect_trace_matches_writes(&cap, "narrow link trace matches writes");
    capture_free(&cap);
    return fails;
}

/* A repeated prefix must never turn a short document into unlimited
 * output. Even one glyph per line fits this budget with room for style
 * resets, OSC8 links, margins and nested quote markers on every line.
 * The separate CTest timeout also catches loops that stop writing. */
static int check_wrap_progress(mdf_options *opts, const char *input, const char *payload)
{
    capture whole;
    capture fed;
    size_t limit;
    size_t i;
    size_t n;
    char *plain;
    int failed;

    limit = 16 * strlen(input);
    failed = render_capture_limited(MDF_FORMAT_ANSI, opts, input, strlen(input), limit, &whole) != MDF_OK;
    failed |= incremental_capture_limited(MDF_FORMAT_ANSI, opts, input, 1, limit, &fed) != MDF_OK;
    if (!failed) {
        failed |= expect_trace_matches_writes(&whole, "whole wrap trace");
        failed |= expect_trace_matches_writes(&fed, "bytewise wrap trace");
        failed |= expect_capture_writes_equal(&fed, &whole, "wrap decisions across feeds");
        /* Remove only layout bytes. A loop guard that silently drops
         * the word or the rest of the document must also fail. */
        plain = whole.out ? strip_ansi(whole.out) : NULL;
        n = 0;
        if (plain) {
            /* A repeated quote prefix followed by an empty content
             * column means a continuation wrapped without consuming
             * input. Check rows before removing the layout bytes. */
            if (strstr(plain, "> \n")) failed = 1;
            for (i = 0; plain[i]; i++)
                if (plain[i] != '>' && plain[i] != ' ' && plain[i] != '\n') plain[n++] = plain[i];
            plain[n] = '\0';
        }
        /* Inline code and autolinks may elide their labels at narrow widths. */
        failed |= !plain || n < 3 || strcmp(plain + n - 3, "END") != 0;
        if (plain && !strstr(plain, payload ? payload : "hello"))
            failed |= payload != NULL || strstr(plain, "…") == NULL;
        free(plain);
    }
    if (failed)
        fprintf(stderr, "wrap progress: w=%d margins=%d/%d ansi=%d osc8=%d writes=%lu/%lu limit=%lu input=%s\n",
                opts->width, opts->margin_left, opts->margin_right, opts->ansi_mode, opts->osc8,
                (unsigned long)whole.write_count, (unsigned long)fed.write_count, (unsigned long)limit, input);
    capture_free(&whole);
    capture_free(&fed);
    return failed;
}

/* A blank line ends the previous item's hard-break bookkeeping. The next
 * task must keep the same separator, code and layout as the first one. */
static int check_repeated_task(mdf_options *opts, const char *task)
{
    char input[96];
    capture single;
    capture whole;
    capture fed;
    size_t len;
    size_t limit;
    int failed;

    if (2 * strlen(task) + sizeof("\n\n") > sizeof(input)) return expect(0, "task pair fits");
    sprintf(input, "%s\n\n%s", task, task);
    limit = 16 * strlen(input);
    failed = render_capture_limited(MDF_FORMAT_ANSI, opts, task, strlen(task), limit, &single) != MDF_OK;
    failed |= render_capture_limited(MDF_FORMAT_ANSI, opts, input, strlen(input), limit, &whole) != MDF_OK;
    failed |= incremental_capture_limited(MDF_FORMAT_ANSI, opts, input, 1, limit, &fed) != MDF_OK;
    if (!failed) {
        failed |= expect_trace_matches_writes(&whole, input);
        failed |= expect_trace_matches_writes(&fed, input);
        failed |= expect_capture_writes_equal(&fed, &whole, input);
        len = single.out ? strlen(single.out) : 0;
        failed |= !len || !whole.out || strlen(whole.out) != 2 * len + 1 ||
                  memcmp(whole.out, single.out, len) || whole.out[len] != '\n' ||
                  strcmp(whole.out + len + 1, single.out);
    }
    if (failed)
        fprintf(stderr, "repeated task: w=%d margins=%d/%d ansi=%d task=%s\nsingle=%s\npair=%s\n",
                opts->width, opts->margin_left, opts->margin_right, opts->ansi_mode, task,
                single.out ? single.out : "", whole.out ? whole.out : "");
    capture_free(&single);
    capture_free(&whole);
    capture_free(&fed);
    return failed;
}

/* Rendering each side of the interruption separately must give the same
 * bytes as streaming them together, including quote prefixes and resets. */
static int check_heading_after_quote(mdf_options *opts, const char *quote, int level)
{
    capture quoted;
    capture standalone;
    capture whole;
    capture fed;
    char input[64];
    const char *heading;
    size_t limit;
    size_t len;
    int failed;

    if (strlen(quote) + sizeof("\n###### Heading\nBody") > sizeof(input))
        return expect(0, "heading interruption fixture fits");
    sprintf(input, "%s\n%.*s Heading\nBody", quote, level, "######");
    heading = strchr(input, '\n') + 1;
    limit = 16 * strlen(input);
    failed = render_capture_limited(MDF_FORMAT_ANSI, opts, quote, strlen(quote), limit, &quoted) != MDF_OK;
    failed |= render_capture_limited(MDF_FORMAT_ANSI, opts, heading, strlen(heading), limit, &standalone) != MDF_OK;
    failed |= render_capture_limited(MDF_FORMAT_ANSI, opts, input, strlen(input), limit, &whole) != MDF_OK;
    failed |= incremental_capture_limited(MDF_FORMAT_ANSI, opts, input, 1, limit, &fed) != MDF_OK;
    if (!failed) {
        failed |= expect_trace_matches_writes(&whole, input);
        failed |= expect_trace_matches_writes(&fed, input);
        failed |= expect_capture_writes_equal(&fed, &whole, input);
        len = standalone.out ? strlen(standalone.out) : 0;
        failed |= !len || !whole.out || !quoted.out || !*quoted.out ||
                  strlen(whole.out) != strlen(quoted.out) + len ||
                  memcmp(whole.out, quoted.out, strlen(quoted.out)) != 0 ||
                  whole.out[strlen(whole.out) - len - 1] != '\n' ||
                  strcmp(whole.out + strlen(whole.out) - len, standalone.out) != 0;
    }
    if (failed)
        fprintf(stderr, "heading after quote: w=%d margins=%d/%d ansi=%d input=%s\nexpected %s%sactual %s\n",
                opts->width, opts->margin_left, opts->margin_right, opts->ansi_mode, input,
                quoted.out ? quoted.out : "", standalone.out ? standalone.out : "", whole.out ? whole.out : "");
    capture_free(&quoted);
    capture_free(&standalone);
    capture_free(&whole);
    capture_free(&fed);
    return failed;
}

static int test_wrap_progress(void)
{
    static const char *const quotes[] = {
        "> q", "> > q", "> foo *bar", "> > foo **bar", "> foo _bar baz", "> foo a*bar", "> *bar",
        "> foo *", "> foo *bar\\", "> foo **bar _deep", "> foo *https://x"
    };
    static const char *const prefixes[] = {
        "", "> ", "> > ", "> a\n> > ", "> > > ", "- ", "100. ", "- [x] ", "> - ", "##### ", "> ### "
    };
    static const struct { const char *markdown; const char *payload; } words[] = {
        {"[https://a.com](x)", "https://a.com"},
        {"[https://界́.com](x)", "https://界́.com"},
        {"https://a.com", "https://a.com"},
        {"*https://abc*。 next", "https://abc。next"},
        {"[hello](x)", "hello"}, {"[**hello** there](x)", "hellothere"},
        {"([hello](a))", "(hello"}, {"([a界́bc](a))", "(a界́bc"},
        {"*hello*", "hello"}, {"**a界́b**", "a界́b"}, {"one!two", "one!two"},
        {"abc", "abc"}, {"[abc](x)", "abc"}, {"a界c", "a界c"},
        {"**_foo__bar__baz_** next", "foo__bar__baznext"},
        {"**_foo___bar_** next", "foo___barnext"},
        {"__see _foo____β___ next", "seefoo____βnext"},
        {"__*src/*.c*__ next", "src/*.cnext"}, {"__*2*3=6*__ next", "2*3=6next"},
        {"**see _foo__bar__baz_ more** next", "seefoo__bar__bazmorenext"},
        {"*see _foo__bar__baz_ more* next", "seefoo__bar__bazmorenext"},
        {"__see _foo__bar__baz___ next", "seefoo__bar__baznext"},
        {"*a **b _foo__bar__baz_** c* end", "abfoo__bar__bazcend"},
        {"_foo__bar__baz_ next", "foo__bar__baznext"},
        {"_see x1__y2__z_ next", "seex1__y2__znext"},
        {"__See *foo_bar* now__", "Seefoo_barnow"},
        {"“**_abc_ end**” tail", "“abcend”tail"},
        {"«__*abc def* end__» tail", "«abcdefend»tail"},
        {"__See *foo__bar* now__", "Seefoo__barnow"},
        {"__See *foo____bar__* now__", "Seefoo____bar__now"},
        {"__See *unclosed__ after", "See*unclosedafter"},
        {"**Use _** here", "Use_here"}, {"__Use *__ here", "Use*here"},
        {"*Use _* here", "Use_here"}, {"***Use _*** here", "Use_here"},
        {"**Use __**. Next", "Use__.Next"}, {"**Use _**” next", "Use_”next"},
        {"**Use _**wow**_ end** now", "Usewowendnow"},
        {"**Note:****bold** end", "Note:boldend"},
        {"*first:****second*** next", "first:secondnext"},
        {"*a first:****second*** next", "afirst:secondnext"},
        {"__Note:__important__, please__", "Note:important,please"},
        {"**Cost:**€10.00", "Cost:€10.00"},
        {"*Done!*🎉 next", "Done!🎉next"},
        {"__Sum:__∑ next", "Sum:∑next"},
        {"_Mark:_´ next", "Mark:´next"},
        {"*see `x`**bold** and more* next", "seexboldandmorenext"},
        {"*foo _`x` baz* next", "fooxbaznext"},
        {"*foo _`x` baz_ end* next", "fooxbazendnext"},
        {"**Use the ` character** then continue", "Usethe`characterthencontinue"},
        {"*Use ``incomplete` ticks* end", "Use``incomplete`ticksend"},
        {"__See *foo_β* now__ end", "Seefoo_βnowend"},
        {"__See *β_中* now__ end", "Seeβ_中nowend"},
        {"**f**(_ name: Int) after", "f(_name:Int)after"},
        {"**f**(* args) after", "f(*args)after"},
        {"**f**(_β_) after", "f(β)after"},
        {"_foo _bar*baz* end", "foobarbazend"},
        {"_foo __bar*baz* end", "foobarbazend"},
        {"**Use _see (**this**) now_ end** ok", "Usesee(this)nowendok"},
        {"**Use _see （**this**） now_ end** ok", "Usesee（this）nowendok"},
        {"__Use *see {__this__} now* end__ ok", "Usesee{this}nowendok"},
        {"__See：__重要__, please__ end", "See：重要,pleaseend"},
        {"__See Note：____bold__ end", "SeeNote：boldend"},
        {"**Note:***both*** text** end", "Note:bothtextend"},
        {"**See (**Note:** read this) carefully** now", "See(Note:readthis)carefullynow"},
        {"__See {__Note:__ read} now__ end", "See{Note:read}nowend"},
        {"**See （**Note:** read） now** end", "See（Note:read）nowend"},
        {"**Use _**“wow”**_ end** now", "Use“wow”endnow"},
        {"*a **b _** c* end", "ab_cend"},
        {"_See **foo_bar_baz** now_", "Seefoo_bar_baznow"},
        {"Required:* this field", "Required:*thisfield"},
        {"Required;__ this field", "Required;__thisfield"},
        {"Required,**now** please", "Required,nowplease"},
        {"`hello`", NULL}, {"<https://hello.com>", NULL}, {"plain text", "plaintext"},
        {"***Use:**\"yes\"** now*** end", "Use:\"yes\"nowend"},
        {"***Use:**'yes'** now*** end", "Use:'yes'nowend"},
        {"***Use:**“yes”** now*** end", "Use:“yes”nowend"},
        {"***Use:*«yes»* now*** end", "Use:«yes»nowend"},
        {"***例：**「はい」** 次*** end", "例：「はい」次end"},
        {"***Use:**（yes）** now*** end", "Use:（yes）nowend"},
        {"***Use:**(yes)** now*** end", "Use:(yes)nowend"},
        {"***Price:**€10** today*** end", "Price:€10todayend"},
        {"***価格：**￥500** です*** end", "価格：￥500ですend"},
        {"***see (**$10**) last*** end", "see($10)lastend"},
        {"***see (*$10*) last*** end", "see($10)lastend"},
        {"***see （**$10**） last*** end", "see（$10）lastend"},
        {"___see {__#42__} last___ end", "see{#42}lastend"},
        {"***abc**(def)* rest", "abc(def)rest"},
        {"***abc*(def)** rest", "abc(def)rest"},
        {"***abc**（def）* rest", "abc（def）rest"},
        {"***See (note:**), then here* end", "See(note:),thenhereend"},
        {"***例（注：**）次* end", "例（注：）次end"},
        {"***Wait!**” b* next", "Wait!”bnext"},
        {"*2 * 3 = 6* rest", "2*3=6rest"},
        {"*a **b\302\240***c*** d** e* f", "ab\302\240cdef"},
        {"_a __b\342\200\257___界___ d__ e_ f", "ab\342\200\257界def"},
        {"*a **2 *\302\2403** e* f", "a2*\302\2403ef"},
        {"*a **2\302\240*\302\2403** e* f", "a2\302\240*\302\2403ef"},
        {"_a __2 _\343\200\2003__ e_ f", "a2_\343\200\2003ef"},
        {"_a _ b_ rest", "a_brest"},
        {"*one two ** three* rest", "onetwo**threerest"},
        {"***2 * 3 = 6***", "2*3=6"},
        {"**Check narrow wrapping:** The terminal output must preserve every word across quoted, list, and heading "
         "prefixes, with or without color.",
         "Checknarrowwrapping:Theterminaloutputmustpreserveeverywordacrossquoted,list,andheadingprefixes,withorwithoutcolor."}
    };
    static const int margins[][2] = {{0, 1}, {1, 1}, {2, 1}, {0, 0}};
    static const int columns[] = {3, 4, 5, 6, 7, 8, 9, 12, 20, 40, 80, 100, 120};
    mdf_options opts;
    char input[160];
    size_t p;
    size_t w;
    size_t m;
    size_t c;
    int mode;

    mdf_options_init(&opts);
    for (m = 0; m < sizeof(margins) / sizeof(margins[0]); m++) {
        opts.margin_left = margins[m][0];
        opts.margin_right = margins[m][1];
        for (c = 0; c < sizeof(columns) / sizeof(columns[0]); c++) {
            opts.width = columns[c] + opts.margin_left + opts.margin_right;
            for (mode = 0; mode < 3; mode++) {
                int level;

                opts.ansi_mode = mode ? MDF_ANSI_ON : MDF_ANSI_OFF;
                opts.osc8 = mode == 2;
                if (check_wrap_progress(&opts, "9. a\n1. b\n   1. c\n1. END", "9.a10.b1.c11.END") ||
                    check_wrap_progress(&opts, "999999999. a\n1. END", "999999999.a1000000000.END") ||
                    check_wrap_progress(&opts, "> - abc  \n>   def\n- END", "-abcdef-END") ||
                    check_wrap_progress(&opts, "> *hi  \n> **see** next* END", "hiseenextEND")) return 1;
                if (check_repeated_task(&opts, "- [x] `abc`") ||
                    check_repeated_task(&opts, "- [x] `abc`.") ||
                    check_repeated_task(&opts, "- [ ] `界a`") ||
                    check_repeated_task(&opts, "- [X] abc")) return 1;
                /* At five or six columns the marker fits, but its hanging
                 * indent must be omitted. Both code spans then fit intact. */
                if ((columns[c] == 5 || columns[c] == 6) &&
                    check_wrap_progress(&opts, "- [x] `abc`\n\n- [x] `abc`.\n\nEND",
                                        "-[x]abc-[x]abc.END")) return 1;
                for (level = 1; level <= 6; level++)
                    for (p = 0; p < sizeof(quotes) / sizeof(quotes[0]); p++)
                        if (check_heading_after_quote(&opts, quotes[p], level)) return 1;
                /* The same nine usable columns must fit both path segments
                 * regardless of how many margin columns surround them. */
                if (columns[c] >= 9 &&
                    (check_wrap_progress(&opts, "**Use ``a```b`` here**\n\nEND", "Usea```bhereEND") ||
                     check_wrap_progress(&opts, "*Use `a``b` here*\n\nEND", "Usea``bhereEND") ||
                     check_wrap_progress(&opts, "- `(abc)/foo/bar`\n\nEND", "-(abc)/foo/barEND") ||
                     check_wrap_progress(&opts, "- `[abc]/foo/bar`\n\nEND", "-[abc]/foo/barEND") ||
                     check_wrap_progress(&opts, "- `{abc}/foo/bar`\n\nEND", "-{abc}/foo/barEND"))) return 1;
                if (check_wrap_progress(&opts, "**Use _**[docs](url) next\n\nEND",
                                        opts.osc8 ? "Use_docsnextEND" : "Use_docs(url)nextEND") ||
                    check_wrap_progress(&opts, "*see (**[link](url)**) now*.\n\nEND",
                                        opts.osc8 ? "see(link)now.END" : "see(link(url))now.END") ||
                    check_wrap_progress(&opts, "**foo**([link](https://a.com) and more)\n\nEND",
                                        opts.osc8 ? "foo(linkandmore)END" : "foo(link(https://a.com)andmore)END") ||
                    check_wrap_progress(&opts, "**See (**`x`**) now**\n\nEND", "See(x)nowEND") ||
                    check_wrap_progress(&opts, "*see [link](url) now*.\n\nEND",
                                        opts.osc8 ? "seelinknow.END" : "seelink(url)now.END")) return 1;
                for (p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); p++) {
                    for (w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
                        size_t prefix_len = strlen(prefixes[p]);
                        size_t word_len = strlen(words[w].markdown);

                        if (prefix_len + word_len + sizeof("\n\nEND") > sizeof(input))
                            return expect(0, "wrap progress fixture fits");
                        memcpy(input, prefixes[p], prefix_len);
                        memcpy(input + prefix_len, words[w].markdown, word_len);
                        memcpy(input + prefix_len + word_len, "\n\nEND", sizeof("\n\nEND"));
                        if (check_wrap_progress(&opts, input, words[w].payload)) return 1;
                    }
                }
            }
        }
    }
    return 0;
}

static int test_combining_boundaries(void)
{
    static const char *const marks[] = {"\314\201", "\342\203\220", "\314\201\314\210\342\203\220"};
    static const char *const styles[] = {"*", "**", "***"};
    mdf_options opts;
    char input[96];
    char expected[96];
    size_t i;
    size_t j;
    int styled;
    int width;

    mdf_options_init(&opts);
    opts.osc8 = 0;
    for (styled = 0; styled <= 1; styled++) {
        opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        for (width = 4; width <= 6; width++) {
            opts.width = width;
            for (i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
                sprintf(input, "ab!%sdef", marks[i]);
                sprintf(expected, "ab!%s%sdef\n", marks[i], width < 6 ? "\n" : "");
                if (check_line_boundary(&opts, input, expected)) return 1;
                for (j = 0; j < sizeof(styles) / sizeof(styles[0]); j++) {
                    sprintf(input, "abc%s%sdef%s", styles[j], marks[i], styles[j]);
                    sprintf(expected, "abc%s%sdef\n", marks[i], width < 6 ? "\n" : "");
                    if (check_line_boundary(&opts, input, expected)) return 1;
                    sprintf(input, "abc%s%sdef gh%s", styles[j], marks[i], styles[j]);
                    sprintf(expected, "abc%s%sdef\ngh\n", marks[i], width < 6 ? "\n" : "");
                    if (check_line_boundary(&opts, input, expected)) return 1;
                }
            }
        }
    }
    return 0;
}

static int test_punctuation_display_columns(void)
{
    static const struct {
        const char *before;
        const char *after;
        int left;
        int right;
        size_t initial;
        size_t resolved;
        size_t count;
        const char *writes[21];
    } cases[] = {
        {"A x?", "abcdefghi ", 2, 0, 2, 4, 20,
         {"  ", "A", " ", "x?", "\n", "  ", "a", "b", "c", "d", "e", "f", "g", "h",
          "\n", "  ", "i", " ", "end", "\n"}},
        {"Hello 文!", "abcdefghijk ", 0, 2, 1, 3, 19,
         {"Hello", "\n", "文!", "\n", "a", "b", "c", "d", "e", "f", "g", "h",
          "\n", "i", "j", "k", " ", "end", "\n"}},
        {"Hello e\314\201!", "abc ", 0, 2, 1, 3, 8,
         {"Hello", " ", "e\314\201!", "\n", "abc", " ", "end", "\n"}},
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.width = 10;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        opts.margin_left = cases[i].left;
        opts.margin_right = cases[i].right;
        for (j = 0; j < 2; j++) {
            const char *p;

            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
            if (j) fails += expect(mdf_set_word_buffer(inst, 5, 0) == MDF_OK, "force long suffixes to file");
            fails += feed_bytewise(inst, &sink, &cap, cases[i].before);
            fails += expect_write_sequence(&cap, cases[i].writes, cases[i].initial, "punctuation awaits lookahead");
            for (p = cases[i].after; *p; p++) {
                fails += feed_checked_byte(inst, &sink, &cap, p);
                if (*p != ' ') {
                    fails += expect(cap.write_count == cases[i].resolved, "first suffix byte resolves punctuation");
                }
            }
            fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count - 3, "space resolves the suffix");
            fails += feed_bytewise(inst, &sink, &cap, "end");
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "display width stream finishes");
            fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count, "display columns govern layout");
            fails += expect_trace_matches_writes(&cap, "display width decisions match actual writes");
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_punctuation_and_attached_wrapping(void)
{
    static const struct {
        const char *markdown;
        int width;
        size_t count;
        const char *writes[17];
    } cases[] = {
        {"What?_ Next sentence.", 80, 6, {"What?_", " ", "Next", " ", "sentence.", "\n"}},
        {"What!__ Next", 80, 4, {"What!__", " ", "Next", "\n"}},
        {"What?* Next", 80, 4, {"What?*", " ", "Next", "\n"}},
        {"*Use:**bold** here*", 80, 6,
         {"\033[3m\033[34mUse:", "\033[0m\033[1m\033[3m\033[1;35mbold",
          "\033[0m\033[3m\033[34m ", "here", "\033[0m", "\n"}},
        {"*Use:***both*** now*", 80, 6,
         {"\033[3m\033[34mUse:", "\033[0m\033[1m\033[3m\033[1;35mboth",
          "\033[0m\033[3m\033[34m ", "now", "\033[0m", "\n"}},
        {"**Note:***important*** text**", 80, 6,
         {"\033[1m\033[1;37mNote:", "\033[0m\033[1m\033[3m\033[1;35mimportant",
          "\033[0m\033[1m\033[1;37m ", "text", "\033[0m", "\n"}},
        {"**Note:** more", 80, 4, {"\033[1m\033[1;37mNote:", "\033[0m ", "more", "\n"}},
        {"**Note:****bold** end", 80, 5,
         {"\033[1m\033[1;37mNote:", "\033[0m\033[1m\033[1;37mbold", "\033[0m ", "end", "\n"}},
        {"*first:****second*** next", 80, 5,
         {"\033[3m\033[34mfirst:", "\033[0m\033[1m\033[3m\033[1;35msecond", "\033[0m ", "next", "\n"}},
        {"**See (**`[a](link)`**) now** end", 80, 10,
         {"\033[1m\033[1;37mSee", " ", "(", "\033[0m\033[35m[a](link)",
          "\033[0m\033[1m\033[1;37m)", " ", "now", "\033[0m ", "end", "\n"}},
        {"__Note:__important__, please__", 80, 7,
         {"\033[1m\033[1;37mNote:", "\033[0mimportant", "\033[1m\033[1;37m,", " ", "please", "\033[0m", "\n"}},
        {"**See (**Note:** read this) carefully** now", 80, 13,
         {"\033[1m\033[1;37mSee", " ", "(", "\033[0mNote:", "\033[1m\033[1;37m ", "read",
          " ", "this)", " ", "carefully", "\033[0m ", "now", "\n"}},
        {"**Note:**", 80, 3, {"\033[1m\033[1;37mNote:", "\033[0m", "\n"}},
        {"**Note:**!", 80, 2, {"\033[1m\033[1;37mNote:\033[0m!", "\n"}},
        {"See _word__. Plain after.", 80, 9,
         {"See", " ", "\033[3m\033[34mword", "\033[0m_.", " ", "Plain", " ", "after.", "\n"}},
        {"See *word**! Plain", 80, 7,
         {"See", " ", "\033[3m\033[34mword", "\033[0m*!", " ", "Plain", "\n"}},
        {"See _word__\" Plain", 80, 7,
         {"See", " ", "\033[3m\033[34mword", "\033[0m_\"", " ", "Plain", "\n"}},
        {"See _word__” Plain", 80, 7,
         {"See", " ", "\033[3m\033[34mword", "\033[0m_”", " ", "Plain", "\n"}},
        {"See _word__\302\240Plain", 80, 5,
         {"See", " ", "\033[3m\033[34mword", "\033[0m_\302\240Plain", "\n"}},
        {"See _word__\343\200\200Plain", 80, 5,
         {"See", " ", "\033[3m\033[34mword", "\033[0m_\343\200\200Plain", "\n"}},
        {"See *word**\360\220\204\200 Plain", 80, 7,
         {"See", " ", "\033[3m\033[34mword", "\033[0m*\360\220\204\200", " ", "Plain", "\n"}},
        {"See _word__界__ hi_ end", 80, 9,
         {"See", " ", "\033[3m\033[34mword", "\033[0m\033[1m\033[3m\033[1;35m界",
          "\033[0m\033[3m\033[34m ", "hi", "\033[0m ", "end", "\n"}},
        {"See *Use:**(bold)** now*", 80, 8,
         {"See", " ", "\033[3m\033[34mUse:", "\033[0m\033[1m\033[3m\033[1;35m(bold)",
          "\033[0m\033[3m\033[34m ", "now", "\033[0m", "\n"}},
        {"**[call](url)**s.", 80, 5,
         {"\033[0m\033[1m\033[1;37m\033[4m\033[1;34mcall", "\033[0m ", "(\033[90murl\033[0m)", "\033[0ms.", "\n"}},
        {"**one***two*", 80, 4, {"\033[1m\033[1;37mone", "\033[0m\033[3m\033[34mtwo", "\033[0m", "\n"}},
        {"*See Use:***both*** now*", 80, 8,
         {"\033[3m\033[34mSee", " ", "Use:", "\033[0m\033[1m\033[3m\033[1;35mboth",
          "\033[0m\033[3m\033[34m ", "now", "\033[0m", "\n"}},
        {"*Use\357\274\232***both*** now*", 80, 6,
         {"\033[3m\033[34mUse\357\274\232", "\033[0m\033[1m\033[3m\033[1;35mboth",
          "\033[0m\033[3m\033[34m ", "now", "\033[0m", "\n"}},
        {"*See hello!** next", 80, 6,
         {"\033[3m\033[34mSee", " ", "hello!", "\033[0m ", "next", "\n"}},
        {"***2 * 3 = 6***", 80, 11,
         {"\033[1m\033[3m\033[1;35m2", " ", "*", " ", "3", " ", "=", " ", "6", "\033[0m", "\n"}},
        {"*a **b\302\240***c*** d** e* f", 80, 11,
         {"\033[3m\033[34ma", " ", "\033[0m\033[1m\033[3m\033[1;35mb\302\240",
          "\033[0m\033[1m\033[3m\033[1;35mc", "\033[0m\033[1m\033[3m\033[1;35m ", "d",
          "\033[0m\033[3m\033[34m ", "e", "\033[0m ", "f", "\n"}},
        {"*a **2 *\302\2403** e* f", 80, 10,
         {"\033[3m\033[34ma", " ", "\033[0m\033[1m\033[3m\033[1;35m2", " ", "*\302\2403",
          "\033[0m\033[3m\033[34m ", "e", "\033[0m ", "f", "\n"}},
        {"***2 ** 3***", 80, 7,
         {"\033[1m\033[3m\033[1;35m2", " ", "**", " ", "3", "\033[0m", "\n"}},
        {"***2 *", 80, 5, {"\033[1m\033[3m\033[1;35m2", " ", "*", "\033[0m", "\n"}},
        {"***A* b**", 80, 5,
         {"\033[1m\033[3m\033[1;35mA", "\033[0m\033[1m\033[1;37m ", "b", "\033[0m", "\n"}},
        {"*Use**bold** here*", 80, 6,
         {"\033[3m\033[34mUse", "\033[0m\033[1m\033[3m\033[1;35mbold",
          "\033[0m\033[3m\033[34m ", "here", "\033[0m", "\n"}},
        {"*one***two** end", 80, 5,
         {"\033[3m\033[34mone", "\033[0m\033[1m\033[1;37mtwo", "\033[0m ", "end", "\n"}},
        {"*one**two* end", 80, 5,
         {"\033[3m\033[34mone", "\033[0m\033[3m\033[34mtwo", "\033[0m ", "end", "\n"}},
        {"*ab**cd*ef", 80, 4,
         {"\033[3m\033[34mab", "\033[0m\033[3m\033[34mcd", "\033[0mef", "\n"}},
        {"**See _https://example.com_.** Done", 80, 7,
         {"\033[1m\033[1;37mSee", " ", "\033[0m\033[1m\033[3m\033[1;35mhttps://example.com",
          "\033[0m\033[1m\033[1;37m.", "\033[0m ", "Done", "\n"}},
        {"**See _https://example.com_。** Done", 80, 7,
         {"\033[1m\033[1;37mSee", " ", "\033[0m\033[1m\033[3m\033[1;35mhttps://example.com",
          "\033[0m\033[1m\033[1;37m。", "\033[0m ", "Done", "\n"}},
        {"*https://abc*， next", 80, 4,
         {"\033[3m\033[34mhttps://abc\033[0m，", " ", "next", "\n"}},
        {"*https://abc*…", 80, 2, {"\033[3m\033[34mhttps://abc\033[0m…", "\n"}},
        {"*https://abc/a*。b* next", 80, 4,
         {"\033[3m\033[34mhttps://abc/a*。b\033[0m", " ", "next", "\n"}},
        {"***https://x**.* Done", 80, 5,
         {"\033[1m\033[3m\033[1;35mhttps://x", "\033[0m\033[3m\033[34m.", "\033[0m ", "Done", "\n"}},
        {"What?_yes_ next", 80, 4, {"What?\033[3m\033[34myes", "\033[0m ", "next", "\n"}},
        {"*http://example.com*", 8, 2, {"\033[3m\033[34mhttp://example.com\033[0m", "\n"}},
        {"**https://example.com**", 8, 2, {"\033[1m\033[1;37mhttps://example.com\033[0m", "\n"}},
        {"https://x/a\302\240**bold** next", 80, 4,
         {"https://x/a\302\240\033[1m\033[1;37mbold", "\033[0m ", "next", "\n"}},
        {"https://x/a\f_next_ end", 80, 4,
         {"https://x/a\f\033[3m\033[34mnext", "\033[0m ", "end", "\n"}},
        {"https://example.com\f*next* end", 80, 4,
         {"https://example.com\f\033[3m\033[34mnext", "\033[0m ", "end", "\n"}},
        {"https://x/a\t**bold** next", 80, 4,
         {"https://x/a\t\033[1m\033[1;37mbold", "\033[0m ", "next", "\n"}},
        {"https://x/a&nbsp;**bold** next", 80, 4,
         {"https://x/a \033[1m\033[1;37mbold", "\033[0m ", "next", "\n"}},
        {"https://x/a\302\240**bold**", 8, 3,
         {"https://x/a\302\240\033[1m\033[1;37mbold", "\033[0m", "\n"}},
        {"https://x/a\302\240hi?end", 80, 3, {"https://x/a\302\240hi?", "end", "\n"}},
        {"***https://foo.org/a**, abc*", 80, 6,
         {"\033[1m\033[3m\033[1;35mhttps://foo.org/a", "\033[0m\033[3m\033[34m,", " ", "abc", "\033[0m", "\n"}},
        {"***abc**, https://foo.org/b*", 80, 6,
         {"\033[1m\033[3m\033[1;35mabc", "\033[0m\033[3m\033[34m,", " ", "https://foo.org/b", "\033[0m", "\n"}},
        {"***https://x/a* b**", 80, 5,
         {"\033[1m\033[3m\033[1;35mhttps://x/a", "\033[0m\033[1m\033[1;37m ", "b", "\033[0m", "\n"}},
        {"***https://x/a**.b***", 80, 2, {"\033[1m\033[3m\033[1;35mhttps://x/a**.b\033[0m", "\n"}},
        {"***https://x/a(*foo*)***", 8, 2, {"\033[1m\033[3m\033[1;35mhttps://x/a(*foo*)\033[0m", "\n"}},
        {"___https://x/a(_foo_)___", 8, 2, {"\033[1m\033[3m\033[1;35mhttps://x/a(_foo_)\033[0m", "\n"}},
        {"***https://x/a**.***", 8, 2, {"\033[1m\033[3m\033[1;35mhttps://x/a**.\033[0m", "\n"}},
        {"***https://x/a*)****", 8, 2, {"\033[1m\033[3m\033[1;35mhttps://x/a*)*\033[0m", "\n"}},
        {"https://x/a\343\200\200*italic* next", 80, 4,
         {"https://x/a\343\200\200\033[3m\033[34mitalic", "\033[0m ", "next", "\n"}},
        {"*foo https://x/a*. end", 80, 6,
         {"\033[3m\033[34mfoo", " ", "https://x/a\033[0m.", " ", "end", "\n"}},
        {"**foo _https://x/a_,&nbsp;end** plain", 80, 7,
         {"\033[1m\033[1;37mfoo", " ", "\033[0m\033[1m\033[3m\033[1;35mhttps://x/a",
          "\033[0m\033[1m\033[1;37m, end", "\033[0m ", "plain", "\n"}},
        {"*foo https://x/a*\302\240next plain", 80, 6,
         {"\033[3m\033[34mfoo", " ", "https://x/a\033[0m\302\240next", " ", "plain", "\n"}},
        {"*foo https://x/a*`code` plain", 80, 8,
         {"\033[3m\033[34mfoo", " ", "https://x/a", "\033[0m", "\033[35mcode", "\033[0m ", "plain", "\n"}},
        {"*https://x/a*\302\240next plain", 80, 4,
         {"\033[3m\033[34mhttps://x/a\033[0m\302\240next", " ", "plain", "\n"}},
        {"**https://x/a**`code` plain", 80, 5,
         {"\033[1m\033[1;37mhttps://x/a\033[0m", "\033[35mcode", "\033[0m ", "plain", "\n"}},
        {"**hello _https://x/abc_**def_** tail", 80, 6,
         {"\033[1m\033[1;37mhello", " ", "\033[0m\033[1m\033[3m\033[1;35mhttps://x/abc_**def", "\033[0m ", "tail", "\n"}},
        {"**hello *https://x/path*** tail", 80, 6,
         {"\033[1m\033[1;37mhello", " ", "\033[0m\033[1m\033[3m\033[1;35mhttps://x/path", "\033[0m ", "tail", "\n"}},
        {"*hello **https://x/path*** tail", 80, 6,
         {"\033[3m\033[34mhello", " ", "\033[0m\033[1m\033[3m\033[1;35mhttps://x/path", "\033[0m ", "tail", "\n"}},
        {"**hello *https://x/a***b**** tail", 80, 6,
         {"\033[1m\033[1;37mhello", " ", "\033[0m\033[1m\033[3m\033[1;35mhttps://x/a***b*", "\033[0m ", "tail", "\n"}},
        {"*https://x/a*\302\240https://y/a*b*c tail", 80, 4,
         {"\033[3m\033[34mhttps://x/a\033[0m\302\240https://y/a*b*c", " ", "tail", "\n"}},
        {"*https://x/a*&nbsp;**next** plain", 80, 5,
         {"\033[3m\033[34mhttps://x/a\033[0m ", "\033[1m\033[1;37mnext", "\033[0m ", "plain", "\n"}},
        {"**https://x/a**&#160;next plain", 80, 4,
         {"\033[1m\033[1;37mhttps://x/a\033[0m next", " ", "plain", "\n"}},
        {"*https://x/a*&q=v* plain", 80, 4,
         {"\033[3m\033[34mhttps://x/a*&q=v\033[0m", " ", "plain", "\n"}},
        {"**https://example**.com/path next\n\nPlain", 80, 8,
         {"\033[1m\033[1;37mhttps://example**.com/path", " ", "next", "\033[0m", "\n", "\n", "Plain", "\n"}},
        {"**hello more\n\nPlain", 80, 8,
         {"\033[1m\033[1;37mhello", " ", "more", "\033[0m", "\n", "\n", "Plain", "\n"}},
        {"*https://cdn*.example.com/path*", 8, 2,
         {"\033[3m\033[34mhttps://cdn*.example.com/path\033[0m", "\n"}},
        {"*https://*.example.com/path*", 8, 2,
         {"\033[3m\033[34mhttps://*.example.com/path\033[0m", "\n"}},
        {"see\302\240https://example.com/a*b*c", 10, 2, {"see\302\240https://example.com/a*b*c", "\n"}},
        {"see\302\240www.example.com/a*b*c", 10, 2, {"see\302\240www.example.com/a*b*c", "\n"}},
        {"see&nbsp;https://example.com/a*b*c", 10, 2, {"see https://example.com/a*b*c", "\n"}},
        {"see\thttps://example.com/a*b*c", 10, 2, {"see\thttps://example.com/a*b*c", "\n"}},
        {"**see\302\240https://x/a*b*c**", 10, 2,
         {"\033[1m\033[1;37msee\302\240https://x/a*b*c\033[0m", "\n"}},
        {"*https://example.org/a(*)/b*", 8, 2,
         {"\033[3m\033[34mhttps://example.org/a(*)/b\033[0m", "\n"}},
        {"label=**https://example.com/a**", 8, 3,
         {"label=\033[1m\033[1;37mhttps://example.com/a", "\033[0m", "\n"}},
        {"label=**https://example.com/a in bold** next", 80, 8,
         {"label=\033[1m\033[1;37mhttps://example.com/a", " ", "in", " ", "bold", "\033[0m ", "next", "\n"}},
        {"label=*https://example.com/a* next", 80, 4,
         {"label=\033[3m\033[34mhttps://example.com/a", "\033[0m ", "next", "\n"}},
        {"*https://x/foo*.md*", 8, 2, {"\033[3m\033[34mhttps://x/foo*.md\033[0m", "\n"}},
        {"*https://x/foo*.md* next", 80, 4,
         {"\033[3m\033[34mhttps://x/foo*.md\033[0m", " ", "next", "\n"}},
        {"*foo _https://x/a*b*c_ end*", 80, 7,
         {"\033[3m\033[34mfoo", " ", "\033[0mhttps://x/a*b*c", "\033[3m\033[34m ", "end", "\033[0m", "\n"}},
        {"*https://x/*.txt*", 8, 2, {"\033[3m\033[34mhttps://x/*.txt\033[0m", "\n"}},
        {"*https://x/*?foo=1*", 8, 2, {"\033[3m\033[34mhttps://x/*?foo=1\033[0m", "\n"}},
        {"*https://x/*€foo*", 8, 2, {"\033[3m\033[34mhttps://x/*€foo\033[0m", "\n"}},
        {"*https://example.com*.", 8, 2, {"\033[3m\033[34mhttps://example.com\033[0m.", "\n"}},
        {"**https://x/*a*.txt**", 8, 2, {"\033[1m\033[1;37mhttps://x/*a*.txt\033[0m", "\n"}},
        {"ht**tps**://example.com", 80, 4,
         {"ht\033[1m\033[1;37mtps", "\033[0m:", "//example.com", "\n"}},
        {"see \"**https://example.com**\" next", 80, 7,
         {"see", " ", "\"\033[1m\033[1;37mhttps://example.com", "\033[0m\"", " ", "next", "\n"}},
        {"see “**https://example.com**” next", 80, 7,
         {"see", " ", "“\033[1m\033[1;37mhttps://example.com", "\033[0m”", " ", "next", "\n"}},
        {"**https://example.com/?file=*.txt** next\n", 80, 4,
         {"\033[1m\033[1;37mhttps://example.com/?file=*.txt\033[0m", " ", "next", "\n"}},
        {"**https://example.com/?q=_docs_** next\n", 80, 4,
         {"\033[1m\033[1;37mhttps://example.com/?q=_docs_\033[0m", " ", "next", "\n"}},
        {"**before https://example.com/?q=_docs_&page=1 after**", 12, 9,
         {"\033[1m\033[1;37mbefore", "\033[0m", "\n", "\033[1m\033[1;37mhttps://example.com/?q=_docs_&page=1",
          "\033[0m", "\n", "\033[1m\033[1;37mafter", "\033[0m", "\n"}},
        {"**before https://example.com/_private after**", 12, 8,
         {"\033[1m\033[1;37mbefore", "\033[0m", "\n", "\033[1m\033[1;37mhttps://example.com/_private",
          " ", "after", "\033[0m", "\n"}},
        {"**https://x/_private** next\n", 8, 4,
         {"\033[1m\033[1;37mhttps://x/_private\033[0m", " ", "next", "\n"}},
        {"**hello**.**world** next\n", 80, 5,
         {"\033[1m\033[1;37mhello\033[0m.", "\033[1m\033[1;37mworld", "\033[0m ", "next", "\n"}},
        {"https://example.com/?q=*.txt[link](https://a.com)\n", 80, 5,
         {"https://example.com/?q=*.txt", "\033[4m\033[1;34mlink", "\033[0m ", "(\033[90mhttps://a.com\033[0m)", "\n"}},
        {"https://x.co/_private[link](url)\n", 80, 5,
         {"https://x.co/_private", "\033[4m\033[1;34mlink", "\033[0m ", "(\033[90murl\033[0m)", "\n"}},
        {"**https://x.co/?q=abc[link](url)**\n", 80, 6,
         {"\033[1m\033[1;37mhttps://x.co/?q=abc", "\033[0m\033[1m\033[1;37m\033[4m\033[1;34mlink",
          "\033[0m ", "(\033[90murl\033[0m)", "\033[0m", "\n"}},
        {"https://example.com?q=1.[docs](dest)\n", 80, 5,
         {"https://example.com?q=1.", "\033[4m\033[1;34mdocs", "\033[0m ", "(\033[90mdest\033[0m)", "\n"}},
        {"https://example.com?q=*abc*&b[x]=1[docs](dest)\n", 80, 5,
         {"https://example.com?q=*abc*&b[x]=1", "\033[4m\033[1;34mdocs", "\033[0m ", "(\033[90mdest\033[0m)", "\n"}},
        {"start https://example.com/?q=*foo*&a[]=1 end\n", 14, 6,
         {"start", " ", "https://example.com/?q=*foo*&a[]=1", "\n", "end", "\n"}},
        {"https://x.com/?key=1&q=(wow!)/more next\n", 28, 4,
         {"https://x.com/?key=1&q=(wow!)/more", " ", "next", "\n"}},
        {"https://x.com/?x=1&q=__file_name next\n", 28, 4,
         {"https://x.com/?x=1&q=__file_name", " ", "next", "\n"}},
        {"abc/d?efgh.\n", 8, 4, {"abc/d?", "\n", "efgh.", "\n"}},
        {"abc/d?efgh\n", 8, 4, {"abc/d?", "\n", "efgh", "\n"}},
        {"abc/d!efgh\n", 8, 4, {"abc/d!", "\n", "efgh", "\n"}},
        {"abc/d?efgh\n", 80, 3, {"abc/d?", "efgh", "\n"}},
        {"example.com/?next=/a/long/path\n", 18, 4, {"example.com/?", "\n", "next=/a/long/path", "\n"}},
        {"exa*mple*.com\n", 8, 5, {"exa\033[3m\033[34mmple", "\033[0m", "\n", ".com", "\n"}},
        {"https://x*y*/z**a**/b\n", 14, 2, {"https://x*y*/z**a**/b", "\n"}},
        {"# https://*abc*\n", 8, 6, {"\033[1;32m#", " ", "\033[0m",
                                    "\033[1;32mhttps://*abc*", "\033[0m", "\n"}},
        {"example.COM/abc\n", 12, 17, {"e", "x", "a", "m", "p", "l", "e", ".", "C", "O", "M", "/", "\n", "a", "b", "c", "\n"}},
        {"Hi, and x.USB\n", 10, 6, {"Hi,", " ", "and", "\n", "x.USB", "\n"}},
        {"Hi, and a!&quot;\n", 10, 6, {"Hi,", " ", "and", "\n", "a!\"", "\n"}},
        {"xx!&quot;abc\n", 5, 9, {"x", "x", "!", "\"", "a", "\n", "b", "c", "\n"}},
        {"Hi, and a!&amp;B\n", 10, 8, {"Hi,", " ", "and", " ", "a!", "\n", "&B", "\n"}},
        {"Hi, and a!? b\n", 10, 8, {"Hi,", " ", "and", "\n", "a!?", " ", "b", "\n"}},
        {"xx a?\302\240" "bbbb\n", 8, 4, {"xx", "\n", "a?\302\240" "bbbb", "\n"}},
        {"Near a?\302\241" "b\n", 8, 6, {"Near", " ", "a?", "\n", "\302\241" "b", "\n"}},
        {"Near a!\\\"b\n", 8, 4, {"Near", "\n", "a!\"b", "\n"}},
        {"here ABCD*b**yzabcdef* end", 10, 10,
         {"here", " ", "ABCD\033[3m\033[34mb", "\033[0m", "\n", "\033[3m\033[34myzabcdef", "\033[0m", "\n", "end", "\n"}},
        {"here ABCDb*yzabcdef* end", 10, 9,
         {"here", "\n", "ABCDb", "\n", "\033[3m\033[34myzabcdef", "\033[0m", "\n", "end", "\n"}},
        {"a*<https://example.com>* next", 80, 5,
         {"a", "\033[4m\033[1;34mhttps://example.com", "\033[0m ", "next", "\n"}},
        {"a*<https://example.com>.* next", 80, 5,
         {"a", "\033[4m\033[1;34mhttps://example.com\033[0m\033[3m\033[34m.", "\033[0m ", "next", "\n"}},
        {"a*<42>* next", 80, 4,
         {"a\033[3m\033[34m<42>", "\033[0m ", "next", "\n"}},
        {"**x**<42 is true", 80, 7,
         {"\033[1m\033[1;37mx", "\033[0m<42", " ", "is", " ", "true", "\n"}},
        {"*x*<42\n", 80, 3, {"\033[3m\033[34mx", "\033[0m<42", "\n"}},
        {"Near ax*text*\n", 10, 5, {"Near", "\n", "ax\033[3m\033[34mtext", "\033[0m", "\n"}},
    };
    static const size_t fragments[] = {1, 7, 4096};
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mdf_options opts;
        capture cap;
        int before;

        before = fails;
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.osc8 = 0;
        opts.width = cases[i].width;
        for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
            fails += expect(incremental_capture(&opts, cases[i].markdown, fragments[j], &cap) == MDF_OK &&
                            !cap.failed, "fragmented punctuation layout renders");
            fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count,
                                            "wrapped punctuation and emphasis preserve exact writes");
            fails += expect_trace_matches_writes(&cap, "wrapped punctuation traces match sink writes");
            capture_free(&cap);
        }
        if (fails != before) fprintf(stderr, "  input: %s", cases[i].markdown);
    }
    return fails;
}

static int test_autolink_inside_attached_emphasis(void)
{
    static const char *const writes[] = {"a", "https://example.com", " ", "next", "\n"};
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    int fails;

    fails = 0;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
    fails += feed_bytewise(inst, &sink, &cap, "a*<https://example.com>");
    fails += expect_write_sequence(&cap, writes, 1, "autolink may still attach punctuation");
    fails += feed_checked_byte(inst, &sink, &cap, "*");
    fails += expect_write_sequence(&cap, writes, 2, "closing emphasis decides the autolink");
    fails += expect_trace_matches_writes(&cap, "autolink traces match at the closer");
    fails += feed_bytewise(inst, &sink, &cap, " next");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish attached autolink");
    fails += expect_write_sequence(&cap, writes, 5, "attached autolink consumes its emphasis markers");
    fails += expect_trace_matches_writes(&cap, "attached autolink trace matches writes");
    inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_less_than_after_emphasis(void)
{
    static const char *const writes[] = {"x", "<42", " ", "is", " ", "true", "\n"};
    static const char *const eof_writes[] = {"x", "<42", "\n"};
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    int eof;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (eof = 0; eof <= 1; eof++) {
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
        fails += feed_bytewise(inst, &sink, &cap, "**x**");
        fails += expect(cap.write_count == 0, "emphasis can still attach to a suffix");
        fails += feed_checked_byte(inst, &sink, &cap, "<");
        fails += expect_write_sequence(&cap, writes, 1, "less-than decides the preceding style");
        fails += feed_bytewise(inst, &sink, &cap, "42");
        fails += expect_write_sequence(&cap, writes, 1, "candidate remains pending until its boundary");
        if (!eof) {
            fails += feed_checked_byte(inst, &sink, &cap, " ");
            fails += expect_write_sequence(&cap, writes, 2, "space decides the literal expression");
            fails += feed_bytewise(inst, &sink, &cap, "is true");
        }
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish less-than expression");
        fails += expect_write_sequence(&cap, eof ? eof_writes : writes, eof ? 3 : 7, "preserve less-than expression");
        fails += expect_trace_matches_writes(&cap, "less-than expression traces match writes");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_adjacent_style_boundaries(void)
{
    static const char *const writes[] = {"here", " ", "ABCDb", "\n", "yzabcdef", "\n", "end", "\n"};
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    int margin;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (margin = 0; margin <= 2; margin += 2) {
        opts.width = 10 + margin;
        opts.margin_right = margin;
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
        fails += feed_bytewise(inst, &sink, &cap, "here ABCD*b**");
        fails += expect_write_sequence(&cap, writes, 3,
                                        "a new style immediately settles the preceding span");
        fails += feed_bytewise(inst, &sink, &cap, "yzabcdef* ");
        fails += expect_write_sequence(&cap, writes, 5, "adjacent styles fit at the deciding space");
        fails += expect_trace_matches_writes(&cap, "adjacent style boundary matches trace");
        fails += feed_bytewise(inst, &sink, &cap, "end");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish adjacent styles");
        fails += expect_write_sequence(&cap, writes, 8, "cursor follows wrapped style");
        fails += expect_trace_matches_writes(&cap, "adjacent style writes match trace");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_punctuation_before_styled_url(void)
{
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    int fails;

    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 5;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK)
        return expect(0, "punctuation and styled URL renderer creates");
    fails = feed_bytewise(inst, &sink, &cap, "xx?*https://");
    fails += expect(cap.write_count == 0 && cap.trace_count == 0,
                     "emphasis opener does not commit the attached prefix");
    fails += feed_bytewise(inst, &sink, &cap, "example.com*\n");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "styled URL stream finishes");
    fails += expect_output_equals(&cap, "xx?\033[3m\033[34mhttps://example.com\033[0m\n",
                                   "styled URL stays contiguous after sentence punctuation");
    fails += expect_trace_matches_writes(&cap, "styled URL traces match sink writes");
    inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_interrupted_inline_decisions(void)
{
    static const char *const prefixes[] = {
        "_word__\342\200", "_Note:_\342\200", "*word**\360\220\204", "***A**\342\200", "***A*\360\220\204",
        "*https://x/a*\302", "*https://x/a*\342\200", "**https://x/a**[key",
        "*https://x/*.", "hello!\342", "hello!\342\200", "hello?\302", "https:", "https:/", "https:*", "https:**/**",
        "https://x?q=[a\\", "https://x?q=*foo*&b[a]", "**https://x?q=a[key]",
        "//localhost/path?file=test", "p/th?", "//localhost/path?file=test&am",
        "a*b*cdefgh*ij*&am", "a*b*cdefgh**", "https://x*y*/z(", "*a **b _c", "*a **b _c_",
        "*a __b ***", "*p foo__bar__", "*one**two words*", "*[link](url)", "*[link](url)*",
        "_see https://x/a*b*c\302", "*[x](url)**text*", "**Note:***important*\342\200", "__snake_",
        "**Note:***", "**Note:****", "**See (**",
        "*a **b\302\240*", "*a **b\302\240***\347\225", "*a **2 *\302", "_a __2 _\343\200"
    };
    static const char *const writes[] = {"next", "\n"};
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    size_t count;
    int fails;

    fails = 0;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
    fails += expect(mdf_set_word_buffer(inst, 4, 0) == MDF_OK, "interrupt file-backed decisions");
    for (i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        fails += feed_bytewise(inst, &sink, &cap, prefixes[i]);
        count = cap.write_count;
        fails += expect_trace_matches_writes(&cap, prefixes[i]);
        fails += expect(mdf_reset(inst) == MDF_OK, "reset interrupts an undecided word");
        fails += expect(cap.write_count == count && cap.trace_count == count, "reset discards only pending input");
        capture_free(&cap);
        memset(&cap, 0, sizeof(cap));
        fails += feed_bytewise(inst, &sink, &cap, "next ");
        fails += expect_write_sequence(&cap, writes, 1, "new word emits at its space after reset");
        fails += expect_trace_matches_writes(&cap, "reset preserves first decision trace");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "fresh document finishes");
        fails += expect_write_sequence(&cap, writes, 2, "no deferred source crosses reset");
        fails += expect_trace_matches_writes(&cap, "fresh document traces match writes");
        fails += expect(mdf_reset(inst) == MDF_OK, "reuse finished renderer");
        capture_free(&cap);
        memset(&cap, 0, sizeof(cap));
    }
    inst->destroy(inst);
    return fails;
}

static int test_rejected_styled_schemes(void)
{
    static const char *const inputs[] = {
        "foo:* end", "foo:_*end", "foo:** end", "foo:*** end", "foo:__ end",
        "foo:*bar* end", "foo:__bar__ end", "foo:/*x* end", "foo:*/x* end",
        "foo:*/*x end", "foo:*/**x* end", "foo:*", "foo:_", "foo:/*", "foo:*/*",
        "foo:*\\*x", "foo:*&amp;end", "foo:*\nend", "foo:*\tend", "foo:*_end"
    };
    static const struct {
        const char *pending;
        const char *reject;
        const char *rest;
        const char *writes[5];
        size_t count;
    } steps[] = {
        {"What?_", " ", "Next", {"What?_", " ", "Next", "\n"}, 4},
        {"What!__", " ", "Next", {"What!__", " ", "Next", "\n"}, 4},
        {"What?*", " ", "Next", {"What?*", " ", "Next", "\n"}, 4},
        {"foo:", "*", " end", {"foo:", "*", " ", "end", "\n"}, 5},
        {"foo:", "_", "*end", {"foo:", "*end", "\n"}, 3},
        {"foo:", "/", "**x**", {"foo:", "/x", "\n"}, 3},
        {"foo:", "*", "/x*", {"foo:", "/x", "\n"}, 3}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture control;
    capture whole;
    capture split;
    size_t i;
    int styled;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.osc8 = 0;
    /* At this width a right margin disables URL autowrap without affecting
     * layout. Rejected schemes must follow those ordinary inline decisions. */
    for (styled = 0; styled <= 1; styled++) {
        opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
            opts.margin_right = 1;
            fails += expect(incremental_capture(&opts, inputs[i], 1, &control) == MDF_OK, inputs[i]);
            opts.margin_right = 0;
            memset(&whole, 0, sizeof(whole));
            fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, inputs[i], strlen(inputs[i]), &whole) == MDF_OK,
                            inputs[i]);
            fails += expect(incremental_capture(&opts, inputs[i], 1, &split) == MDF_OK, inputs[i]);
            fails += expect_trace_matches_writes(&control, inputs[i]);
            fails += expect_trace_matches_writes(&whole, inputs[i]);
            fails += expect_trace_matches_writes(&split, inputs[i]);
            fails += expect_capture_writes_equal(&whole, &control, inputs[i]);
            fails += expect_capture_writes_equal(&split, &control, inputs[i]);
            capture_free(&control);
            capture_free(&whole);
            capture_free(&split);
        }
    }
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.write_trace.userdata = &split;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &split;
    sink.write = capture_write;
    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        memset(&split, 0, sizeof(split));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += feed_bytewise(inst, &sink, &split, steps[i].pending);
        fails += expect(!split.write_count && !split.trace_count, steps[i].pending);
        fails += feed_bytewise(inst, &sink, &split, steps[i].reject);
        fails += expect_write_sequence(&split, steps[i].writes, 1, steps[i].pending);
        fails += expect_trace_matches_writes(&split, steps[i].pending);
        fails += feed_bytewise(inst, &sink, &split, steps[i].rest);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, steps[i].pending);
        fails += expect_write_sequence(&split, steps[i].writes, steps[i].count, steps[i].pending);
        fails += expect_trace_matches_writes(&split, steps[i].pending);
        inst->destroy(inst);
        capture_free(&split);
    }
    return fails;
}

static int test_url_transition_decisions(void)
{
    static const struct {
        const char *pending;
        const char *decision;
        const char *tail;
        const char *writes[3];
    } cases[] = {
        {"*https://x/a*&nbsp;", "*", "*next**", {"https://x/a ", "next"}},
        {"*a*&nbsp;", "_", "www.x/a*b*c_", {"a", " www.x/a*b*c"}},
        {"*a*\302\240", "_", "www.x/a*b*c_", {"a", "\302\240www.x/a*b*c"}},
        {"ht**tps**", ":", "//example.com", {"https", ":", "//example.com"}},
        {"w*w*", "w", ".example.com", {"ww", "w.example.com"}},
        {"a*b*", "c", "de", {"ab", "cde"}},
        {"example.com?", "n", "ext=/a/long/path", {"example.com?", "next=/a/long/path"}},
        {"localhost/path?", "f", "ile=test.txt", {"localhost/path?", "file=test.txt"}}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.width = 80;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += feed_bytewise(inst, &sink, &cap, cases[i].pending);
        fails += expect(cap.write_count == 0 && cap.trace_count == 0, cases[i].pending);
        fails += feed_bytewise(inst, &sink, &cap, cases[i].decision);
        fails += expect_write_sequence(&cap, cases[i].writes, 1, cases[i].pending);
        fails += expect_trace_matches_writes(&cap, "first URL decision matches trace");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].tail);
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].writes[2] ? 2 : 1, cases[i].tail);
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].writes[2] ? 3 : 2, cases[i].tail);
        fails += expect_trace_matches_writes(&cap, "ordinary emphasis commits without waiting for URL evidence");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "ordinary emphasis finishes");
        fails += expect_trace_matches_writes(&cap, "ordinary emphasis writes match trace");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_streamed_url_suffix(void)
{
    static const char *const inputs[] = {
        "**start https://example.com/abc** end",
        "__start https://example.com/abc__ end",
        "**start https://example.com/abc**",
        "**start https://example.com/abc**\n"
    };
    static const char *const writes[] = {"start", " ", "https://example.com/abc", " ", "end", "\n"};
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture whole;
    size_t i;
    int styled;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 13;
    opts.osc8 = 0;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (styled = 0; styled <= 1; styled++) {
        opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
            const char *reference;

            reference = i < 2 ? "**start https://example.com/abc** end" : "**start https://example.com/abc**";
            fails += expect(incremental_capture(&opts, reference, strlen(reference), &whole) == MDF_OK, reference);
            fails += expect_trace_matches_writes(&whole, reference);
            memset(&cap, 0, sizeof(cap));
            opts.write_trace.userdata = &cap;
            opts.write_trace.emit = capture_trace;
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
            fails += feed_bytewise(inst, &sink, &cap, inputs[i]);
            if (i < 2 && !styled)
                fails += expect_write_sequence(&cap, writes, 3, "the URL emits at the space before end");
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, inputs[i]);
            fails += expect_capture_writes_equal(&cap, &whole, inputs[i]);
            fails += expect_trace_matches_writes(&cap, inputs[i]);
            if (i < 2 && !styled) fails += expect_write_sequence(&cap, writes, 6, "cursor follows terminal autowrap");
            inst->destroy(inst);
            capture_free(&cap);
            capture_free(&whole);
        }
    }
    return fails;
}

static int test_hard_wrapped_url_boundaries(void)
{
    static const struct {
        const char *markdown;
        int width;
        int right;
        const char *visible;
    } cases[] = {
        {"a https://x/a*b*é", 16, 1, "a https://x/\na*b*é\n"},
        {"a https://x/a*b*界", 17, 1, "a https://x/\na*b*界\n"},
        {"*go https://example.com*>", 11, 1, "go\nhttps://ex\nample.com>\n"},
        {"> example.com/docs", 10, 0, ">\n> example.\n> com/docs\n"},
        {"- example.com/docs", 10, 0, "-\n  example.\n  com/docs\n"},
        {"> - example.com/docs", 10, 0, "> -\n>   exampl\n>   e.com/\n>   docs\n"},
        {"# example.com/docs", 10, 0, "# example.\n  com/docs\n"},
        {"1. 123456789012345", 10, 0, "1.\n   1234567\n   8901234\n   5\n"}
    };
    mdf_options opts;
    capture whole;
    capture split;
    char *plain;
    size_t i;
    int styled;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.osc8 = 0;
    for (styled = 0; styled <= 1; styled++) {
        opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            const char *md;

            md = cases[i].markdown;
            opts.margin_right = cases[i].right;
            opts.width = cases[i].width;
            fails += expect(incremental_capture(&opts, md, strlen(md), &whole) == MDF_OK, md);
            fails += expect(incremental_capture(&opts, md, 1, &split) == MDF_OK, md);
            plain = strip_ansi(whole.out);
            if (styled && strncmp(md, "> - ", 4) == 0) {
                /* The styled list marker already emitted its separator. */
                fails += expect(plain && strncmp(plain, "> - ", 4) == 0 &&
                                strcmp(plain + 4, cases[i].visible + 3) == 0, md);
            } else fails += expect(plain && strcmp(plain, cases[i].visible) == 0, md);
            free(plain);
            fails += expect_capture_writes_equal(&split, &whole, md);
            fails += expect_trace_matches_writes(&split, md);
            fails += expect_trace_matches_writes(&whole, md);
            capture_free(&split);
            capture_free(&whole);
        }
    }
    return fails;
}

static int test_streamed_url_inside_emphasis(void)
{
    static const struct {
        const char *input;
        const char *url;
        const char *separator;
        size_t limit;
    } cases[] = {
        {"https://example.com/?q=_docs_&page=1", "https://example.com/?q=_docs_&page=1", "\n", 0},
        {"https://example.com/?q=*docs*&page=1", "https://example.com/?q=*docs*&page=1", "\n", 0},
        {"https://example.com/?q=*docs*", "https://example.com/?q=*docs*", " ", 0},
        {"https://example.com/_private", "https://example.com/_private", " ", 0},
        {"https://example.com/?file=*.txt", "https://example.com/?file=*.txt", "\n", 0},
        {"https://example.com/?q=__docs__&p=_more_", "https://example.com/?q=__docs__&p=_more_", " ", 0},
        {"https://x/a_file_name", "https://x/a_file_name", "\n", 0},
        {"www.a/_private", "www.a/_pr", "\n", 9},
        {"www.a/_docs_/index", "www.a/_do", "\n", 9}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 12;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *writes[] = {"before", "\n", NULL, "\n", "after", "\n"};

        writes[2] = cases[i].url;
        writes[3] = cases[i].separator;
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
        if (cases[i].limit)
            fails += expect(mdf_set_word_buffer(inst, cases[i].limit, 1) == MDF_OK, "bound later styled words");
        fails += feed_bytewise(inst, &sink, &cap, "**before ");
        fails += expect_write_sequence(&cap, writes, 1, "opening styled word at first space");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].input);
        fails += expect_write_sequence(&cap, writes, 1, cases[i].input);
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        fails += expect_write_sequence(&cap, writes, 3, cases[i].input);
        fails += expect_trace_matches_writes(&cap, "streamed URL decided before next styled word");
        fails += feed_bytewise(inst, &sink, &cap, "after**");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish multiword style");
        fails += expect_write_sequence(&cap, writes, 6, cases[i].input);
        fails += expect_trace_matches_writes(&cap, "multiword style writes match traces");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_query_word_budget(void)
{
    static const struct {
        const char *prefix;
        const char *tail;
        size_t limit;
        const char *writes[6];
    } cases[] = {
        {"example.com?", "next=/a/long/path", 24, {"example.com?", "next=/a/long/path"}},
        {"example.com!", "next=/a/long/path", 24, {"example.com!", "next=/a/long/path"}},
        {"localhost/path?", "file=foo:bar.txt", 24, {"localhost/path?", "file=foo:", "bar.txt"}},
        {"localhost/path!", "file=test.txt", 24, {"localhost/path!", "file=test.txt"}},
        {"a.b?", "one:two", 4, {"a.b?", "one:", "two"}},
        {"a.b?", "one:two/path", 4, {"a.b?", "one:", "two/"}},
        {"a.b?", "one:two:abc:def/path", 4, {"a.b?", "one:", "two:", "abc:", "def/"}},
        {"a.b?", "oneeee:two", 4, {"a.b?", "onee", "two"}},
        {"a.b?", "next", 4, {"a.b?", "next"}},
        {"a.b?", "nextabcd", 4, {"a.b?", "next"}},
        {"a/b!", "next", 4, {"a/b!", "next"}},
        {"a.b?", "hi&amp;z", 4, {"a.b?", "hi&z"}},
        {"a.b?", "end&amp", 4, {"a.b?", "end&"}},
        {"abc/d?", "efg.txt", 8, {"abc/d?", "efg.txt"}},
        {"abc/d?", "efghijklmnop.txt", 8, {"abc/d?", "efghijkl"}},
        {"abc/d?", "efghijklmnop.", 8, {"abc/d?", "efghijkl"}},
        {"abc.d?", "efghijklmnop/xyz", 8, {"abc.d?", "efghijkl"}},
        {"abc/d?", "efghijkl.&amp;", 8, {"abc/d?", "efghijkl"}},
        {"abc.d!", "efg,hi;jk", 8, {"abc.d!", "efg,", "hi;", "jk"}}
    };
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    mdf *inst;
    size_t i;
    size_t count;
    int bytewise;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (bytewise = 0; bytewise <= 1; bytewise++) {
            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
            fails += expect(mdf_set_word_buffer(inst, cases[i].limit, 1) == MDF_OK, "bound query decision");
            fails += feed_bytewise(inst, &sink, &cap, cases[i].prefix);
            fails += expect(!cap.write_count && !cap.trace_count, "sentence mark may still attach a quote");
            if (bytewise) {
                fails += feed_checked_byte(inst, &sink, &cap, cases[i].tail);
                fails += expect_write_sequence(&cap, cases[i].writes, 1, cases[i].prefix);
                fails += expect_trace_matches_writes(&cap, "first ordinary byte resolves the sentence");
                fails += feed_bytewise(inst, &sink, &cap, cases[i].tail + 1);
            } else {
                fails += expect(mdf_feed(inst, cases[i].tail, strlen(cases[i].tail), &sink) == MDF_OK,
                                cases[i].tail);
            }
            for (count = 0; cases[i].writes[count]; count++) {}
            fails += expect_write_sequence(&cap, cases[i].writes, count - 1, cases[i].tail);
            fails += feed_checked_byte(inst, &sink, &cap, " ");
            fails += expect_write_sequence(&cap, cases[i].writes, count, cases[i].tail);
            fails += expect_trace_matches_writes(&cap, "each punctuation decision has a separate write");
            fails += feed_bytewise(inst, &sink, &cap, "more");
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK && cap.out_len >= 6 &&
                            memcmp(cap.out + cap.out_len - 6, " more\n", 6) == 0,
                            "query budget ends before the next word");
            fails += expect_trace_matches_writes(&cap, cases[i].tail);
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    {
        static const char *const writes[] = {"ab", "cd", "one:", "two", "\n"};
        const char *p;

        for (p = "?!:,;"; *p; p++) {
            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
            fails += expect(mdf_set_word_buffer(inst, 4, 1) == MDF_OK, "truncate an attached word");
            fails += feed_bytewise(inst, &sink, &cap, "a*b*cdef");
            fails += expect_write_sequence(&cap, writes, 1, "only the closed style has emitted");
            fails += feed_checked_byte(inst, &sink, &cap, p);
            fails += expect_write_sequence(&cap, writes, 1,
                                            "the last word still needs punctuation lookahead");
            if (*p == '?' || *p == '!') {
                fails += feed_bytewise(inst, &sink, &cap, "!?");
                fails += expect_write_sequence(&cap, writes, 1, "discard the full punctuation run");
            }
            fails += feed_checked_byte(inst, &sink, &cap, "o");
            fails += expect_write_sequence(&cap, writes, 2, "a rejected colon emits on the first non-slash");
            fails += expect_trace_matches_writes(&cap, "check the first boundary after overflow");
            fails += feed_bytewise(inst, &sink, &cap, "ne:t");
            fails += expect_write_sequence(&cap, writes, 3, "the next colon resolves at the following byte");
            fails += feed_bytewise(inst, &sink, &cap, "wo ");
            fails += expect_write_sequence(&cap, writes, 4, "space emits the last word");
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish attached punctuation");
            fails += expect_write_sequence(&cap, writes, 5, "distinct word budgets after emphasis");
            fails += expect_trace_matches_writes(&cap, "attached truncation preserves the trace");
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    {
        static const struct {
            const char *prefix;
            const char *join;
            const char *suffix;
            size_t limit;
            size_t at_join;
            const char *writes[10];
        } joined[] = {
            {"*abc*", "<", "def> end", 3, 1, {"abc", " ", "end", "\n"}},
            {"*abc*", "[", "x] end", 3, 1, {"abc", " ", "end", "\n"}},
            {"*abc*", "`", "def end", 3, 1, {"abc", " ", "end", "\n"}},
            {"*abc*", "{xyz}*", "ok* end", 4, 1, {"abc", "{", " ", "end", "\n"}},
            {"*abc*", "(xyz)*", "ok* end", 4, 1, {"abc", "(", " ", "end", "\n"}},
            {"*abc*", "<", "https://x>xyz end", 3, 1, {"abc", "https://x", "xyz", " ", "end", "\n"}},
            {"*abc*", "`", "code`xyz end", 3, 1, {"abc", "code", "xyz", " ", "end", "\n"}},
            {"*abc*", "[", "x](url) end", 3, 1, {"abc", "x", " ", "(url)", " ", "end", "\n"}},
            {"*abc*(", "`", "def end", 4, 1, {"abc", "(", " ", "end", "\n"}},
            {"*abc*(", "`", "def end", 8, 1, {"abc", "(`def", " ", "end", "\n"}},
            {"*abc*(", "``", "def`", 10, 1, {"abc", "(``def`", "\n"}},
            {"*abc*(", "`", "", 5, 1, {"abc", "(`", "\n"}},
            {"***https://x/a**\343\200", "\200", "abc* next", 15, 1,
             {"https://x/a", "\343\200\200a", " ", "next", "\n"}},
            {"*https://x/a*\342\200", "\257", "abc next", 15, 0,
             {"https://x/a\342\200\257a", " ", "next", "\n"}},
            {"_ab*", "cd*", "ef_ next", 3, 2, {"ab", "c", " ", "nex", "\n"}},
            {"**ab*", "cd*", "ef** next", 3, 2, {"ab", "c", " ", "nex", "\n"}},
            {"**ab*", "cd*", "ef** next", 2, 1, {"ab", " ", "ne", "\n"}},
            {"_ab**", "cd**", "ef_ next", 5, 2, {"ab", "cd", "e", " ", "next", "\n"}},
            {"**ab*", "cd*", "ef*gh*ij** next", 7, 2, {"ab", "cd", "ef", "g", " ", "next", "\n"}},
            {"_ab*", "cd ", "ef*gh_ next", 3, 2, {"ab", "c", " ", "ef", "g", " ", "nex", "\n"}},
            {"**ab*", "cd ", "ef*gh** next", 3, 2, {"ab", "c", " ", "ef", "g", " ", "nex", "\n"}},
            {"**ab*", "cd*", " ef** next", 3, 2, {"ab", "c", " ", "ef", " ", "nex", "\n"}},
            {"**foo _https://x/a_", "&nbsp;", "end** plain", 4, 3, {"foo", " ", "http", " ", "plai", "\n"}},
            {"**foo _https://x/a_", "\302\240", "end** plain", 4, 3, {"foo", " ", "http", " ", "plai", "\n"}},
            {"**foo _https://x/a_**", "&#160;", "end plain", 4, 3, {"foo", " ", "http", " ", "plai", "\n"}},
            {"**foo _https://x/a_", "&nbsp;", "_end_ ok**", 4, 3, {"foo", " ", "http", " ", "ok", "\n"}},
            {"**foo _https://x/a_", "\302\240", "_end_ ok**", 4, 3, {"foo", " ", "http", " ", "ok", "\n"}},
            {"**foo _https://x/a_", "&quot;", "end** plain", 4, 3, {"foo", " ", "http", " ", "plai", "\n"}},
            {"**foo _https://x/a_", "\"", "end** plain", 4, 3, {"foo", " ", "http", " ", "plai", "\n"}},
            {"label=*https://x/a*", "&nbsp;", "end plain", 4, 1, {"labe", " ", "plai", "\n"}},
            {"label=*https://x/a*", "\302\240", "end plain", 4, 1, {"labe", " ", "plai", "\n"}},
            {"**foo _https://x/a_", "&nbsp;", "end** plain", 13, 3,
             {"foo", " ", "https://x/a", " e", " ", "plain", "\n"}},
            {"**foo _https://x/a_", "\302\240", "end** plain", 13, 3,
             {"foo", " ", "https://x/a", "\302\240", " ", "plain", "\n"}},
            {"**foo _https://x/a_,", "&nbsp;", "end** plain", 13, 3,
             {"foo", " ", "https://x/a,", " ", " ", "plain", "\n"}},
            {"label=*https://x/a*", "&nbsp;", "end plain", 19, 1, {"label=https://x/a", " e", " ", "plain", "\n"}}
        };
        char md[80];

        for (i = 0; i < sizeof(joined) / sizeof(joined[0]); i++) {
            sprintf(md, "%s%s%s", joined[i].prefix, joined[i].join, joined[i].suffix);
            for (count = 0; joined[i].writes[count]; count++) {}
            for (bytewise = 0; bytewise <= 1; bytewise++) {
                memset(&cap, 0, sizeof(cap));
                if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
                fails += expect(mdf_set_word_buffer(inst, joined[i].limit, 1) == MDF_OK, md);
                if (bytewise) {
                    fails += feed_bytewise(inst, &sink, &cap, joined[i].prefix);
                    fails += feed_bytewise(inst, &sink, &cap, joined[i].join);
                    fails += expect_write_sequence(&cap, joined[i].writes, joined[i].at_join, md);
                    fails += expect_trace_matches_writes(&cap, md);
                    fails += feed_bytewise(inst, &sink, &cap, joined[i].suffix);
                } else {
                    fails += expect(mdf_feed(inst, md, strlen(md), &sink) == MDF_OK, md);
                }
                fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, md);
                fails += expect_write_sequence(&cap, joined[i].writes, count, md);
                fails += expect_trace_matches_writes(&cap, md);
                inst->destroy(inst);
                capture_free(&cap);
            }
        }
    }
    return fails;
}

static int test_url_query_decisions(void)
{
    static const char *const urls[] = {
        "https://localhost/path?file=foo:bar.txt", "www.example.com?a=b,c;d",
        "//localhost/path?file=test.txt", "//localhost/path!file=test.txt",
        "GIT://localhost/path?file=test.txt",
        "ftp://example.com/?next=/a/long/path", "git://example.com/!next=/a/long/path",
        "//localhost/path?file=foo:bar.txt", "//localhost/path?file=foo,bar.txt",
        "//localhost/path?file=foo;bar.txt", "//localhost/path?a=b&file=test.txt",
        "https://x.com/?key=1&foo=*.txt", "https://x.com/?foo=*docs",
        "https://x.co/?q=_abc*.txt", "https://x.co/?q=*abc_.txt", "https://x.co/?q=_abc**.txt",
        "//localhost/path?a=b&amp;file=test.txt"
    };
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    mdf *inst;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 8;
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
        const char *writes[2];

        writes[0] = strstr(urls[i], "&amp;") ? "//localhost/path?a=b&file=test.txt" : urls[i];
        writes[1] = "\n";
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
        fails += feed_bytewise(inst, &sink, &cap, urls[i]);
        fails += expect(cap.write_count == 0 && cap.trace_count == 0, "no premature break at URL punctuation");
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        fails += expect_write_sequence(&cap, writes, 1, "URL emits intact at its first word boundary");
        fails += expect_trace_matches_writes(&cap, "live URL trace matches sink");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "URL finishes");
        fails += expect_write_sequence(&cap, writes, 2, "EOF emits only the newline after a decided URL");
        fails += expect_trace_matches_writes(&cap, "URL trace matches sink");
        inst->destroy(inst);
        capture_free(&cap);

        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
        fails += feed_bytewise(inst, &sink, &cap, urls[i]);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish URL without a separator");
        fails += expect_write_sequence(&cap, writes, 2, urls[i]);
        fails += expect_trace_matches_writes(&cap, "EOF URL trace matches sink");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_markup_after_emphasis(void)
{
    static const struct {
        const char *markdown;
        size_t count;
        const char *writes[6];
    } cases[] = {
        {"**foo**([1](bad", 3, {"foo", "([1](bad", "\n"}},
        {"**foo**([1])", 3, {"foo", "([1])", "\n"}},
        {"**foo**([1](url))", 5, {"foo", "(1", " ", "(url))", "\n"}},
        {"**foo**(`x`)", 4, {"foo", "(x", ")", "\n"}},
        {"**A**&**B**", 3, {"A", "&B", "\n"}},
        {"**A**&amp;**B**", 3, {"A", "&B", "\n"}},
        {"**A**&[B](url)", 6, {"A", "&", "B", " ", "(url)", "\n"}},
        {"**A**&`B`", 4, {"A", "&", "B", "\n"}}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    size_t step;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.width = 80;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (step = 1; step <= 16; step *= 4) {
            fails += expect(incremental_capture(&opts, cases[i].markdown, step, &cap) == MDF_OK &&
                            !cap.failed, cases[i].markdown);
            fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count, cases[i].markdown);
            fails += expect_trace_matches_writes(&cap, cases[i].markdown);
            capture_free(&cap);
        }
    }
    memset(&cap, 0, sizeof(cap));
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
    fails += feed_bytewise(inst, &sink, &cap, "**foo**(");
    fails += expect(!cap.write_count && !cap.trace_count, "the parenthesis is still undecided");
    fails += feed_checked_byte(inst, &sink, &cap, "[");
    fails += expect_write_sequence(&cap, cases[0].writes, 1, "the label opener commits the styled prefix");
    fails += feed_bytewise(inst, &sink, &cap, "1](bad");
    fails += expect_write_sequence(&cap, cases[0].writes, 1, "the destination is still undecided");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "recover the link at EOF");
    fails += expect_write_sequence(&cap, cases[0].writes, cases[0].count, "emit only the rejected link");
    fails += expect_trace_matches_writes(&cap, "rejected link trace matches writes");
    inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_url_transitions(void)
{
    static const struct {
        const char *markdown;
        const char *output;
    } cases[] = {
        {"*https://x/a*&nbsp;**next** plain", "https://x/a next plain\n"},
        {"*a*&nbsp;_www.x/a*b*c_ end", "a www.x/a*b*c end\n"},
        {"*a*\302\240_www.x/a*b*c_ end", "a\302\240www.x/a*b*c end\n"},
        {"**a**&#160;__https://x/a*b*c__ end", "a https://x/a*b*c end\n"},
        {"*a*&nbsp;_label_ end", "a label end\n"},
        {"*a*_label_ end", "a_label_ end\n"},
        {"**https://x/a**&#160;next plain", "https://x/a next plain\n"},
        {"*https://x/a*&#xa0;next plain", "https://x/a next plain\n"},
        {"*https://x/a*&#xA0;next plain", "https://x/a next plain\n"},
        {"*https://x/a*&quot; plain", "https://x/a\" plain\n"},
        {"*https://x/a*&q=v* plain", "https://x/a*&q=v plain\n"},
        {"*https://x/a*&amp;b* plain", "https://x/a*&amp;b plain\n"},
        {"*https://x/a*&nb", "https://x/a*&nb\n"},
        {"*https://x/a*&nb next* plain", "https://x/a*&nb next plain\n"},
        {"**foo _https://x/a_&nbsp;end** plain", "foo https://x/a end plain\n"},
        {"*https://x/a*\302\240next plain", "https://x/a\302\240next plain\n"},
        {"*https://x/a*¢b* next", "https://x/a*¢b next\n"},
        {"*https://x/a*€b* next", "https://x/a*€b next\n"},
        {"**https://x/a**[1](ref) plain", "https://x/a1 (ref) plain\n"},
        {"**https://x/a**`code` plain", "https://x/acode plain\n"},
        {"**https://x/a**<https://y> plain", "https://x/ahttps://y plain\n"},
        {"*https://x/?a=*[key]=1* plain", "https://x/?a=*[key]=1 plain\n"},
        {"**https://x/a**[key]=1** plain", "https://x/a**[key]=1 plain\n"},
        {"*foo _https://x/abc_*def_ end*", "foo https://x/abc_*def end\n"},
        {"_foo *https://x/abc*_def* end_", "foo https://x/abc*_def end\n"},
        {"**foo _https://x/abc_*def_ end**", "foo https://x/abc_*def end\n"},
        {"**foo _https://x/abc_**def_ end**", "foo https://x/abc_**def end\n"},
        {"**foo _https://x/abc_**_** tail", "foo https://x/abc_** tail\n"},
        {"*foo _https://x/a*b*c_ end*", "foo https://x/a*b*c end\n"},
        {"**foo *https://x/a*b*c* end**", "foo https://x/a*b*c end\n"},
        {"*foo _https://x/a_b_c_ end*", "foo https://x/a_b_c end\n"},
        {"**foo *https://x/foo*.md* end**", "foo https://x/foo*.md end\n"},
        {"**_https://x/a*b*c_**", "https://x/a*b*c\n"},
        {"https://x/?q=*.txt[link](url) next", "https://x/?q=*.txtlink (url) next\n"},
        {"https://x/_private[docs](dest) next", "https://x/_privatedocs (dest) next\n"},
        {"https://x/?q=*[0][docs](dest) next", "https://x/?q=*[0]docs (dest) next\n"},
        {"**https://x.co/?q=abc[link](url)** next", "https://x.co/?q=abclink (url) next\n"},
        {"**https://x.co/?q=a[b]=1[This **is** a link](url)**", "https://x.co/?q=a[b]=1This is a link (url)\n"},
        {"https://x.co/?q=a[li\\]nk](url)", "https://x.co/?q=ali]nk (url)\n"},
        {"https://x?q=1([docs]oops)", "https://x?q=1([docs]oops)\n"},
        {"https://x?q=1.[This **is** a link](dest)", "https://x?q=1.This is a link (dest)\n"},
        {"https://x?q=*foo*&x=1.[label](broken", "https://x?q=*foo*&x=1.[label](broken\n"},
        {"https://x?q=*foo*&x=1.[label", "https://x?q=*foo*&x=1.[label\n"},
        {"**https://example.com/?file=*.txt** next", "https://example.com/?file=*.txt next\n"},
        {"**https://example.org/R&D/_private** next", "https://example.org/R&D/_private next\n"},
        {"**example**.**com**/path next", "example.com/path next\n"},
        {"https://x.com/?x=1&q=__file_name next", "https://x.com/?x=1&q=__file_name next\n"},
        {"https://x.com/?key=1&q=(wow!)/more next", "https://x.com/?key=1&q=(wow!)/more next\n"},
        {"https://example.org/R&D/_private next", "https://example.org/R&D/_private next\n"},
        {"https://example.org/R&D/_private", "https://example.org/R&D/_private\n"},
        {"https://example.org/*docs more* next", "https://example.org/*docs more* next\n"},
        {"https://x/a*b*/_private next", "https://x/a*b*/_private next\n"},
        {"https://x.com/?key=1&filter=*[0] next", "https://x.com/?key=1&filter=*[0] next\n"},
        {"https://x.com/?key=1&filter=*[0]* next", "https://x.com/?key=1&filter=*[0]* next\n"},
        {"https://x/?q=*abc*&z=_def*.txt next", "https://x/?q=*abc*&z=_def*.txt next\n"},
        {"https://x*y*_1 end", "https://x*y*_1 end\n"},
        {"https://x/?q=*abc*&z=*_*.txt next", "https://x/?q=*abc*&z=*_*.txt next\n"},
        {"https://x/?q=*abc*,*.txt next*", "https://x/?q=*abc*,*.txt next*\n"},
        {"https://x*y*/?q=*.txt next", "https://x*y*/?q=*.txt next\n"},
        {"https://x/?q=*abc*&z=**_b** next", "https://x/?q=*abc*&z=**_b** next\n"},
        {"https://x/?q=*abc*&z=**_b_** next", "https://x/?q=*abc*&z=**_b_** next\n"}
    };
    static const struct {
        const char *markdown;
        const char *writes[7];
        size_t count;
    } blocks[] = {
        {"https://x/a*b*c\n# Title\n", {"https://x/a*b*c", "\n", "#", " ", "Title", "\n"}, 6},
        {"https://x/a*b*c\n> Quote\n", {"https://x/a*b*c", "\n", "\n", ">", " ", "Quote", "\n"}, 7},
        {"https://x/a*b*c\n- item\n", {"https://x/a*b*c", "\n", "\n", "-", " ", "item", "\n"}, 7},
        {"https://x/a*b*c\n```text\ncode\n```\n", {"https://x/a*b*c", "\n", "\n", "code", "\n"}, 5}
    };
    mdf_options opts;
    capture whole;
    capture split;
    size_t i;
    int margin;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    for (margin = 0; margin <= 1; margin++) {
        opts.margin_right = margin;
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            const char *md;

            md = cases[i].markdown;
            fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, md, strlen(md), &whole) == MDF_OK, md);
            fails += expect(incremental_capture(&opts, md, 1, &split) == MDF_OK, md);
            fails += expect_output_equals(&whole, cases[i].output, md);
            fails += expect_capture_writes_equal(&split, &whole, md);
            fails += expect_trace_matches_writes(&whole, md);
            fails += expect_trace_matches_writes(&split, md);
            capture_free(&whole);
            capture_free(&split);
        }
    }

    /* Both feed modes must match the actual block decisions. Agreement
     * between two renders alone would miss a shared boundary regression. */
    opts.margin_right = 0;
    for (i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
        const char *markdown;

        markdown = blocks[i].markdown;
        fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, markdown, strlen(markdown), &whole) == MDF_OK, markdown);
        fails += expect(incremental_capture(&opts, markdown, 1, &split) == MDF_OK, markdown);
        fails += expect_write_sequence(&whole, blocks[i].writes, blocks[i].count, markdown);
        fails += expect_write_sequence(&split, blocks[i].writes, blocks[i].count, markdown);
        fails += expect_trace_matches_writes(&whole, markdown);
        fails += expect_trace_matches_writes(&split, markdown);
        capture_free(&whole);
        capture_free(&split);
    }
    return fails;
}

static int test_unclosed_url_label(void)
{
    static const struct {
        const char *input;
        const char *visible;
    } cases[] = {
        {"*https://host/foo[abc*&", "https://host/foo[abc*&"},
        {"*https://host/foo[abc*&n", "https://host/foo[abc*&n"},
        {"*https://host/foo[abc*.", "https://host/foo[abc."},
        {"*https://host/foo[abc*\\", "https://host/foo[abc*\\"},
        {"*https://host/foo[abc*", "https://host/foo[abc"}
    };
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    mdf *inst;
    size_t i;
    int paragraph;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *writes[] = {NULL, "\n", "\n", "next", "\n"};

        writes[0] = cases[i].visible;
        for (paragraph = 0; paragraph <= 1; paragraph++) {
            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
            fails += feed_bytewise(inst, &sink, &cap, cases[i].input);
            fails += expect(!cap.write_count && !cap.trace_count, "URL label can still become a link");
            if (paragraph) {
                fails += feed_bytewise(inst, &sink, &cap, "\n\n");
                fails += expect_write_sequence(&cap, writes, 1, cases[i].input);
                fails += expect_trace_matches_writes(&cap, "paragraph decides the URL before the next feed");
                fails += feed_bytewise(inst, &sink, &cap, "next");
            }
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish unclosed URL label");
            fails += expect_write_sequence(&cap, writes, paragraph ? 5 : 2, cases[i].input);
            fails += expect_trace_matches_writes(&cap, "unclosed URL label writes match traces");
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_text_around_terminal_url(void)
{
    static const struct {
        const char *input;
        int width;
        const char *rows[12];
        size_t count;
    } cases[] = {
        {"WWW.x\342\200\203abcdefghijklmnopqrst", 11,
         {"  ", "WWW.x\342\200\203abc", "\n", "  ", "defghijkl", "\n", "  ", "mnopqrst"}, 8},
        {"WWW.x\302\240abcdefghijklmnopqrst", 10,
         {"  ", "WWW.x\302\240ab", "\n", "  ", "cdefghij", "\n", "  ", "klmnopqr", "\n", "  ", "st"}, 11},
        {"www.x\342\200\203abcd\302\240https://example.com", 10,
         {"  ", "www.x\342\200\203ab", "\n", "  ", "cd\302\240https://example.com"}, 5},
        {"ftp://x\342\200\203界界界界界", 12,
         {"  ", "ftp://x\342\200\203界", "\n", "  ", "界界界界"}, 5},
        {"abcdefghijklmnop\342\200\203https://a.com", 8,
         {"  ", "abcdef", "\n", "  ", "ghijkl", "\n", "  ", "mnop\342\200\203https://a.com"}, 8},
        {"abcdefghijklmnop\302\240www.example.org\302\240z", 10,
         {"  ", "abcdefgh", "\n", "  ", "ijklmnop", "\n", "  ", "\302\240www.example.org\302\240z"}, 8},
        {"界界界界\342\200\257ftp://host/file", 9,
         {"  ", "界界界", "\n", "  ", "界\342\200\257ftp://host/file"}, 5},
        {"short\302\240https://a.com", 8, {"  ", "short\302\240https://a.com"}, 2},
        {"abcdefghijk&nbsp;https://a.com", 8,
         {"  ", "abcdef", "\n", "  ", "ghijk https://a.com"}, 5}
    };
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    size_t i;
    int spooled;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.margin_left = 2;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char expected[128];
        size_t j;

        opts.width = cases[i].width;
        expected[0] = '\0';
        for (j = 0; j < cases[i].count; j++) strcat(expected, cases[i].rows[j]);
        for (spooled = 0; spooled <= 1; spooled++) {
            mdf *inst;

            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
            if (spooled) fails += expect(mdf_set_word_buffer(inst, 3, 0) == MDF_OK, "split URL cache windows");
            fails += feed_bytewise(inst, &sink, &cap, cases[i].input);
            fails += expect(!cap.write_count && !cap.trace_count, "joined URL awaits its word boundary");
            fails += feed_checked_byte(inst, &sink, &cap, " ");
            if (!spooled) fails += expect_write_sequence(&cap, cases[i].rows, cases[i].count, cases[i].input);
            fails += expect_output_equals(&cap, expected, cases[i].input);
            fails += expect_trace_matches_writes(&cap, cases[i].input);
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, cases[i].input);
            fails += expect_trace_matches_writes(&cap, cases[i].input);
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_url_markers(void)
{
    static const struct {
        const char *input;
        const char *url;
    } cases[] = {
        {"*https://x/a*\341\232\200next", "https://x/a\341\232\200next"},
        {"*https://x/a*\342\200\203next", "https://x/a\342\200\203next"},
        {"*https://x/a*\342\200\257next", "https://x/a\342\200\257next"},
        {"*https://x/a*\342\201\237next", "https://x/a\342\201\237next"},
        {"*https://x/a*\343\200\200next", "https://x/a\343\200\200next"},
        {"*https://x/a*\343\200\201b*", "https://x/a*\343\200\201b"},
        {"see\fhttps://x/a*b*c", "see\fhttps://x/a*b*c"},
        {"see\342\200\203https://x/a*b*c", "see\342\200\203https://x/a*b*c"},
        {"*https://x/a*\302\240next", "https://x/a\302\240next"},
        {"*https://x/a*¢b*", "https://x/a*¢b"},
        {"*https://x/a*€b*", "https://x/a*€b"},
        {"**https://x/a**[key]=1**", "https://x/a**[key]=1"},
        {"**https://example**.com/path", "https://example**.com/path"},
        {"*https://x/a*?!", "https://x/a*?!"},
        {"*https://cdn*.example.com/path*", "https://cdn*.example.com/path"},
        {"**https://example**.com/path**", "https://example**.com/path"},
        {"*https://x/a*.ext*", "https://x/a*.ext"},
        {"*https://x/a*.ext*.", "https://x/a*.ext."},
        {"*https://*.example.com/path*", "https://*.example.com/path"},
        {"*https://a.*.example.com/path*", "https://a.*.example.com/path"},
        {"*https://*.example.com*.", "https://*.example.com."},
        {"see\302\240www.example.com/a*b*c", "see\302\240www.example.com/a*b*c"},
        {"see\302\240https://x/a*b*c", "see\302\240https://x/a*b*c"},
        {"see\302\240https://[::1]/a*b*c", "see\302\240https://[::1]/a*b*c"},
        {"see\302\240here\302\240HTTPS://x/a*b*c", "see\302\240here\302\240HTTPS://x/a*b*c"},
        {"https://x\302\240www.example.com/a*b*c", "https://x\302\240www.example.com/a*b*c"},
        {"*https://example.org/a(*)/b*", "https://example.org/a(*)/b"},
        {"**https://x/a[**]/b**", "https://x/a[**]/b"},
        {"*https://x/a{abc*}/b*", "https://x/a{abc*}/b"},
        {"*https://x/a(*)*", "https://x/a(*)"},
        {"*https://x/a(*)?q=1*", "https://x/a(*)?q=1"},
        {"*https://x/a[*].md*", "https://x/a[*].md"},
        {"*https://x/a((foo*))/b*", "https://x/a((foo*))/b"},
        {"*https://x/a*)", "https://x/a)"},
        {"*https://x/foo*.md*", "https://x/foo*.md"},
        {"**https://x/foo**.md**", "https://x/foo**.md"},
        {"*https://x?q=foo*.txt*", "https://x?q=foo*.txt"},
        {"*www.example.com/foo*.md*", "www.example.com/foo*.md"},
        {"*//localhost/foo*.md*", "//localhost/foo*.md"},
        {"*https://x/*.txt*", "https://x/*.txt"},
        {"**https://x/**.txt**", "https://x/**.txt"},
        {"*https://x/*?foo=1*", "https://x/*?foo=1"},
        {"*https://example.com*.", "https://example.com."},
        {"https://example.com/a*b*c", "https://example.com/a*b*c"},
        {"https://example.com/_foo_", "https://example.com/_foo_"},
        {"https://x*y*/z(*abc*)/xyz", "https://x*y*/z(*abc*)/xyz"},
        {"https://x*y*/z**a**/b", "https://x*y*/z**a**/b"},
        {"https://example.com/?q=*foo*&a[]=1", "https://example.com/?q=*foo*&a[]=1"},
        {"https://x.co/?q=[\\&lt;]", "https://x.co/?q=[&lt;]"},
        {"https://x.co/?q=[\\[text\\]]", "https://x.co/?q=[[text]]"},
        {"https://x.co/?q=[foo[bar]]", "https://x.co/?q=[foo[bar]]"},
        {"https://x.co/?q=[a([b]]", "https://x.co/?q=[a([b]]"},
        {"https://x.co/?q=[a\\[b]]", "https://x.co/?q=[a[b]]"},
        {"https://x.co/?q=[a&[b]]", "https://x.co/?q=[a&[b]]"},
        {"https://x.co/?q=[a&am[b]]", "https://x.co/?q=[a&am[b]]"},
        {"https://x.co/?q=*abc*&b[a([c]]=1", "https://x.co/?q=*abc*&b[a([c]]=1"},
        {"https://x.co/?q=*abc*&b[a&[c]]=1", "https://x.co/?q=*abc*&b[a&[c]]=1"},
        {"https://*a*.com/foo[12345]abc", "https://*a*.com/foo[12345]abc"},
        {"https://*a*.com/foo[12345]abc[0]", "https://*a*.com/foo[12345]abc[0]"},
        {"https://x.co/a*[0]*", "https://x.co/a*[0]*"},
        {"https://x.co/?q=[&lt;]", "https://x.co/?q=[<]"},
        {"https://x.co/?q=[\\\\]", "https://x.co/?q=[\\]"},
        {"https://x.co/?q=[\\*text\\*]", "https://x.co/?q=[*text*]"},
        {"https://x.co/?q=[a\\]b]", "https://x.co/?q=[a]b]"},
        {"https://x.co/?q=*abc*&b[\\&amp;]=1", "https://x.co/?q=*abc*&b[&amp;]=1"},
        {"**https://x.co/?q=[\\\\]**", "https://x.co/?q=[\\]"},
        {"**https://example.com/?q=_docs_**", "https://example.com/?q=_docs_"},
        {"**https://example.com/?q=*docs*&x=1**", "https://example.com/?q=*docs*&x=1"},
        {"**https://x/?q=*docs***", "https://x/?q=*docs*"},
        {"**https://x/_private?q=*docs***", "https://x/_private?q=*docs*"},
        {"**https://x/*.txt?q=_docs_**", "https://x/*.txt?q=_docs_"},
        {"***https://example.org/*./file***", "https://example.org/*./file"},
        {"***https://example.org/*.é***", "https://example.org/*.é"},
        {"***https://example.org/*.c***", "https://example.org/*.c"},
        {"**https://x/*.txt?q=_private**", "https://x/*.txt?q=_private"},
        {"**https://x/_private?q=*.txt**", "https://x/_private?q=*.txt"},
        {"**https://x/*_private**", "https://x/*_private"},
        {"**https://x/_*.txt**", "https://x/_*.txt"},
        {"**https://x/?q=*docs**", "https://x/?q=*docs"},
        {"**https://x/?q=*a*&x=*b***", "https://x/?q=*a*&x=*b*"},
        {"__https://x/?q=_docs_&x=1__", "https://x/?q=_docs_&x=1"},
        {"__https://x/a_file_name__", "https://x/a_file_name"},
        {"**https://x/?q=\\*docs\\***", "https://x/?q=*docs*"},
        {"*https://example.com*\\*", "https://example.com*"},
        {"**https://example.com**\\_", "https://example.com_"},
        {"_https://example.com_\\*", "https://example.com*"},
        {"__https://example.com__\\_", "https://example.com_"},
        {"*https://x/a*\\*b*", "https://x/a**b"},
        {"**https://x/?q=_docs**", "https://x/?q=_docs"},
        {"**https://x/?q=_doc*.txt_**", "https://x/?q=_doc*.txt_"},
        {"**https://x/?q=_doc*.txt**", "https://x/?q=_doc*.txt"},
        {"**https://x/?q=\\_docs\\_**", "https://x/?q=_docs_"},
        {"**https://x/?q=__docs__&p=_more_**", "https://x/?q=__docs__&p=_more_"},
        {"**https://x/a_file_name**", "https://x/a_file_name"},
        {"__https://x/?q=*docs*__", "https://x/?q=*docs*"},
        {"__https://x/?file=*.txt__", "https://x/?file=*.txt"},
        {"https://example.com/?q=*foo*&a[key][0]=1", "https://example.com/?q=*foo*&a[key][0]=1"},
        {"https://example.com/?q=*foo*&a[key]", "https://example.com/?q=*foo*&a[key]"},
        {"https://example.com/?q=*foo*&a[key]=1", "https://example.com/?q=*foo*&a[key]=1"},
        {"https://x.com/?x=1&q=__file_name", "https://x.com/?x=1&q=__file_name"},
        {"https://x.com/?x=1&q=__file_name__", "https://x.com/?x=1&q=__file_name__"},
        {"https://x.com/**file*name", "https://x.com/**file*name"},
        {"https://x.com/**file*_name", "https://x.com/**file*_name"},
        {"https://x.com/___file__name___", "https://x.com/___file__name___"},
        {"https://x.com/?key=1&q=(wow!)/more", "https://x.com/?key=1&q=(wow!)/more"},
        {"https://x.com/?q={wow?}/more", "https://x.com/?q={wow?}/more"},
        {"https://x.com/?q=wow!]/more", "https://x.com/?q=wow!]/more"},
        {"//localhost/_private", "//localhost/_private"},
        {"www.example.org/_private", "www.example.org/_private"},
        {"https://example.org/R&D/_private", "https://example.org/R&D/_private"},
        {"https://example.org/_private", "https://example.org/_private"},
        {"https://example.org/_private_", "https://example.org/_private_"},
        {"https://example.org/_a*.txt", "https://example.org/_a*.txt"},
        {"https://example.org/*[0]", "https://example.org/*[0]"},
        {"https://example.org/*docs", "https://example.org/*docs"},
        {"https://x.com/?filter=*a[0]", "https://x.com/?filter=*a[0]"},
        {"https://x.com/?key=1&filter=*[0]", "https://x.com/?key=1&filter=*[0]"},
        {"https://x.com/?filter=_[0]_", "https://x.com/?filter=_[0]_"},
        {"https://example.com/?x=1&_page=2", "https://example.com/?x=1&_page=2"},
        {"https://x*y*/?x=1&__page=2", "https://x*y*/?x=1&__page=2"},
        {"https://x/?_page=2", "https://x/?_page=2"},
        {"https://example.com/a**_b**", "https://example.com/a**_b**"},
        {"https://example.com/a**_b_c**", "https://example.com/a**_b_c**"},
        {"https://example.com/a**_b_c_**", "https://example.com/a**_b_c_**"},
        {"https://example.com/a**__b__**", "https://example.com/a**__b__**"},
        {"https://example.com/a**__b**/c", "https://example.com/a**__b**/c"},
        {"https://example.com/a**_b_**/c", "https://example.com/a**_b_**/c"},
        {"https://x/_private?q=*docs*", "https://x/_private?q=*docs*"},
        {"https://x/_private?q=**docs**", "https://x/_private?q=**docs**"},
        {"https://x/_private?q=***docs***", "https://x/_private?q=***docs***"},
        {"https://x/_private?q=**a*\\!b**", "https://x/_private?q=**a*!b**"},
        {"https://x/*name_one_two", "https://x/*name_one_two"},
        {"https://x/_private?q=*docs*&p=*more*", "https://x/_private?q=*docs*&p=*more*"},
        {"https://x/*.txt?q=_docs_", "https://x/*.txt?q=_docs_"},
        {"https://x/_private?q=\\*docs\\*", "https://x/_private?q=*docs*"},
        {"https://x/_private?q=**docs*", "https://x/_private?q=**docs*"},
        {"https://x/_private?q=_docs_", "https://x/_private?q=_docs_"},
        {"https://x/_foo*bar_", "https://x/_foo*bar_"},
        {"https://x.co/?q=_abc*.txt", "https://x.co/?q=_abc*.txt"},
        {"https://x.co/?q=_abc**.txt", "https://x.co/?q=_abc**.txt"},
        {"https://x.co/?q=**abc*_.txt", "https://x.co/?q=**abc*_.txt"},
        {"https://x.com/?key=1&foo=*.txt", "https://x.com/?key=1&foo=*.txt"},
        {"https://x.com/?foo=*docs", "https://x.com/?foo=*docs"},
        {"https://x.com/?foo=_docs", "https://x.com/?foo=_docs"},
        {"https://x.com/?foo=**docs*", "https://x.com/?foo=**docs*"},
        {"https://x.com/?key=1&foo=*", "https://x.com/?key=1&foo=*"},
        {"https://x.com/?key=1&foo=_", "https://x.com/?key=1&foo=_"},
        {"https://x.com/?key=1&foo=\\*", "https://x.com/?key=1&foo=*"},
        {"https://x.com/?key=1&foo=\\_", "https://x.com/?key=1&foo=_"},
        {"https://x.com/?key=1&foo=**", "https://x.com/?key=1&foo=**"},
        {"https://x.com/?key=1&foo=\\*abc\\*", "https://x.com/?key=1&foo=*abc*"},
        {"https://x.com/?foo=*", "https://x.com/?foo=*"},
        {"https://example.com/a?foo=1&x=*_*.txt", "https://example.com/a?foo=1&x=*_*.txt"},
        {"https://x.com/?foo=_*_.txt", "https://x.com/?foo=_*_.txt"},
        {"https://x.com/?foo=*__*.txt", "https://x.com/?foo=*__*.txt"},
        {"https://x.com/?foo=*__bar__*.txt", "https://x.com/?foo=*__bar__*.txt"},
        {"https://x.com/?foo=*_bar_*.txt", "https://x.com/?foo=*_bar_*.txt"},
        {"https://x.com/?foo=**_bar_**.txt", "https://x.com/?foo=**_bar_**.txt"},
        {"https://x.com/?key=1&foo=*bar*", "https://x.com/?key=1&foo=*bar*"}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf_token token;
    capture cap;
    mdf *inst;
    size_t i;
    int bytewise;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    memset(&token, 0, sizeof(token));
    token.type = MDF_TOKEN_TEXT;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *writes[] = {NULL, " ", "next_word", "\n"};

        writes[0] = cases[i].url;
        for (bytewise = 0; bytewise <= 1; bytewise++) {
            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
            if (bytewise) fails += feed_bytewise(inst, &sink, &cap, cases[i].input);
            else fails += expect(mdf_feed(inst, cases[i].input, strlen(cases[i].input), &sink) == MDF_OK,
                                 cases[i].input);
            fails += expect(cap.write_count == 0 && cap.trace_count == 0, cases[i].input);
            fails += feed_checked_byte(inst, &sink, &cap, " ");
            fails += expect_write_sequence(&cap, writes, 1, cases[i].input);
            fails += expect_trace_matches_writes(&cap, "URL marker resolved at the space");
            fails += feed_bytewise(inst, &sink, &cap, "next_word");
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish after URL marker");
            fails += expect_write_sequence(&cap, writes, 4, cases[i].input);
            fails += expect_trace_matches_writes(&cap, "URL marker preserves the next word");
            inst->destroy(inst);
            capture_free(&cap);
        }
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
        token.text = cases[i].input;
        token.len = strlen(token.text);
        fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK && !cap.write_count,
                        "token end cannot decide a URL marker");
        token.text = " next_word";
        token.len = strlen(token.text);
        fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK, "manual URL boundary");
        fails += expect_write_sequence(&cap, writes, 1, cases[i].input);
        fails += expect(mdf_finish(inst, &sink) == MDF_OK, "finish manual URL");
        fails += expect_write_sequence(&cap, writes, 4, cases[i].input);
        fails += expect_trace_matches_writes(&cap, "manual URL trace matches sink");
        inst->destroy(inst);
        capture_free(&cap);

        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
        fails += expect(mdf_set_word_buffer(inst, 4, 0) == MDF_OK, "exercise file-backed URL spans");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].input);
        fails += expect(!cap.write_count, "file backing cannot decide a pending URL");
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        fails += expect_output_equals(&cap, cases[i].url, cases[i].input);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish file-backed URL");
        fails += expect_trace_matches_writes(&cap, "file-backed URL writes match traces");
        inst->destroy(inst);
        capture_free(&cap);
    }

    /* The closing ')' decides the adjacent link even if the query was cut. */
    memset(&cap, 0, sizeof(cap));
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
    fails += expect(mdf_set_word_buffer(inst, 8, 1) == MDF_OK, "truncate a URL query");
    fails += feed_bytewise(inst, &sink, &cap, "www.a?q=1.[docs](url");
    fails += expect(!cap.write_count && !cap.trace_count, "query or link still undecided");
    fails += feed_checked_byte(inst, &sink, &cap, ")");
    fails += expect_output_equals(&cap, "www.a?q=docs ", "adjacent label is decided at the link closer");
    fails += expect_trace_matches_writes(&cap, "adjacent label decision matches sink");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish adjacent link after a query");
    fails += expect_output_equals(&cap, "www.a?q=docs (url)\n", "a truncated query keeps an adjacent link");
    fails += expect_trace_matches_writes(&cap, "truncated query and adjacent link traces match");
    inst->destroy(inst);
    capture_free(&cap);

    /* A path cut by the word budget does not become a query. */
    memset(&cap, 0, sizeof(cap));
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
    fails += expect(mdf_set_word_buffer(inst, 8, 1) == MDF_OK, "truncate an ordinary URL path");
    fails += feed_bytewise(inst, &sink, &cap, "www.a/pathlong[docs](url) next");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish adjacent link after a URL");
    fails += expect_output_equals(&cap, "www.a/padocs (url) next\n", "a truncated path keeps an adjacent link");
    fails += expect_trace_matches_writes(&cap, "truncated path and adjacent link traces match");
    inst->destroy(inst);
    capture_free(&cap);

    /* A discarded host byte still separates the scheme from a real link. */
    memset(&cap, 0, sizeof(cap));
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
    fails += expect(mdf_set_word_buffer(inst, 4, 1) == MDF_OK, "discard host and part of scheme");
    fails += feed_bytewise(inst, &sink, &cap, "https://x[a](b) ok");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish link after discarded host");
    fails += expect_output_equals(&cap, "httpa (b) ok\n", "a link after a discarded host remains a link");
    fails += expect_trace_matches_writes(&cap, "link after discarded host traces match");
    inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

/* Cut through the scheme, prefix and first host label. The cut may
 * shorten the URL but cannot give its query another word budget. */
static int test_styled_word_limits(mdf_options opts, const char *markdown, const char *visible)
{
    capture cap;
    mdf_sink sink;
    mdf *inst;
    size_t limit;
    int fails;

    fails = 0;
    opts.width = 80;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (limit = 1; limit <= 8; limit++) {
        size_t kept;

        kept = limit < strlen(visible) ? limit : strlen(visible);
        while (kept && ((unsigned char)visible[kept] & 0xc0) == 0x80) kept--;
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += expect(mdf_set_word_buffer(inst, limit, 1) == MDF_OK, "cut inside a word");
        fails += feed_bytewise(inst, &sink, &cap, markdown);
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        if (cap.out_len != kept || memcmp(cap.out, visible, kept))
            fprintf(stderr, "limit %lu expected %.*s got %.*s\n", (unsigned long)limit, (int)kept, visible,
                    (int)cap.out_len, cap.out ? cap.out : "");
        fails += expect(cap.out_len == kept && !memcmp(cap.out, visible, kept), markdown);
        fails += feed_bytewise(inst, &sink, &cap, "x ");
        fails += expect(cap.out_len == kept + 2 && !memcmp(cap.out + kept, " x", 2), markdown);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish bounded word");
        fails += expect_trace_matches_writes(&cap, markdown);
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_discarded_url_span(mdf_options opts)
{
    static const char *const writes[] = {"http", "\n", "next", "\n"};
    static const char *const ordinary[] = {"a", "b", "c", "d", "e", "f", "\n", "g", "h", "\n"};
    static const char *const partial[] = {"h", "t", "t", "p", "s", ":", "\n", "/", "\n"};
    static const char *const retained[] = {"https://", "\n"};
    static const struct {
        const char *input;
        size_t limit;
        const char *const *expected;
        size_t count;
    } cases[] = {
        {"abcdefghijk\302\240www.x", 8, ordinary, 9},
        {"abcdefghijk&nbsp;https://x", 8, ordinary, 9},
        {"abcdefghijk\302\240www.x\302\240end", 8, ordinary, 9},
        {"abcdefghijk\302\240https://x?a*b*", 8, ordinary, 9},
        {"https://x\302\240end", 7, partial, 8},
        {"https://x\302\240end", 8, retained, 1}
    };
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    memset(&cap, 0, sizeof(cap));
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
    fails += expect(mdf_set_word_buffer(inst, 4, 1) == MDF_OK, "cut before URL prefix completes");
    fails += feed_bytewise(inst, &sink, &cap, "https:/");
    fails += expect(!cap.write_count && !cap.trace_count, "first slash leaves the scheme undecided");
    fails += feed_checked_byte(inst, &sink, &cap, "/");
    fails += expect(!cap.write_count && !cap.trace_count, "second slash confirms the URL, not its boundary");
    fails += feed_bytewise(inst, &sink, &cap, "*foo.org/abc ");
    fails += expect_write_sequence(&cap, writes, 1, "discarded span cannot restart the URL budget");
    fails += expect_trace_matches_writes(&cap, "only the retained prefix has a trace");
    fails += feed_bytewise(inst, &sink, &cap, "next ");
    fails += expect_write_sequence(&cap, writes, 3, "next word gets a fresh budget at its boundary");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish after discarded URL span");
    fails += expect_write_sequence(&cap, writes, 4, "discarded span never emits again");
    fails += expect_trace_matches_writes(&cap, "discarded URL span traces match writes");
    inst->destroy(inst);
    capture_free(&cap);
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += expect(mdf_set_word_buffer(inst, cases[i].limit, 1) == MDF_OK, "bound visible word");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].input);
        fails += expect(!cap.write_count && !cap.trace_count, "discarded syntax cannot commit the word");
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        fails += expect_write_sequence(&cap, cases[i].expected, cases[i].count, cases[i].input);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, cases[i].input);
        fails += expect_write_sequence(&cap, cases[i].expected, cases[i].count + 1, cases[i].input);
        fails += expect_trace_matches_writes(&cap, cases[i].input);
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

/* Move literal markers across the host, path and query after a recognized prefix.
 * The visible URL and the actual writes must survive input fragmentation. */
static int test_url_span_placements(void)
{
    static const char *const urls[] = {
        "https://x/?q=foo&a[]=1", "https://x/?a[key]=1",
        "https://x/?foo=1&_page=2", "https://xy/?_page=2",
        "https://[2001:db8::1]/path", "//[::1]:8000/path", "https://xy/a?foo=1&foo_bar=abc",
        "https://localhost/path", "https://x/z(abc)/xyz", "http://example.com/abc/xyz",
        "www.example.com", "//localhost", "//localhost/path?file=test.txt", "//localhost/path!file=test.txt",
        "//localhost/a?b&c=d.xyz", "https://localhost?foo", "www.example.com?foo",
        "//test?foo", "www.example.com/path?foo", "https://example.com?foo"
    };
    mdf_options opts;
    capture whole;
    capture split;
    char markdown[64];
    size_t i;
    size_t start;
    size_t end;
    size_t len;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.width = 6;
    fails += test_discarded_url_span(opts);
    fails += test_styled_word_limits(opts, "https://[::1](x)", "https://[::1](x)");
    fails += test_styled_word_limits(opts, "*HTTPS://[::1](x)*", "HTTPS://[::1](x)");
    fails += test_styled_word_limits(opts, "http://[::1](x)", "http://[::1](x)");
    fails += test_styled_word_limits(opts, "ftp://[::1](x)", "ftp://[::1](x)");
    fails += test_styled_word_limits(opts, "git://[::1](x)", "git://[::1](x)");
    fails += test_styled_word_limits(opts, "//[::1](x)", "//[::1](x)");
    fails += test_styled_word_limits(opts, "*abc*<def>", "abc<def>");
    fails += test_styled_word_limits(opts, "*abc*[x]", "abc[x]");
    fails += test_styled_word_limits(opts, "*abc*[x]z", "abc[x]z");
    fails += test_styled_word_limits(opts, "*abcd[0][1][2]*", "abcd[0][1][2]");
    fails += test_styled_word_limits(opts, "*abcd\\[0\\]\\[1\\]*", "abcd[0][1]");
    fails += test_styled_word_limits(opts, "a*bcd[0][1][2]*", "abcd[0][1][2]");
    fails += test_styled_word_limits(opts, "**ab[0]<tag>[1]**", "ab[0]<tag>[1]");
    fails += test_styled_word_limits(opts, "*abc*([x]z", "abc([x]z");
    fails += test_styled_word_limits(opts, "*abc*{xyz}*ok*", "abc{xyz}ok");
    fails += test_styled_word_limits(opts, "(**_hi_**)", "(hi)");
    fails += test_styled_word_limits(opts, "(*abcd*)", "(abcd)");
    fails += test_styled_word_limits(opts, "\\(*abcd*)", "(abcd)");
    fails += test_styled_word_limits(opts, "\\[**abcd**]", "[abcd]");
    fails += test_styled_word_limits(opts, "{_abcd_}", "{abcd}");
    fails += test_styled_word_limits(opts, "\\{\\(**界ab**)}", "{(界ab)}");
    fails += test_styled_word_limits(opts, "a(__*hi*__)", "a(hi)");
    fails += test_styled_word_limits(opts, "*abc*(xyz)*ok*", "abc(xyz)ok");
    fails += test_styled_word_limits(opts, "**a*b*c**defg", "abcdefg");
    fails += test_styled_word_limits(opts, "**a*b*c**!", "abc!");
    fails += test_styled_word_limits(opts, "__snake_case__", "snake_case");
    fails += test_styled_word_limits(opts, "a_b-**_foo_**", "a_b-foo");
    fails += test_styled_word_limits(opts, "snake_case-**_foo_**", "snake_case-foo");
    fails += test_styled_word_limits(opts, "file\\*name-__*foo*__", "file*name-foo");
    fails += test_styled_word_limits(opts, "*snake_case-(_foo_)*", "snake_case-(foo)");
    fails += test_styled_word_limits(opts, "__foo_.txt__", "foo_.txt");
    fails += test_styled_word_limits(opts, "__β_.txt__", "β_.txt");
    fails += test_styled_word_limits(opts, "_c_suffix", "csuffix");
    fails += test_styled_word_limits(opts, "**a**é界x", "aé界x");
    fails += test_styled_word_limits(opts, "a**😀**xyz", "a😀xyz");
    fails += test_styled_word_limits(opts, "**a**é*x*", "aéx");
    fails += test_styled_word_limits(opts, "_foo__β__baz_", "foo__β__baz");
    fails += test_styled_word_limits(opts, "**_foo__bar__baz_**", "foo__bar__baz");
    fails += test_styled_word_limits(opts, "**_foo___bar_**", "foo___bar");
    fails += test_styled_word_limits(opts, "**_foo________bar_**", "foo________bar");
    fails += test_styled_word_limits(opts, "__*src/*.c*__", "src/*.c");
    fails += test_styled_word_limits(opts, "__*2*3=6*__", "2*3=6");
    fails += test_styled_word_limits(opts, "__*v2*3__", "v23");
    fails += test_styled_word_limits(opts, "__*v2.4*3__", "v2.43");
    fails += test_styled_word_limits(opts, "__*x=12*3*__", "x=12*3");
    fails += test_styled_word_limits(opts, "___abc_123_def___", "abc_123_def");
    fails += test_styled_word_limits(opts, "**Note:***important*", "Note:important");
    fails += test_styled_word_limits(opts, "**Note:****bold**", "Note:bold");
    fails += test_styled_word_limits(opts, "*C:\\temp*", "C:\\temp");
    fails += test_styled_word_limits(opts, "**C:\\\\temp**", "C:\\temp");
    fails += test_styled_word_limits(opts, "*C:\\tmp\\*xy*", "C:\\tmp*xy");
    fails += test_styled_word_limits(opts, "a**_ab_**", "aab");
    fails += test_styled_word_limits(opts, "a**_ab_**cdefg", "aabcdefg");
    fails += test_styled_word_limits(opts, "a**_ab**", "a_ab");
    fails += test_styled_word_limits(opts, "a**_ab\\_**", "a_ab_");
    fails += test_styled_word_limits(opts, "a**\\_ab\\_**", "a_ab_");
    fails += test_styled_word_limits(opts, "a**_ab_cd_**", "aab_cd");
    fails += test_styled_word_limits(opts, "a**_ab_!**", "aab!");
    fails += test_styled_word_limits(opts, "a**__ab__**", "a_ab_");
    fails += test_styled_word_limits(opts, "**https://example.com/a*b*c**", "https://example.com/a*b*c");
    fails += test_styled_word_limits(opts, "*http://example.com/_foo_*", "http://example.com/_foo_");
    for (i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
        len = strlen(urls[i]);
        if (len + 4 > sizeof(markdown)) return 1;
        start = !strncmp(urls[i], "www.", 4) ? 4 : (size_t)(strstr(urls[i], "//") - urls[i]) + 2;
        for (; start < len; start++) {
            for (end = start + 1; end <= len; end++) {
                memcpy(markdown, urls[i], start);
                markdown[start] = '*';
                memcpy(markdown + start + 1, urls[i] + start, end - start);
                markdown[end + 1] = '*';
                memcpy(markdown + end + 2, urls[i] + end, len - end);
                markdown[len + 2] = '\n';
                markdown[len + 3] = '\0';
                fails += expect(incremental_capture(&opts, markdown, len + 3, &whole) == MDF_OK &&
                                !whole.failed && whole.out_len == len + 3 &&
                                memcmp(whole.out, markdown, len + 3) == 0, markdown);
                fails += expect(incremental_capture(&opts, markdown, 1, &split) == MDF_OK &&
                                !split.failed, markdown);
                fails += expect_trace_matches_writes(&whole, markdown);
                fails += expect_trace_matches_writes(&split, markdown);
                fails += expect_capture_writes_equal(&split, &whole, markdown);
                capture_free(&whole);
                capture_free(&split);
                opts.ansi_mode = MDF_ANSI_ON;
                fails += expect(incremental_capture(&opts, markdown, 1, &split) == MDF_OK &&
                                !split.failed && split.out_len == len + 3 &&
                                memcmp(split.out, markdown, len + 3) == 0, markdown);
                fails += expect_trace_matches_writes(&split, markdown);
                capture_free(&split);
                opts.ansi_mode = MDF_ANSI_OFF;
                if (strstr(urls[i], "?foo") || strchr(urls[i], '[')) {
                    markdown[len + 2] = '\0';
                    fails += test_styled_word_limits(opts, markdown, markdown);
                }
            }
        }
    }
    return fails;
}

static int test_bare_and_explicit_addresses(void)
{
    static const char *const inputs[] = {
        "https://x/a*b*c", "<https://x/a*b*c>", "[This **is** a link](https://x/a*b*c)",
        "https://x/a*b*c?"
    };
    mdf_options opts;
    capture whole;
    capture split;
    size_t i;
    int osc8;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.ansi_mode = MDF_ANSI_ON;
    for (osc8 = 0; osc8 <= 1; osc8++) {
        opts.osc8 = osc8;
        for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
            fails += expect(incremental_capture(&opts, inputs[i], strlen(inputs[i]), &whole) == MDF_OK, inputs[i]);
            fails += expect(incremental_capture(&opts, inputs[i], 1, &split) == MDF_OK, inputs[i]);
            fails += expect_capture_writes_equal(&split, &whole, inputs[i]);
            fails += expect_trace_matches_writes(&whole, inputs[i]);
            fails += expect_trace_matches_writes(&split, inputs[i]);
            fails += expect_contains(split.out, "https://x/a*b*c", "address bytes survive inline styling");
            if (i == 0) fails += expect_output_equals(&split, "https://x/a*b*c\n", "a bare address stays plain");
            else if (i == 3) fails += expect_output_equals(&split, "https://x/a*b*c?\n", "preserve an empty query");
            else if (osc8) fails += expect_contains(split.out, "\033]8;;https://x/a*b*c\033\\", "explicit OSC8 target");
            if (i == 2) fails += expect_contains(split.out, "\033[1m\033[1;37mis", "the label retains bold emphasis");
            capture_free(&split);
            capture_free(&whole);
        }
    }
    return fails;
}

static int test_styled_url_boundaries(void)
{
    static const struct {
        const char *pending;
        const char *decision;
        const char *rest;
        const char *writes[7];
        size_t count;
    } cases[] = {
        {"**https://example.org/search?q=report_2026***", " ", "next",
         {"\033[1m\033[1;37mhttps://example.org/search?q=report_2026*\033[0m", " ", "next", "\n"}, 4},
        {"*https://en.wikipedia.org/wiki/C_(programming_language)*", " ", "next",
         {"\033[3m\033[34mhttps://en.wikipedia.org/wiki/C_(programming_language)\033[0m", " ", "next", "\n"}, 4},
        {"***https://x/a**", " ", "end*",
         {"\033[1m\033[3m\033[1;35mhttps://x/a", "\033[0m\033[3m\033[34m ", "end", "\033[0m", "\n"}, 5},
        {"*https://x/a*\342\200\250", "*", "*next**",
         {"\033[3m\033[34mhttps://x/a\033[0m\342\200\250", "\033[1m\033[1;37mnext", "\033[0m", "\n"}, 4},
        {"*https://x/a*\342\200\251", "*", "*next**",
         {"\033[3m\033[34mhttps://x/a\033[0m\342\200\251", "\033[1m\033[1;37mnext", "\033[0m", "\n"}, 4},
        {"*https://x/a*\302\205", "*", "*next**",
         {"\033[3m\033[34mhttps://x/a\033[0m\302\205", "\033[1m\033[1;37mnext", "\033[0m", "\n"}, 4},
        {"**https://x/a**.", " ", "end",
         {"\033[1m\033[1;37mhttps://x/a\033[0m.", " ", "end", "\n"}, 4},
        {"*https://x/a*.ext*,", " ", "end",
         {"\033[3m\033[34mhttps://x/a*.ext\033[0m,", " ", "end", "\n"}, 4},
        {"**https://x/a**[1]", "(", "ref) plain",
         {"\033[1m\033[1;37mhttps://x/a\033[0m", "\033[4m\033[1;34m1", "\033[0m ",
          "(\033[90mref\033[0m)", " ", "plain", "\n"}, 7},
        {"**https://x/a**", "`", "code` plain",
         {"\033[1m\033[1;37mhttps://x/a\033[0m", "\033[35mcode", "\033[0m ", "plain", "\n"}, 5},
        {"**https://x/a**[key]=1**", " ", "plain",
         {"\033[1m\033[1;37mhttps://x/a**[key]=1\033[0m", " ", "plain", "\n"}, 4},
        {"*https://x/a*\302\240next", " ", "plain",
         {"\033[3m\033[34mhttps://x/a\033[0m\302\240next", " ", "plain", "\n"}, 4}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += feed_bytewise(inst, &sink, &cap, cases[i].pending);
        fails += expect(!cap.write_count && !cap.trace_count, cases[i].pending);
        fails += feed_checked_byte(inst, &sink, &cap, cases[i].decision);
        fails += expect_write_sequence(&cap, cases[i].writes, 1, cases[i].pending);
        fails += expect_trace_matches_writes(&cap, cases[i].pending);
        fails += feed_bytewise(inst, &sink, &cap, cases[i].rest);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, cases[i].pending);
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count, cases[i].pending);
        fails += expect_trace_matches_writes(&cap, cases[i].pending);
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_nested_url_markers(mdf_options *opts)
{
    static const char *const styles[] = {"*", "_", "**", "__"};
    static const char *const markers[] = {
        "*", "_", "*_", "_*", "***", "___", "__*", "**_", "*__", "_**",
        "*_*", "_*_", "__**", "**__", "*.*", "(*)", "[*]", "*.md", "**/a", "_*?q=1",
        "*。b", "_，x", "**…/", "*界", "_𐄀x"
    };
    char url[48];
    char markdown[96];
    const char *joined[] = {"foo", " ", NULL, " ", "tail", "\n"};
    const char *separate[] = {"foo", " ", NULL, " ", "then", " ", "tail", "\n"};
    capture cap;
    size_t i;
    size_t j;
    size_t k;
    int split;
    int fails;

    fails = 0;
    /* Unsupported delimiter mixtures do not promise a particular style
     * or repaired closing run. Literal path bytes must stay in order. */
    fails += expect(incremental_capture(opts, "_a *b _https://x/_*__/a_*_ end", 1, &cap) == MDF_OK,
                    "mixed marker fallback completes");
    fails += expect_contains(cap.out, "/_*__/a", "literal marker order survives a rejected closer");
    fails += expect_trace_matches_writes(&cap, "mixed marker fallback trace");
    capture_free(&cap);
    joined[2] = separate[2] = url;
    for (i = 0; i < sizeof(styles) / sizeof(styles[0]); i++) {
        for (j = 0; j < sizeof(styles) / sizeof(styles[0]); j++) {
            if (i == j) continue;
            for (k = 0; k < sizeof(markers) / sizeof(markers[0]); k++) {
                sprintf(url, "https://x/a%sb", markers[k]);
                for (split = 0; split <= 1; split++) {
                    sprintf(markdown, "%sfoo %s%s%s%s%s tail", styles[i], styles[j], url,
                            styles[j], split ? " then" : "", styles[i]);
                    fails += expect(incremental_capture(opts, markdown, 1, &cap) == MDF_OK, markdown);
                    fails += expect_write_sequence(&cap, split ? separate : joined, split ? 8 : 6, markdown);
                    fails += expect_trace_matches_writes(&cap, markdown);
                    capture_free(&cap);
                }
            }
        }
    }
    return fails;
}

static int test_nested_url_boundary(void)
{
    static const char *const writes[] = {"foo", " ", "https://x/a*b*c", " ", "end", "\n"};
    static const struct {
        const char *outer;
        const char *address;
        const char *tail;
    } cases[] = {
        {"*foo ", "_https://x/a*b*c_", " end*"},
        {"*foo ", "_https://x/a*b*c", " end_*"},
        {"*foo ", "**https://x/a*b*c***", " end"},
        {"**foo ", "*https://x/a*b*c***", " end"},
        {"__foo ", "_https://x/a*b*c___", " end"},
        {"_foo ", "__https://x/a*b*c___", " end"},
        {"*foo ", "_https://x/a*b*c_*", " end"},
        {"**foo ", "_https://x/a*b*c_**", " end"},
        {"__foo ", "*https://x/a*b*c*__", " end"}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *p;

        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += feed_bytewise(inst, &sink, &cap, cases[i].outer);
        fails += expect_write_sequence(&cap, writes, 1, "outer word emits at the first space");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].address);
        p = cases[i].tail;
        fails += expect_write_sequence(&cap, writes, 1, "separator and nested URL wait for the boundary");
        fails += feed_checked_byte(inst, &sink, &cap, p++);
        fails += expect_write_sequence(&cap, writes, 3, "space commits address even inside an open style");
        fails += expect_trace_matches_writes(&cap, "nested URL trace agrees at the deciding byte");
        fails += feed_bytewise(inst, &sink, &cap, p);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish nested address");
        fails += expect_write_sequence(&cap, writes, 6, "resume text after the nested address");
        fails += expect_trace_matches_writes(&cap, "nested address emissions match writes");
        inst->destroy(inst);
        capture_free(&cap);
    }
    fails += test_nested_url_markers(&opts);
    for (i = 16; i <= 21; i++) {
        int styled;
        const char *expected;

        opts.width = (int)i;
        opts.margin_right = 1;
        expected = i < 19 ? "See url\nwww.a.com. and\nend\n" : "See url www.a.com.\nand end\n";
        for (styled = 0; styled <= 1; styled++) {
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            fails += check_line_boundary(&opts, "See *url **www.a.com**. and* end", expected);
            fails += check_line_boundary(&opts, "See **url _www.a.com_. and** end", expected);
            fails += check_line_boundary(&opts, "See *url **ftp://a/t**. and* end",
                                         i == 16 ? "See url ftp://\na/t. and end\n" :
                                         i < 19 ? "See url ftp://a/\nt. and end\n" :
                                         "See url ftp://a/t.\nand end\n");
        }
    }
    return fails;
}

static int test_attached_url_decisions(int styled)
{
    static const char *const writes[] = {"https://x*y*/z**a**/b", " ", "next", "\n"};
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    int fails;

    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.width = 14;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK)
        return expect(0, "attached URL renderer creates");
    fails = feed_bytewise(inst, &sink, &cap, "https://x*y*/z*");
    fails += expect(!cap.write_count && !cap.trace_count, "literal markers do not split the URL");
    fails += expect_trace_matches_writes(&cap, "first URL span trace matches the sink");
    fails += feed_bytewise(inst, &sink, &cap, "*a**/b ");
    fails += expect_write_sequence(&cap, writes, 1, "space commits the URL without a hard wrap");
    fails += expect_trace_matches_writes(&cap, "completed URL traces match the sink");
    fails += feed_bytewise(inst, &sink, &cap, "next\n");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "attached URL stream finishes");
    fails += expect_write_sequence(&cap, writes, 4, "ordinary text resumes after terminal autowrap");
    fails += expect_trace_matches_writes(&cap, "finished URL traces match the sink");
    inst->destroy(inst);
    capture_free(&cap);

    return fails;
}

static int test_attached_emphasis_left_margin(void)
{
    static const struct {
        const char *markdown;
        int width;
        size_t count;
        const char *writes[11];
    } cases[] = {
        {"ax*text*\n", 7, 7, {"  ", "ax", "\n", "  ", "\033[3m\033[34mtext", "\033[0m", "\n"}},
        {"ax*text*\n", 8, 4, {"  ", "ax\033[3m\033[34mtext", "\033[0m", "\n"}},
        {"ax*text next*\n", 7, 11, {"  ", "ax", "\n", "  ", "\033[3m\033[34mtext", "\033[0m", "\n",
                                    "  ", "\033[3m\033[34mnext", "\033[0m", "\n"}},
        {"ax*text next*\n", 8, 8, {"  ", "ax\033[3m\033[34mtext", "\033[0m", "\n",
                                   "  ", "\033[3m\033[34mnext", "\033[0m", "\n"}},
        {"https://example.com/*docs* next\n", 11, 5,
         {"  ", "https://example.com/*docs*", " ", "next", "\n"}},
        {"https://example.com/*docs more* next\n", 11, 8,
         {"  ", "https://example.com/*docs", " ", "more*", "\n", "  ", "next", "\n"}},
        {"https://x*y*/z ok\n", 13, 5,
         {"  ", "https://x*y*/z", " ", "ok", "\n"}},
        {"https://x*y*/z**a**/b*c*/d ok\n", 14, 6,
         {"  ", "https://x*y*/z**a**/b*c*/d", "\n", "  ", "ok", "\n"}},
        {"https://x*y*/z_1?a&amp;b ok\n", 13, 5,
         {"  ", "https://x*y*/z_1?a&b", " ", "ok", "\n"}},
        {"https://x/?q=*docs more* next\n", 80, 7,
         {"  ", "https://x/?q=*docs", " ", "more*", " ", "next", "\n"}},
        {"https://x/?q=**docs more** next\n", 80, 7,
         {"  ", "https://x/?q=**docs", " ", "more**", " ", "next", "\n"}},
        {"https://x/?q=*docs next\n", 80, 5,
         {"  ", "https://x/?q=*docs", " ", "next", "\n"}},
        {"https://x*y*/?q=*.txt", 10, 3,
         {"  ", "https://x*y*/?q=*.txt", "\n"}},
        {"https://x/?q=*y*&k=*.txt", 10, 3,
         {"  ", "https://x/?q=*y*&k=*.txt", "\n"}},
        {"https://x*y*/z?e=1&x", 13, 3,
         {"  ", "https://x*y*/z?e=1&x", "\n"}},
        {"https://x**_y**/z\n", 13, 3,
         {"  ", "https://x**_y**/z", "\n"}},
        {"https://x**_y_**/z\n", 13, 3,
         {"  ", "https://x**_y_**/z", "\n"}},
        {"https://x*y*//example.com/(界界界界界界界界界界界界界界界界界界界界界界界界界界界界界界界界) ok\n", 59, 5,
         {"  ", "https://x*y*//example.com/(界界界界界界界界界界界界界界界界界界界界界界界界界界界界界界界界)",
          " ", "ok", "\n"}},
        {"https://x*y*/z(`code`) tail\n", 80, 7,
         {"  ", "https://x*y*/z", "(\033[35mcode",
          "\033[0m)", " ", "tail", "\n"}},
        {"https://x*y*/z(", 80, 3,
         {"  ", "https://x*y*/z(", "\n"}},
    };
    static const size_t fragments[] = {1, 7, 4096};
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mdf_options opts;
        capture cap;

        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.width = cases[i].width;
        opts.margin_left = 2;
        opts.osc8 = 0;
        for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
            fails += expect(incremental_capture(&opts, cases[i].markdown, fragments[j], &cap) == MDF_OK &&
                            !cap.failed, "attached emphasis renders with a left margin");
            fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count,
                                            cases[i].markdown);
            fails += expect_trace_matches_writes(&cap, "attached emphasis margin traces match sink writes");
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_attached_urls_in_quotes(void)
{
    static const struct {
        const char *markdown;
        const char *theme;
        int width;
        int margin;
        size_t count;
        const char *writes[11];
    } cases[] = {
        {"# see \"**https://example.com**\" next", "", 80, 0, 11,
         {"\033[1;32m#", " ", "\033[0m", "\033[1;32msee", " ",
          "\"\033[1;32m\033[1m\033[1;37mhttps://example.com", "\033[0m\033[1;32m\"", " ", "next", "\033[0m", "\n"}},
        {"See https://example.com now", NULL, 11, 2, 9,
         {"  ", "See", "\n", "  ", "https://example.com", "\n", "  ", "now", "\n"}},
        {"abc https://a next word", NULL, 12, 2, 10,
         {"  ", "abc", " ", "https://a", " ", "next", "\n", "  ", "word", "\n"}},
        {"> https://x*y*/z next\n", NULL, 13, 1, 7,
         {" ", ">", " ", "https://x*y*/z", " ", "next", "\n"}},
        {"> https://long*y more* next\n", NULL, 13, 1, 11,
         {" ", ">", " ", "https://long*y", " ", "more*", "\n", " ", "> ", "next", "\n"}},
        {"> see \"**https://example.com**\" next", "monokai-vibrant", 80, 0, 11,
         {"\033[38;5;240m>", "\033[0m", " ", "\033[38;5;186msee", " ",
          "\"\033[1m\033[1;38;5;229mhttps://example.com", "\033[0m\033[38;5;186m\"", " ", "next", "\033[0m", "\n"}},
        {"> Intro https://x*y*/z next\n", "monokai-vibrant", 80, 0, 10,
         {"\033[38;5;240m>", "\033[0m", " ", "\033[38;5;186mIntro", " ",
          "https://x*y*/z", " ", "next", "\033[0m", "\n"}},
    };
    static const size_t fragments[] = {1, 7, 4096};
    mdf_options opts;
    capture cap;
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mdf_options_init(&opts);
        opts.ansi_mode = cases[i].theme == NULL ? MDF_ANSI_OFF : MDF_ANSI_ON;
        opts.theme_name = cases[i].theme;
        opts.width = cases[i].width;
        opts.margin_left = cases[i].margin;
        opts.osc8 = 0;
        for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
            fails += expect(incremental_capture(&opts, cases[i].markdown, fragments[j], &cap) == MDF_OK &&
                            !cap.failed, "attached URL renders inside a quote");
            fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count,
                                            "quoted URL keeps its separator and restores quote styling");
            fails += expect_trace_matches_writes(&cap, "quoted URL traces match sink writes");
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_attached_word_storage_decisions(void)
{
    static const char *const ssh[] = {"ssh://example.org/xyz", " ", "hi", "\n"};
    static const char *const ssh_period[] = {"\033[4m\033[1;34mssh://example.org/xy\033[0m.", " ", "hi", "\n"};
    static const char *const bare_ssh[] = {"ssh:", "\n", "//example.org/xyz", " ", "hi", "\n"};
    static const char *const nested_list[] = {"-", " ", "http://x.", " ", "next", "\n"};
    static const char *const styled_list[] = {
        "\033[36m-", "\033[0m", " ", "\033[0m\033[1m\033[3m\033[1;35mhttp://x", "\033[0m.", " ", "next", "\n"
    };
    static const char *const styled_list_spooled[] = {
        "\033[36m-", "\033[0m", " ", "\033[0m\033[1m\033[3m\033[1;35mhttp", "://x", "\033[0m.", " ", "next", "\n"
    };
    static const char *const styled_midline[] = {
        "Word", " ", "\033[0m\033[1m\033[3m\033[1;35mhttp://x", "\033[0m.", " ", "next", "\n"
    };
    static const char *const styled_wrap[] = {
        "Word", "\033[0m", "\n", "\033[1m\033[3m\033[1;35mhttp://x", "\033[0m.", "\n", "next", "\n"
    };
    static const char *const nested_paren[] = {"Check", " ", "(", "this", " ", "point)", "\n"};
    static const char *const nested_first[] = {"(", "this", " ", "point)", "\n"};
    static const char *const nested_brace[] = {
        "\033[3m\033[34mCheck", " ", "{", "\033[0m\033[1m\033[3m\033[1;35mthis",
        "\033[0m\033[3m\033[34m ", "point}", "\033[0m", "\n"
    };
    static const char *const nested_url[] = {"See https://x/a", " ", "end", "\n"};
    static const char *const nested_styled[] = {"See \033[1m\033[3m\033[1;35mhttps://x/a", "\033[0m ", "end", "\n"};
    static const char *const nested_file[] = {"See ", "\033[1m\033[3m\033[1;35mhttps://x/a", "\033[0m ", "end", "\n"};
    static const char *const nested_path[] = {"See https://x/a_**/b_c.", " ", "end", "\n"};
    static const char *const nested_resume[] = {"See https://x/a", " ", "then", " ", "end", "\n"};
    static const char terminal[] = "https://x.co/*abc*/def\n";
    static const char *const adjacent_words[] = {"here", " ", "ABCDb", "\n", "yzabcdef", "\n", "more", " ", "end", "\n"};
    static const char *const adjacent_words_file[] = {"here", " ", "ABCDb", "\n", "yzabc", "def", "\n", "more", " ", "end", "\n"};
    static const char *const comparison[] = {"x", "<42", " ", "is", " ", "true", "\n"};
    static const char *const less_eof[] = {"x", "<42", "\n"};
    static const char *const strong_link[] = {"a", "https://example.com", " ", "next", "\n"};
    static const char *const linked_end[] = {"a", "https://example.com", "\n"};
    static const char *const comparison_span[] = {"a<42>", " ", "next", "\n"};
    static const char *const less_link[] = {"x", "https://example.com", " ", "next", "\n"};
    static const char *const quoted_file[] = {"\"", "\033[1m\033[1;37mhttps://example.com", "\033[0m\"", "\n"};
    static const char *const literal_path[] = {"https://example.org/R&D/_private", " ", "next", "\n"};
    static const char *const bracket_query[] = {"https://x.com/?key=1&filter=*[0]", " ", "next", "\n"};
    static const char *const terminal_memory[] = {"https://x.co/*abc*/def", "\n"};
    static const char *const leading_domain[] = {"\033[1m\033[1;37mhttps://example.com/path\033[0m", "\n"};
    static const char *const terminal_file[] = {"http", "s://", "x.co", "/*ab", "c*/d", "ef", "\n"};
    static const char heading[] = "# https://*a*/b next\n";
    static const char *const memory_writes[] = {
        "\033[1;32m#", " ", "\033[0m",
        "\033[1;32mhttps://*a*/b",
        " ", "next", "\033[0m", "\n"
    };
    static const char *const file_writes[] = {
        "\033[1;32m#", " ", "\033[0m",
        "\033[1;32mhttps:/", "/*a*/b",
        " ", "next", "\033[0m", "\n"
    };
    static const char heading_end[] = "# https://x*y* next\n";
    static const char *const heading_end_memory[] = {
        "\033[1;32m#", " ", "\033[0m",
        "\033[1;32mhttps://x*y*",
        " ", "next", "\033[0m", "\n"
    };
    static const char *const heading_end_file[] = {
        "\033[1;32m#", " ", "\033[0m",
        "\033[1;32mhttps:/", "/x*y*",
        " ", "next", "\033[0m", "\n"
    };
    static const char *const heading_adjacent[] = {
        "\033[1;32m#", " ", "\033[0m",
        "\033[1;32mhttps://x*y***z**",
        " ", "next", "\033[0m", "\n"
    };
    static const char entities[] = "x*y*foo&nbsp;&nbsp;bar\n";
    static const char *const wide_entities[] = {"xy", "foo  bar", "\n"};
    static const char *const narrow_entities[] = {"xy", "\n", "foo  bar", "\n"};
    static const char *const file_entities[] = {"xy", "\n", "foo ", " bar", "\n"};
    static const char *const sentence_dot[] = {"abc/d", "?", "\n", "efgh.", "\n"};
    static const char *const path_dot[] = {"abc/d", "?", "\n", "efgh.x", "\n"};
    static const char *const punctuation_entity[] = {"xy", "\n", "foo! bar", "\n"};
    static const char adjacent[] = "https://x*y***z**/end\n";
    static const char *const adjacent_memory[] = {
        "https://x*y***z**/end", "\n"
    };
    static const char *const adjacent_file[] = {
        "http", "s://", "x*y*", "**z*", "*/en", "d", "\n"
    };
    static const char *const punctuation[] = {"xy", "foo!", "\n", "bar", "\n"};
    static const char *const styled_tail[] = {"x\033[3m\033[34my", "\033[0mfoo!", "\n", "bar", "\n"};
    static const char *const quoted_tail[] = {"xy", "\n", "foo!", "\"bar", "\n"};
    static const char *const colon_tail[] = {"xy", "foo:", "\n", "bar", "\n"};
    static const char *const literal_label[] = {"foox", "?", "[\302\240hi]", "\n"};
    static const char *const linked_label[] = {"foox", "?", "\302\240hi", " ", "(url)", "\n"};
    static const char *const quoted_label[] = {"foox", "!", "[\342\200\235hi]", "\n"};
    static const char *const paren_code[] = {"foox", "?", "(\302\240hi", ")", "\n"};
    static const char *const styled_escape[] = {
        "foo\033[3m\033[34mx", "\033[0mabc\\\033[3m\033[34mbold", "\033[0m", "\n"
    };
    static const char *const escaped_tail[] = {"foox", "abc\\bold", "\n"};
    static const char *const escaped_file[] = {"foox", "abc\\", "bold", "\n"};
    static const char *const underscore[] = {"https://x/*y*_1", "\n"};
    static const char *const underscore_run[] = {"https://x/*y*__1", "\n"};
    static const char *const rejected_escape[] = {"foox", ":", "y", "*end", "\n"};
    static const char *const rejected_entity[] = {"foox", ":", "y", "&end", "\n"};
    static const char *const escaped_mark[] = {"abcdef", "\n", "ghi!jkl", "\n"};
    static const char *const escaped_mark_file[] = {"abc", "def", "\n", "ghi!", "jkl", "\n"};
    static const struct {
        const char *markdown;
        size_t limit;
        int width;
        int styled;
        const char *const *writes;
        size_t count;
    } cases[] = {
        {"here ABCD*b**yzabcdef more* end", 4096, 10, 0, adjacent_words, 10},
        {"<ssh://example.org/xyz> hi", 4096, 10, 0, ssh, 4},
        {"<ssh://example.org/xy>. hi", 4096, 10, 1, ssh_period, 4},
        {"ssh://example.org/xyz hi", 4096, 10, 0, bare_ssh, 6},
        {"- **_http://x_**. next", 4096, 10, 0, nested_list, 6},
        {"- **_http://x_**. next", 4096, 10, 1, styled_list, 8},
        {"- **_http://x_**. next", 4, 10, 1, styled_list_spooled, 9},
        {"Word **_http://x_**. next", 4096, 13, 1, styled_midline, 7},
        {"Word **_http://x_**. next", 4096, 9, 1, styled_wrap, 8},
        {"*Check (**this** point)*", 4096, 80, 0, nested_paren, 7},
        {"_Check (__this__ point)_", 4096, 80, 0, nested_paren, 7},
        {"*Check {**this** point}*", 4096, 80, 1, nested_brace, 8},
        {"*(**this** point)*", 4096, 80, 0, nested_first, 5},
        {"See&nbsp;**_https://x/a_** end", 4096, 80, 0, nested_url, 4},
        {"See&nbsp;**_https://x/a_** end", 4096, 80, 1, nested_styled, 4},
        {"See&nbsp;**_https://x/a_** end", 4, 80, 1, nested_file, 5},
        {"See&nbsp;__*https://x/a*__ end", 4096, 80, 1, nested_styled, 4},
        {"See&nbsp;**_https://x/a_**/b_c_**. end", 4096, 80, 0, nested_path, 4},
        {"See&nbsp;**_https://x/a_ then** end", 4096, 80, 0, nested_resume, 6},
        {"here ABCD*b**yzabcdef more* end", 5, 10, 0, adjacent_words_file, 11},
        {"**https://example.com/path**\n", 4096, 8, 1, leading_domain, 2},
        {"a**<https://example.com>** next", 4096, 80, 0, strong_link, 5},
        {"a*<https://example.com>*", 4096, 80, 0, linked_end, 3},
        {"a*<42>* next", 4096, 80, 0, comparison_span, 4},
        {"**x**<42 is true", 4096, 80, 0, comparison, 7},
        {"**x**<42", 4096, 80, 0, less_eof, 3},
        {"**x**<https://example.com> next", 4096, 80, 0, less_link, 5},
        {"\"**https://example.com**\"\n", 4, 14, 1, quoted_file, 4},
        {"https://example.org/R&D/_private next", 4096, 80, 1, literal_path, 4},
        {"https://x.com/?key=1&filter=*[0] next", 4096, 80, 1, bracket_query, 4},
        {terminal, 4096, 8, 1, terminal_memory, 2},
        {terminal, 4, 8, 1, terminal_file, 7},
        {heading, 4096, 80, 1, memory_writes, 8},
        {"foo*x*:*y*\\*end\n", 4096, 80, 0, rejected_escape, 5},
        {"foo*x*:*y*&amp;end\n", 4096, 80, 0, rejected_entity, 5},
        {"foo*x*:*y*\\*end\n", 4, 80, 0, rejected_escape, 5},
        {"foo*x*:*y*&amp;end\n", 4, 80, 0, rejected_entity, 5},
        {"https://x/*y*_1\n", 4096, 80, 0, underscore, 2},
        {"https://x/*y*__1\n", 4096, 80, 1, underscore_run, 2},
        {"abc*def*ghi\\!jkl\n", 4096, 10, 0, escaped_mark, 4},
        {"abc*def*ghi\\!jkl\n", 4, 10, 0, escaped_mark_file, 6},
        {heading, 7, 80, 1, file_writes, 9},
        {heading_end, 4096, 80, 1, heading_end_memory, 8},
        {heading_end, 7, 80, 1, heading_end_file, 9},
        {"# https://x*y***z** next\n", 4096, 80, 1, heading_adjacent, 8},
        {entities, 4096, 80, 0, wide_entities, 3},
        {entities, 4096, 8, 0, narrow_entities, 4},
        {entities, 4, 8, 0, file_entities, 5},
        {"x*y*foo&#160;&#xA0;bar\n", 4096, 8, 0, narrow_entities, 4},
        {"abc/*d*?efgh.\n", 4096, 8, 0, sentence_dot, 5},
        {"abc/*d*?efgh.x\n", 4096, 8, 0, path_dot, 5},
        {"x*y*foo!&nbsp;bar\n", 4096, 8, 0, punctuation_entity, 4},
        {adjacent, 4096, 80, 1, adjacent_memory, 2},
        {adjacent, 4, 80, 1, adjacent_file, 7},
        {"x*y*foo!bar\n", 4096, 7, 0, punctuation, 5},
        {"x*y*foo!bar\n", 4, 7, 0, punctuation, 5},
        {"x*y*foo!bar\n", 4096, 7, 1, styled_tail, 5},
        {"x*y*foo!&quot;bar\n", 4, 8, 0, quoted_tail, 5},
        {"x*y*foo:bar\n", 4, 7, 0, colon_tail, 5},
        {"foo*x*?[\302\240hi]\n", 4096, 80, 0, literal_label, 4},
        {"foo*x*?[\302\240hi](url)\n", 4096, 80, 0, linked_label, 6},
        {"foo*x*![\342\200\235hi]\n", 4096, 80, 0, quoted_label, 4},
        {"foo*x*?(`\302\240hi`)\n", 4096, 80, 0, paren_code, 5},
        {"foo*x*abc\\\\*bold*\n", 4096, 80, 1, styled_escape, 4},
        {"foo*x*abc\\\\*bold*\n", 4096, 80, 0, escaped_tail, 3},
        {"foo*x*abc\\\\*bold*\n", 4, 80, 0, escaped_file, 4}
    };
    static const size_t fragments[] = {1, 7, 4096};
    size_t length;
    mdf_options opts;
    mdf *renderer;
    mdf_sink sink;
    capture cap;
    mdf_status st;
    size_t i;
    size_t j;
    size_t offset;
    size_t count;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        length = strlen(cases[i].markdown);
        for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
            memset(&cap, 0, sizeof(cap));
            mdf_options_init(&opts);
            opts.ansi_mode = cases[i].styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            opts.osc8 = 0;
            opts.width = cases[i].width;
            opts.write_trace.userdata = &cap;
            opts.write_trace.emit = capture_trace;
            sink.userdata = &cap;
            sink.write = capture_write;
            renderer = NULL;
            st = mdf_create(MDF_FORMAT_ANSI, &opts, &renderer);
            if (st == MDF_OK) st = mdf_set_word_buffer(renderer, cases[i].limit, 0);
            for (offset = 0; st == MDF_OK && offset < length; offset += count) {
                count = length - offset;
                if (count > fragments[j]) count = fragments[j];
                st = mdf_feed(renderer, cases[i].markdown + offset, count, &sink);
                if (st == MDF_OK) st = mdf_flush(renderer, &sink);
            }
            if (st == MDF_OK) st = mdf_finish_document(renderer, &sink);
            fails += expect(st == MDF_OK && !cap.failed, "attached word renders across storage modes");
            fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count,
                                            "attached word preserves style and punctuation boundaries");
            fails += expect_trace_matches_writes(&cap, "attached word traces match sink writes");
            if (renderer != NULL) renderer->destroy(renderer);
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_quoted_list_attached_emphasis(void)
{
    static const char markdown[] = "> - a*bcdef*\n";
    static const char *const narrow[] = {
        "  ", ">", " ", "-", "\n", "  ", ">   ", "a", "\n", "  ", ">   ", "bcdef", "\n"
    };
    static const char *const right_only[] = {
        ">", " ", "-", "\n", ">   ", "a", "\n", ">   ", "bcdef", "\n"
    };
    static const char *const fitting[] = {
        "  ", ">", " ", "-", " ", "x", "\n", "  ", ">   ", "abcdef", "\n"
    };
    static const size_t fragments[] = {1, 7, 4096};
    mdf_options opts;
    capture cap;
    size_t i;
    int fails;

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.margin_right = 1;
    fails = 0;
    for (i = 0; i < sizeof(fragments) / sizeof(fragments[0]); i++) {
        opts.margin_left = 0;
        opts.width = 10;
        fails += expect(incremental_capture(&opts, markdown, fragments[i], &cap) == MDF_OK &&
                        !cap.failed, "quoted list emphasis wraps with only a right margin");
        fails += expect_write_sequence(&cap, right_only, sizeof(right_only) / sizeof(right_only[0]),
                                        "quoted list continuation preserves the right margin by itself");
        fails += expect_trace_matches_writes(&cap, "right-margin-only quoted list traces match sink writes");
        capture_free(&cap);

        opts.margin_left = 2;
        opts.width = 12;
        fails += expect(incremental_capture(&opts, markdown, fragments[i], &cap) == MDF_OK &&
                        !cap.failed, "quoted list emphasis wraps at the right margin");
        fails += expect_write_sequence(&cap, narrow, sizeof(narrow) / sizeof(narrow[0]),
                                        "attached word accounts for the quoted list continuation indent");
        fails += expect_trace_matches_writes(&cap, "wrapped quoted list traces match sink writes");
        capture_free(&cap);

        opts.width = 13;
        fails += expect(incremental_capture(&opts, "> - x a*bcdef*\n", fragments[i], &cap) == MDF_OK &&
                        !cap.failed, "quoted list emphasis fits on its continuation line");
        fails += expect_write_sequence(&cap, fitting, sizeof(fitting) / sizeof(fitting[0]),
                                        "fitting attached word stays together in a quoted list");
        fails += expect_trace_matches_writes(&cap, "fitting quoted list traces match sink writes");
        capture_free(&cap);
    }
    return fails;
}

static int test_nbsp_list_margins(void)
{
    static const char markdown[] = "- xx?\302\240" "AB\n";
    static const char *const narrow[] = {
        "  ", "-", "\n", "  ", "  ", "x", "x", "?", "\n", "  ", "  ", "\302\240", "A", "B", "\n"
    };
    static const char *const fitting[] = {"  ", "-", " ", "xx?\302\240AB", "\n"};
    static const size_t fragments[] = {1, 7, 4096};
    mdf_options opts;
    capture cap;
    size_t i;
    int fails;

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.margin_left = 2;
    opts.margin_right = 2;
    fails = 0;
    for (i = 0; i < sizeof(fragments) / sizeof(fragments[0]); i++) {
        opts.width = 9;
        fails += expect(incremental_capture(&opts, markdown, fragments[i], &cap) == MDF_OK &&
                        !cap.failed, "oversized NBSP list word renders");
        fails += expect_write_sequence(&cap, narrow, sizeof(narrow) / sizeof(narrow[0]),
                                        "oversized NBSP list word splits at available columns");
        fails += expect_trace_matches_writes(&cap, "oversized NBSP traces match sink writes");
        capture_free(&cap);

        opts.width = 12;
        fails += expect(incremental_capture(&opts, markdown, fragments[i], &cap) == MDF_OK &&
                        !cap.failed, "fitting NBSP list word renders");
        fails += expect_write_sequence(&cap, fitting, sizeof(fitting) / sizeof(fitting[0]),
                                        "fitting NBSP list word emits together");
        fails += expect_trace_matches_writes(&cap, "fitting NBSP traces match sink writes");
        capture_free(&cap);
    }
    return fails;
}

static int test_table_stream_decisions(void)
{
    static const char opened[] = "+-------+\n| Head  |\n+-------+\n| First |\n";
    static const char rows[] = "+-------+\n| Head  |\n+-------+\n| First |\n| Later |\n";
    static const char closed[] = "+-------+\n| Head  |\n+-------+\n| First |\n| Later |\n+-------+\n";
    static const char *const operator_prefixes[] = {"|a|b|\n|---|---|\n>|x", "|a|b|\n|---|---|\n>          |x"};
    mdf_table_buffer_mode modes[] = {MDF_TABLE_BUFFER_FULL, MDF_TABLE_BUFFER_ROW};
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        mdf_options opts;
        mdf_sink sink;
        mdf *inst;
        capture cap;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.width = 80;
        opts.table_buffer_mode = modes[i];
        opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) {
            fails += expect(0, "table stream renderer creates");
            continue;
        }
        fails += feed_bytewise(inst, &sink, &cap, "| Head |\n| --- |\n| First |");
        fails += expect(cap.write_count == 0 && cap.trace_count == 0,
                         "table prefix stays pending during the first body row");
        fails += feed_bytewise(inst, &sink, &cap, "\n");
        if (modes[i] == MDF_TABLE_BUFFER_ROW) {
            fails += expect_output_equals(&cap, opened, "row mode emits header and first row together");
        }
        fails += feed_bytewise(inst, &sink, &cap, "| Later |");
        if (modes[i] == MDF_TABLE_BUFFER_ROW) {
            fails += expect_output_equals(&cap, opened, "row mode retains the incomplete later row");
        }
        fails += feed_bytewise(inst, &sink, &cap, "\n");
        if (modes[i] == MDF_TABLE_BUFFER_ROW) {
            fails += expect_output_equals(&cap, rows, "row mode emits a completed later row immediately");
        } else {
            fails += expect(cap.write_count == 0 && cap.trace_count == 0,
                             "full mode retains the table while its layout is open");
        }
        fails += expect_trace_matches_writes(&cap, "open table traces match sink writes");
        fails += feed_bytewise(inst, &sink, &cap, "\n");
        fails += expect_output_equals(&cap, closed, "table closes at the blank line before document EOF");
        fails += expect_trace_matches_writes(&cap, "closed table traces match sink writes");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "table stream finishes");
        fails += expect_output_equals(&cap, closed, "finishing the document does not replay the table");
        fails += expect_trace_matches_writes(&cap, "table finish traces match sink writes");
        capture_free(&cap);

        for (j = 0; j < sizeof(operator_prefixes) / sizeof(operator_prefixes[0]); j++) {
            fails += expect(mdf_reset(inst) == MDF_OK, "reuse renderer for an operator row");
            fails += feed_bytewise(inst, &sink, &cap, operator_prefixes[j]);
            fails += expect(!cap.write_count && !cap.trace_count, "the pipe alone cannot confirm a deeper table");
            fails += feed_bytewise(inst, &sink, &cap, "\n");
            if (modes[i] == MDF_TABLE_BUFFER_ROW) {
                fails += expect_output_equals(&cap, "+---+---+\n| a | b |\n+---+---+\n| > | x |\n",
                                             "the row fixes the operator at LF");
            } else {
                fails += expect(!cap.write_count && !cap.trace_count, "the operator leaves the full table open");
            }
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "operator table finishes");
            fails += expect_output_equals(&cap, "+---+---+\n| a | b |\n+---+---+\n| > | x |\n+---+---+\n",
                                         "the operator stays in the first column");
            fails += expect_trace_matches_writes(&cap, "operator row traces match sink writes");
            capture_free(&cap);
        }

        fails += expect(mdf_reset(inst) == MDF_OK, "reuse renderer for quote to table");
        fails += feed_bytewise(inst, &sink, &cap, "> | a |\n");
        fails += expect(!cap.write_count && !cap.trace_count, "a quoted header can still become a table");
        fails += feed_bytewise(inst, &sink, &cap, "|");
        fails += expect_output_equals(&cap, "> | a |", "the unquoted pipe rules out the quoted header immediately");
        fails += expect(cap.write_count == 7, "the rejected header emits word by word");
        fails += expect_trace_matches_writes(&cap, "rejected header traces match sink writes");
        fails += feed_bytewise(inst, &sink, &cap, " b |\n|---|\n| c |\n\noutside");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "unquoted table finishes");
        fails += expect_output_equals(&cap, "> | a |\n\n+---+\n| b |\n+---+\n| c |\n+---+\n\noutside\n",
                                     "the unquoted table ends lazy quote continuation");
        fails += expect_trace_matches_writes(&cap, "table transition traces match sink writes");
        capture_free(&cap);

        fails += expect(mdf_reset(inst) == MDF_OK, "reuse renderer for list dedent");
        fails += feed_bytewise(inst, &sink, &cap, "> 8. a\n>    | A |\n>    |---|\n>    | b |\n> ");
        fails += expect_output_equals(&cap, modes[i] == MDF_TABLE_BUFFER_ROW ?
            "> 8. a\n>    +---+\n>    | A |\n>    +---+\n>    | b |\n" : "> 8. a\n",
            "quote prefix alone leaves the list owner undecided");
        fails += feed_bytewise(inst, &sink, &cap, "|");
        fails += expect_output_equals(&cap, "> 8. a\n>    +---+\n>    | A |\n>    +---+\n>    | b |\n>    +---+\n",
                                     "dedented pipe closes the previous table immediately");
        fails += expect_trace_matches_writes(&cap, "table dedent traces match sink writes");
        capture_free(&cap);

        fails += expect(mdf_reset(inst) == MDF_OK, "reuse renderer for list table");
        fails += feed_bytewise(inst, &sink, &cap, "- *.md files\n  | H |\n  |---|");
        fails += expect_output_equals(&cap, "- .md files", "list text precedes an undecided table");
        fails += feed_bytewise(inst, &sink, &cap, "\n");
        fails += expect_output_equals(&cap, "- .md files\n", "confirmed table immediately closes list text");
        fails += expect(cap.write_count == 6, "table confirmation adds one newline decision");
        fails += expect_trace_matches_writes(&cap, "table boundary traces match sink writes");
        fails += feed_bytewise(inst, &sink, &cap, "  | b |\n");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "list table finishes");
        fails += expect_output_equals(&cap, "- .md files\n  +---+\n  | H |\n  +---+\n  | b |\n  +---+\n",
                                     "list table retains its indent and emits the boundary once");
        fails += expect_trace_matches_writes(&cap, "list table traces match sink writes");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_fenced_diagrams(void)
{
    static const char *const flow[] = {
        "  +-------+   +------+   +------+   +------+   +------+   +-------+\n",
        "  |  E0   |-->|  T   |-->|  R   |-->|  C   |-->|  A   |-->|  E1   |\n",
        "  | Frame |   | Tech |   | Resp |   | Cons |   | Flow |   | Decide|\n",
        "  +-------+   +------+   +------+   +------+   +------+   +-------+\n",
        "      ^           ^          ^          ^          ^          |\n",
        "      |           |          |          |          |          |\n",
        "      +-----------+----------+----------+----------+----------+\n",
        "                   Reopen when evidence warrants it\n",
        NULL
    };
    static const char *const socio_technical[] = {
        "  + SOCIO-TECHNICAL SYSTEM ------------------------------------------+\n",
        "  |                                                                  |\n",
        "  |    +------------------+       +--------------------------+       |\n",
        "  |    | Business intent  |<----->| Authority and resources  |       |\n",
        "  |    +------------------+       +--------------------------+       |\n",
        "  |             |                              |                     |\n",
        "  |             v                              v                     |\n",
        "  |    +------------------+       +--------------------------+       |\n",
        "  |    | Technical system |<----->| Organization / suppliers |       |\n",
        "  |    +------------------+       +--------------------------+       |\n",
        "  |             |                              |                     |\n",
        "  |             +--------------+---------------+                     |\n",
        "  |                            v                                     |\n",
        "  |               +--------------------------+                       |\n",
        "  |               | Delivery and operation   |                       |\n",
        "  |               +--------------------------+                       |\n",
        "  |                            |                                     |\n",
        "  |                            v                                     |\n",
        "  |                 Observed business outcome                        |\n",
        "  |                                                                  |\n",
        "  |    History, economics, obligations and external dependencies     |\n",
        "  |                                                                  |\n",
        "  +------------------------------------------------------------------+\n",
        NULL
    };
    static const char opening[] = "```text\n";
    static const struct {
        const char *const *lines;
        const char *html_content;
    } cases[] = {
        {flow, "|--&gt;|  T   |"},
        {socio_technical, "Business intent  |&lt;-----&gt;| Authority and resources"}
    };
    static const mdf_table_buffer_mode modes[] = {MDF_TABLE_BUFFER_FULL, MDF_TABLE_BUFFER_ROW};
    char markdown[2048];
    mdf_options opts;
    capture whole;
    capture fed;
    size_t i;
    size_t j;
    size_t line;
    size_t body_len;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_OFF;
        opts.width = 80;
        opts.table_buffer_mode = modes[i];
        opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
        for (j = 0; j < sizeof(cases) / sizeof(cases[0]); j++) {
            strcpy(markdown, opening);
            for (line = 0; cases[j].lines[line] != NULL; line++) {
                strcat(markdown, cases[j].lines[line]);
            }
            body_len = strlen(markdown) - (sizeof(opening) - 1);
            strcat(markdown, "```\n");
            fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, markdown, 4096, &whole) == MDF_OK &&
                            !whole.failed, "whole fenced diagram renders");
            fails += expect(incremental_capture(&opts, markdown, 1, &fed) == MDF_OK &&
                            !fed.failed, "bytewise fenced diagram renders");
            fails += expect(whole.out != NULL && whole.out_len == body_len &&
                            memcmp(whole.out, markdown + sizeof(opening) - 1, body_len) == 0,
                            "ANSI preserves every byte of the fenced diagram");
            fails += expect_trace_matches_writes(&whole, "whole diagram traces match writes");
            fails += expect_trace_matches_writes(&fed, "bytewise diagram traces match writes");
            fails += expect_capture_writes_equal(&fed, &whole, "feed boundaries preserve fenced diagram writes");
            capture_free(&fed);
            capture_free(&whole);

            fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, markdown, 1, &fed) == MDF_OK &&
                            !fed.failed, "HTML fenced diagram renders");
            fails += expect(fed.out != NULL && strstr(fed.out, "<table") == NULL,
                            "HTML fenced diagrams render without a table element");
            fails += expect_contains(fed.out, cases[j].html_content, "HTML preserves diagram pipes and escapes arrows");
            capture_free(&fed);
        }
    }
    return fails;
}

static int test_table_utf8_boundaries(void)
{
    static const char markdown[] =
        "| City | Description |\n| --- | --- |\n"
        "| 東京 | 日本 の 首都 |\n| 大阪 | 関西 の 都市 |\n";
    static const size_t fragments[] = {1, 2, 3, 7};
    static const mdf_format formats[] = {MDF_FORMAT_ANSI, MDF_FORMAT_HTML};
    mdf_options opts;
    capture whole;
    capture split;
    size_t i;
    size_t j;
    int mode;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.width = 80;
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (mode = 0; mode < 2; mode++) {
        opts.table_buffer_mode = mode == 0 ? MDF_TABLE_BUFFER_FULL : MDF_TABLE_BUFFER_ROW;
        for (i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
            fails += expect(render_capture(formats[i], &opts, markdown, 4096, &whole) == MDF_OK &&
                            !whole.failed, "whole Unicode table renders");
            fails += expect_contains(whole.out, "東京", "Tokyo survives table layout");
            fails += expect_contains(whole.out, "日本 の 首都", "Tokyo description survives table layout");
            fails += expect_contains(whole.out, "大阪", "Osaka survives table layout");
            fails += expect_contains(whole.out, "関西 の 都市", "Osaka description survives table layout");
            if (formats[i] == MDF_FORMAT_ANSI)
                fails += expect_trace_matches_writes(&whole, "whole Unicode table trace");
            for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
                fails += expect(incremental_capture_format(formats[i], &opts, markdown, fragments[j], &split) == MDF_OK &&
                                !split.failed, "fragmented Unicode table renders");
                fails += expect_capture_writes_equal(&split, &whole, "table decisions preserve split UTF-8 bytes");
                if (formats[i] == MDF_FORMAT_ANSI)
                    fails += expect_trace_matches_writes(&split, "fragmented Unicode table trace");
                capture_free(&split);
            }
            capture_free(&whole);
        }
    }
    return fails;
}

static int test_table_filter_after_fence(void)
{
#define TABLE_AFTER_FENCE "| Head |\n| --- |\n| Row |\n"
    static const mdf_table_buffer_mode modes[] = {MDF_TABLE_BUFFER_FULL, MDF_TABLE_BUFFER_ROW};
    static const char code[] = "| Code |\n| --- |\n| Raw |\n";
    static const char after[] = "```\n" TABLE_AFTER_FENCE;
    static const char table[] = "+------+\n| Head |\n+------+\n| Row  |\n+------+\n";
    static const struct {
        const char *markdown;
        const char *literal;
    } cases[] = {
        {TABLE_AFTER_FENCE "```text | label\n**literal**\n```\n", "**literal**\n"},
        {TABLE_AFTER_FENCE "> > ```text | label\n> > **literal**\n> > ```\n", "**literal**\n"},
        {TABLE_AFTER_FENCE "- ```text | label\n  **literal**\n  ```\n", "**literal**\n"},
        {TABLE_AFTER_FENCE "> 12. ```text | label\n>     **literal**\n>     ```\n", "**literal**\n"},
        {TABLE_AFTER_FENCE "- [x] ```text | label\n      **literal**\n      ```\n", "**literal**\n"},
        {"  ```text\n  | Code |\n  | --- |\n  | Raw |\n  ```\n" TABLE_AFTER_FENCE,
         "  | Code |\n  | --- |\n  | Raw |\n"},
        {"- item\n\n>     ```text\n>     hello\n>     ```\n\n**end**\n\n" TABLE_AFTER_FENCE,
         "```text\n"},
        {"> >     ```text\n> >     hello\n> >     ```\n\n**end**\n\n" TABLE_AFTER_FENCE,
         "```text\n"},
        {"- item\n\n>    ```text\n> **literal**\n>    ```\n\n" TABLE_AFTER_FENCE,
         "**literal**\n"},
        {"> text\n```text\n> ```\n**literal**\n```\n" TABLE_AFTER_FENCE,
         "> ```\n**literal**\n"},
        {"> > nested\n````\n> > ````\n**literal**\n````\n" TABLE_AFTER_FENCE,
         "> > ````\n**literal**\n"},
        {"> text\n  ```\n> ```\n**literal**\n  ```\n" TABLE_AFTER_FENCE,
         "> ```\n**literal**\n"},
        {"> text\n> ```text\n> **literal**\n> ```\n" TABLE_AFTER_FENCE,
         "> text\n> **literal**\n"},
        {"> ```\n> alpha\n  ```\n> **literal**\n> ```\n" TABLE_AFTER_FENCE,
         "**literal**\n"},
        {"> > ```text\n```\n> ```\n> > **literal**\n> > ```\n" TABLE_AFTER_FENCE,
         "**literal**\n"},
        {"> ```text\n> | Code |\n> | --- |\n> | Raw |\n> ```\n" TABLE_AFTER_FENCE,
         "> | --- |\n> | Raw |\n"},
        {"````markdown\n```text\n| Code |\n| --- |\n| Raw |\n```\n````\n" TABLE_AFTER_FENCE,
         "```text\n| Code |\n| --- |\n| Raw |\n```\n"},
        {"```text\n```not-a-close\n| Code |\n| --- |\n| Raw |\n```\n" TABLE_AFTER_FENCE,
         "```not-a-close\n| Code |\n| --- |\n| Raw |\n"},
        {"- item\n\n```text\n    ```\n**literal**\n```\n" TABLE_AFTER_FENCE,
         "\n    ```\n**literal**\n"},
        {"100. item\n\n  ```text\n     ```\n**literal**\n   ```\n" TABLE_AFTER_FENCE,
         "\n     ```\n**literal**\n"},
        {"- item\n  ```text\n      ```\n**literal**\n     ```\n" TABLE_AFTER_FENCE,
         "      ```\n  **literal**\n"},
        {"- [x] ```text\n      **literal**\n      ```\n\n" TABLE_AFTER_FENCE,
         "**literal**\n"},
        {"100. item\n\n     > ```text\n     > | Code |\n     > ```\n\n" TABLE_AFTER_FENCE,
         "| Code |\n"},
        {"100. item\n\n     > ```text\n         > ```\n     > **literal**\n        > ```\n\n" TABLE_AFTER_FENCE,
         "**literal**\n"},
        {"100. item\n\n     > ```text\n     >     ```\n     > **literal**\n     >    ```\n\n" TABLE_AFTER_FENCE,
         "**literal**\n"},
        {"> 100. item\n>      ```text\n>      | Code |\n>      ```\n\n" TABLE_AFTER_FENCE,
         "| Code |\n"},
        {"- [x] item\n    > ```\n    > hello\n    > ```\n\n**end**\n\n" TABLE_AFTER_FENCE,
         "> ```\n> hello\n> ```\n"},
        {"- [x] item\n\n     > ```\n     > hello\n     > ```\n\n**end**\n\n" TABLE_AFTER_FENCE,
         " > ```\n > hello\n > ```\n"},
        {"- [x] item\n      > ```\n      > **literal**\n      > ```\n\n**end**\n\n" TABLE_AFTER_FENCE,
         "      > **literal**\n"},
        {"100. item\n     > ```\n     > hello\n     > world\n     > ```\n\n**end**\n\n" TABLE_AFTER_FENCE,
         "     > hello\n     > world\n"},
        {"> 100. item\n>      ```text\n>          ```\n>      **literal**\n>         ```\n\n" TABLE_AFTER_FENCE,
         "**literal**\n"},
        {"100. item\n     ```text\n     | Code |\n     ```\n" TABLE_AFTER_FENCE,
         "| Code |\n"}
    };
#undef TABLE_AFTER_FENCE
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    mdf *inst;
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_OFF;
        opts.width = 80;
        opts.table_buffer_mode = modes[i];
        opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        inst = NULL;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK)
            return fails + expect(0, "fenced table test renderer creates");
        fails += feed_bytewise(inst, &sink, &cap, "```\n| Code |\n");
        fails += expect_output_equals(&cap, "| Code |\n", "completed code line emits before the next feed");
        fails += feed_bytewise(inst, &sink, &cap, "| --- |\n| Raw |\n");
        fails += expect_output_equals(&cap, code, "fenced Markdown table syntax stays preformatted");
        fails += expect_trace_matches_writes(&cap, "preformatted lines match their sink trace");
        fails += expect(mdf_feed(inst, after, sizeof(after) - 1, &sink) == MDF_OK &&
                        mdf_finish_document(inst, &sink) == MDF_OK, "closing fence and following table render");
        fails += expect_contains(cap.out, table, "table detection resumes after the fence in the same feed");
        fails += expect_trace_matches_writes(&cap, "table after the fence matches its sink trace");
        inst->destroy(inst);
        capture_free(&cap);

        for (j = 0; j < sizeof(cases) / sizeof(cases[0]); j++) {
            fails += expect(incremental_capture(&opts, cases[j].markdown, 1, &cap) == MDF_OK &&
                            !cap.failed, "code and table render across fragmented fence boundaries");
            fails += expect_contains(cap.out, cases[j].literal, "only a matching closing fence ends code");
            if (strstr(cases[j].markdown, "**end**"))
                fails += expect_contains(cap.out, "\nend\n", "indented ticks do not capture following prose");
            fails += expect_contains(cap.out, table, "table detection resumes outside the code block");
            fails += expect_trace_matches_writes(&cap, "fence boundary traces match their sink writes");
            capture_free(&cap);
            fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, cases[j].markdown, 1, &cap) == MDF_OK &&
                            !cap.failed, "HTML renders the same fragmented fence boundaries");
            if (strstr(cases[j].literal, "**literal**"))
                fails += expect_contains(cap.out, "**literal**", "HTML keeps emphasis markers inside the fence");
            if (strstr(cases[j].markdown, "**end**"))
                fails += expect_contains(cap.out, ">end</span>", "HTML resumes strong emphasis after indented ticks");
            fails += expect_contains(cap.out, "<table", "HTML resumes table detection after the real closer");
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_deep_quoted_fence(void)
{
    static const int depths[] = {1, 126, 127, 128, 129, 257};
    char quote[2 * 257 + 1];
    char markdown[4 * sizeof(quote) + 60];
    char expected[2 * sizeof(quote) + 48];
    mdf_options opts;
    capture whole;
    capture fed;
    int fails;
    size_t i;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 1200;
    opts.ansi_mode = MDF_ANSI_OFF;
    for (i = 0; i < sizeof(depths) / sizeof(depths[0]); i++) {
        int n;

        for (n = 0; n < depths[i]; n++) memcpy(quote + 2 * n, "> ", 2);
        quote[2 * n] = '\0';
        sprintf(markdown, "%s```text\n%s**literal**\n%s``` extra\n%s```\n\n**end**\n",
                quote, quote, quote, quote);
        sprintf(expected, "%s**literal**\n%s``` extra\n\nend\n", quote, quote);
        fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, markdown, 4096, &whole) == MDF_OK &&
                        !whole.failed, "deep quoted code renders");
        fails += expect(incremental_capture(&opts, markdown, 1, &fed) == MDF_OK && !fed.failed,
                        "deep quoted code renders bytewise");
        fails += expect(whole.out && !strcmp(whole.out, expected), "only a complete quoted fence closes code");
        fails += expect_capture_writes_equal(&fed, &whole, "fragmentation preserves deep quote decisions");
        fails += expect_trace_matches_writes(&whole, "deep quote trace");
        fails += expect_trace_matches_writes(&fed, "deep quote bytewise trace");
        capture_free(&whole);
        capture_free(&fed);
    }
    return fails;
}

static int test_long_fence_close(void)
{
    enum { literal_padding = 330, closing_padding = 66000 };
    static const char open[] = "```text\n| Code |\n";
    static const char ticks[] = "```";
    static const char table[] = "| Head |\n| --- |\n| Row |\n";
    static const char rendered_table[] = "+------+\n| Head |\n+------+\n| Row  |\n+------+\n";
    static const mdf_table_buffer_mode modes[] = {MDF_TABLE_BUFFER_FULL, MDF_TABLE_BUFFER_ROW};
    char *markdown;
    char literal[literal_padding + 10];
    mdf_options opts;
    failing_allocator allocator;
    capture whole;
    capture fed;
    size_t i;
    int invalid;
    int fails;

    markdown = (char *)malloc(closing_padding + 400);
    if (markdown == NULL) return expect(0, "long fence fixture allocates");
    fails = 0;
    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        memset(&allocator, 0, sizeof(allocator));
        allocator.max_size = 100000;
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_OFF;
        opts.width = 400;
        opts.table_buffer_mode = modes[i];
        opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
        opts.allocator.userdata = &allocator;
        opts.allocator.alloc = failing_alloc;
        opts.allocator.free = failing_free;
        for (invalid = 0; invalid <= 1; invalid++) {
            strcpy(markdown, open);
            if (invalid) {
                strcpy(literal, ticks);
                memset(literal + sizeof(ticks) - 1, ' ', literal_padding);
                strcpy(literal + sizeof(ticks) - 1 + literal_padding, "\t X\n");
                strcat(markdown, literal);
                strcat(markdown, "```\n");
            } else {
                strcat(markdown, ticks);
                memset(markdown + sizeof(open) + sizeof(ticks) - 2, ' ', closing_padding);
                strcpy(markdown + sizeof(open) + sizeof(ticks) - 2 + closing_padding, "\n");
            }
            strcat(markdown, table);
            fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, markdown, 4096, &whole) == MDF_OK &&
                            !whole.failed, "long fence line renders from a whole source");
            fails += expect(incremental_capture(&opts, markdown, 1, &fed) == MDF_OK &&
                            !fed.failed, "long fence line renders bytewise");
            fails += expect(!allocator.failed && allocator.live == 0,
                            "long fence probes stay within the allocation ceiling and release storage");
            fails += expect_contains(whole.out, rendered_table, "table resumes after a long fence candidate");
            if (invalid) {
                fails += expect_contains(whole.out, literal, "late disqualification preserves the long literal line");
            } else {
                fails += expect_not_contains(whole.out, "```", "long closing fence stays out of the code output");
            }
            fails += expect_trace_matches_writes(&whole, "whole long fence traces match sink writes");
            fails += expect_trace_matches_writes(&fed, "bytewise long fence traces match sink writes");
            fails += expect_capture_writes_equal(&fed, &whole, "long fence source splits preserve emit decisions");
            capture_free(&fed);
            capture_free(&whole);
        }
    }
    free(markdown);
    return fails;
}

static int test_fence_padding_retention_limit(void)
{
    enum { padding = 66000 };
    static const char open[] = "```text\n| Code |\n```";
    static const char tail[] = "\n| Head |\n| --- |\n| Row |\n";
    char *markdown;
    mdf_options opts;
    capture whole;
    capture fed;
    size_t i;
    int fails;

    markdown = (char *)malloc(sizeof(open) - 1 + padding + sizeof(tail));
    if (markdown == NULL) return expect(0, "mixed fence padding fixture allocates");
    memcpy(markdown, open, sizeof(open) - 1);
    for (i = 0; i < padding; i++) {
        markdown[sizeof(open) - 1 + i] = i % 2 == 0 ? ' ' : '\t';
    }
    memcpy(markdown + sizeof(open) - 1 + padding, tail, sizeof(tail));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.width = 80;
    fails = expect(render_capture(MDF_FORMAT_ANSI, &opts, markdown, 4096, &whole) == MDF_ERROR_PARSE &&
                   !whole.failed, "source rendering rejects over-limit mixed fence padding");
    fails += expect(incremental_capture(&opts, markdown, 1, &fed) == MDF_ERROR_PARSE &&
                    !fed.failed, "bytewise rendering rejects over-limit mixed fence padding");
    fails += expect_output_equals(&whole, "| Code |\n", "fence retention failure emits only decided code");
    fails += expect_trace_matches_writes(&whole, "source fence retention failure traces match sink writes");
    fails += expect_trace_matches_writes(&fed, "bytewise fence retention failure traces match sink writes");
    fails += expect_capture_writes_equal(&fed, &whole, "fence retention failure preserves emission decisions");
    capture_free(&fed);
    capture_free(&whole);

    memcpy(markdown + sizeof(open) - 1 + 8000, tail, sizeof(tail));
    opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
    fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, markdown, 4096, &whole) == MDF_OK &&
                    !whole.failed, "source rendering accepts 8000 alternating padding bytes");
    fails += expect(incremental_capture(&opts, markdown, 1, &fed) == MDF_OK &&
                    !fed.failed, "bytewise rendering accepts 8000 alternating padding bytes");
    fails += expect_contains(whole.out, "+------+\n| Head |\n", "table resumes after mixed fence padding");
    fails += expect_trace_matches_writes(&whole, "mixed fence source traces match sink writes");
    fails += expect_trace_matches_writes(&fed, "mixed fence bytewise traces match sink writes");
    fails += expect_capture_writes_equal(&fed, &whole, "mixed padding preserves emission decisions");
    capture_free(&fed);
    capture_free(&whole);
    free(markdown);
    return fails;
}

static int test_margin_contract(void)
{
    static const char markdown[] =
        "# Margin Heading\n"
        "\n"
        "alpha beta gamma delta epsilon zeta eta theta\n"
        "\n"
        "> quote text wraps under the same absolute margin\n"
        "\n"
        "- item one two three four five\n"
        "\n"
        "```\n"
        "code words wrap under margin too\n"
        "```\n";
    mdf_options opts;
    capture cap;
    mdf_status st;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 24;
    opts.margin_left = 3;
    opts.margin_right = 2;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "boring margin corpus render succeeds");
    fails += expect_trace_matches_writes(&cap, "boring margin corpus writes match traces");
    fails += expect_line_margins(cap.out, 3, 22, "boring margins are absolute and right-bounded");
    fails += expect_not_contains(cap.out, "\n   \n", "empty lines do not receive lazy left margin spaces");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 28;
    opts.margin_left = 2;
    opts.margin_right = 3;
    opts.osc8 = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "# [Agile Manifesto](https://agilemanifesto.org/) wraps here\n",
                        1,
                        &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled margin link render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled margin link writes match traces");
    fails += expect_line_margins(cap.out, 2, 25, "styled margins are absolute and right-bounded");
    fails += expect_no_styled_line_without_margin(cap.out, "ansi styles never precede left margin");
    fails += expect_contains(cap.out, "\033]8;;https://agilemanifesto.org/\033\\",
                             "osc8 link remains present inside styled margin render");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 37;
    opts.margin_left = 10;
    opts.margin_right = 10;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "1. An invented schedule keeps (*quiet executor mode*).\n",
                        1,
                        &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "styled parenthetical emphasis margin render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "styled parenthetical emphasis margin writes match traces");
    fails += expect_contains(cap.out, "mode\033[0m).",
                             "styled parenthetical emphasis resets before terminal punctuation");
    {
        char *plain;

        plain = strip_ansi(cap.out);
        fails += expect(plain != NULL,
                        "styled parenthetical emphasis margin output can be stripped");
        if (plain != NULL) {
            fails += expect_contains(plain, "mode).\n",
                                     "styled parenthetical emphasis keeps terminal punctuation together");
            fails += expect_not_contains(plain, ")\n             .",
                                        "styled parenthetical emphasis does not orphan terminal punctuation");
            free(plain);
        }
    }
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 6;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "(*quiet executor mode*).foo\n",
                        1,
                        &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "narrow styled parenthetical emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "narrow styled parenthetical emphasis writes match traces");
    fails += expect_contains(cap.out, "mode\033[0m",
                             "narrow styled parenthetical emphasis resets after its final word");
    fails += expect_not_contains(cap.out, "mode).foo\033[0m",
                                 "narrow parenthetical punctuation is never emitted inside emphasis");
    {
        char *plain;

        plain = strip_ansi(cap.out);
        fails += expect(plain != NULL,
                        "narrow styled parenthetical emphasis output can be stripped");
        if (plain != NULL) {
            fails += expect_contains(plain, ").foo",
                                     "narrow styled parenthetical emphasis preserves terminal punctuation");
            free(plain);
        }
    }
    capture_free(&cap);
    return fails;
}

static int test_constrained_table_work(void)
{
    static const char header[] =
        "| Check | Category | Evidence | Component | Outcome | Next step |\n"
        "| --- | --- | --- | --- | --- | --- |\n";
    static const char row[] =
        "| check | authentication and authorization | `configuration` includes the required settings"
        " | runtime [reference](https://example.com) | **verified** by automated inspection"
        " | inspect the application configuration |\n";
    static const int widths[] = {180, 64};
    clock_t elapsed[2];
    char *markdown;
    size_t length;
    size_t i;
    int fails;

    length = sizeof(header) - 1 + 160 * (sizeof(row) - 1);
    markdown = (char *)malloc(length + 1);
    if (markdown == NULL) return expect(0, "wide table fixture allocates");
    memcpy(markdown, header, sizeof(header) - 1);
    for (i = sizeof(header) - 1; i < length; i += sizeof(row) - 1) {
        memcpy(markdown + i, row, sizeof(row) - 1);
    }
    markdown[length] = '\0';
    fails = 0;
    for (i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        mdf_options opts;
        capture cap;
        mdf_status st;
        clock_t started;

        mdf_options_init(&opts);
        opts.width = widths[i];
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = 1;
        opts.table_buffer_mode = MDF_TABLE_BUFFER_FULL;
        opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
        started = clock();
        st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 512, &cap);
        elapsed[i] = clock() - started;
        fails += expect(st == MDF_OK && !cap.failed, "wide table fits both viewport widths");
        fails += expect_trace_matches_writes(&cap, "constrained table traces match sink writes");
        capture_free(&cap);
    }
    /* Wrapping needs extra line storage, but must not repeatedly parse the
     * whole retained table for each candidate column width. */
    if (elapsed[1] > 5 * elapsed[0] + CONTRACT_TIMING_MULTIPLIER * (CLOCKS_PER_SEC / 20)) {
        fprintf(stderr, "table CPU time: %.3f s wide, %.3f s constrained\n",
                (double)elapsed[0] / CLOCKS_PER_SEC, (double)elapsed[1] / CLOCKS_PER_SEC);
        fails += expect(0, "constrained width fitting has bounded work relative to a wide viewport");
    }
    free(markdown);
    return fails;
}

static int test_constrained_table_allocation(void)
{
    static const char header[] = "| Head |\n| --- |\n| ";
    enum { word_len = 16000 };
    char *markdown;
    mdf_options opts;
    failing_allocator allocator;
    capture cap;
    size_t i;
    size_t retained;
    int fails;

    markdown = (char *)malloc(sizeof(header) + word_len + 3);
    if (markdown == NULL) return expect(0, "long table word fixture allocates");
    strcpy(markdown, header);
    memset(markdown + sizeof(header) - 1, 'x', word_len);
    strcpy(markdown + sizeof(header) - 1 + word_len, " |\n");
    memset(&allocator, 0, sizeof(allocator));
    allocator.max_size = 100000;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
    opts.allocator.userdata = &allocator;
    opts.allocator.alloc = failing_alloc;
    opts.allocator.free = failing_free;
    fails = expect(incremental_capture(&opts, markdown, 4096, &cap) == MDF_OK &&
                   !cap.failed && !allocator.failed, "constrained table fits the allocation ceiling");
    retained = 0;
    for (i = 0; i < cap.out_len; i++) {
        if (cap.out[i] == 'x') retained++;
    }
    fails += expect(retained == word_len, "constrained table retains the long word");
    if (cap.out != NULL) {
        fails += expect_line_margins(cap.out, 0, 80, "constrained table stays within the viewport");
    }
    fails += expect_trace_matches_writes(&cap, "constrained table traces match sink writes");
    fails += expect(allocator.live == 0, "constrained table releases its allocations");
    capture_free(&cap);
    free(markdown);
    return fails;
}

static int test_table_row_retention(void)
{
    static const mdf_format formats[] = {MDF_FORMAT_ANSI, MDF_FORMAT_HTML};
    static const mdf_table_buffer_mode modes[] = {MDF_TABLE_BUFFER_FULL, MDF_TABLE_BUFFER_ROW};
    static const size_t sizes[] = {44004, 65535, 65536, 65537};
    mdf_options opts;
    char *text;
    size_t i;
    size_t m;
    size_t f;
    int fails;

    text = (char *)malloc(sizes[sizeof(sizes) / sizeof(sizes[0]) - 1] + 3);
    if (!text) return expect(0, "table retention fixture allocates");
    fails = 0;
    mdf_options_init(&opts);
    opts.width = 120;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        size_t mid;

        mid = sizes[i] == 65535 ? 35000 : sizes[i] / 2;
        text[0] = '|';
        memset(text + 1, 'X', mid - 2);
        memcpy(text + mid - 1, "|\n|", 3);
        memset(text + mid + 2, 'Y', sizes[i] - mid - 2);
        text[sizes[i]] = '|';
        for (m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
            opts.table_buffer_mode = modes[m];
            for (f = 0; f < sizeof(formats) / sizeof(formats[0]); f++) {
                capture cap;
                mdf_status st;
                int lf;

                for (lf = 0; lf < 2; lf++) {
                    const char *row;
                    size_t x;
                    size_t y;

                    strcpy(text + sizes[i] + 1, lf ? "\n" : "");
                    st = lf ? render_capture(formats[f], &opts, text, 4096, &cap) :
                              incremental_capture_format(formats[f], &opts, text, 257, &cap);
                    fails += expect(st == (sizes[i] > 65536 ? MDF_ERROR_PARSE : MDF_OK),
                                    "two undecided rows are charged exactly once at LF and EOF");
                    if (st == MDF_OK) {
                        row = cap.out;
                        if (row && formats[f] == MDF_FORMAT_HTML) row = strstr(row, "<tbody>");
                        x = y = 0;
                        for (; row && *row; row++) {
                            if (*row == '<' && !strncmp(row, "</tbody>", 8)) break;
                            if (*row == 'X') x++;
                            if (*row == 'Y') y++;
                        }
                        fails += expect(x == mid - 2 && y == sizes[i] - mid - 2, "both table rows render in full");
                    }
                    if (formats[f] == MDF_FORMAT_ANSI)
                        fails += expect_trace_matches_writes(&cap, "table retention writes match traces");
                    capture_free(&cap);
                }
            }
        }
    }
    free(text);
    return fails;
}

static int test_table_contract(void)
{
    static const char markdown[] =
        "| Link | Text |\n"
        "| --- | --- |\n"
        "| [Site](https://example.com/) | alpha beta |\n"
        "| plain | row wraps |\n";
    mdf_options opts;
    capture cap;
    mdf_status st;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 40;
    opts.margin_left = 2;
    opts.margin_right = 2;
    opts.boring = 1;
    opts.table_buffer_mode = MDF_TABLE_BUFFER_FULL;
    st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 2, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "full-buffer table margin render succeeds");
    fails += expect_trace_matches_writes(&cap, "full-buffer table writes match traces");
    fails += expect_line_margins(cap.out, 2, 38, "full-buffer table honors margins");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 40;
    opts.margin_left = 2;
    opts.margin_right = 2;
    opts.boring = 1;
    opts.table_buffer_mode = MDF_TABLE_BUFFER_ROW;
    st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "row-buffer table margin render succeeds");
    fails += expect_trace_matches_writes(&cap, "row-buffer table writes match traces");
    fails += expect_line_margins(cap.out, 2, 38, "row-buffer table honors margins");
    capture_free(&cap);

    {
        static const char prefix[] = "| h |\n| --- |\n";
        static const char row[] = "| x |\n";
        const size_t rows = 1025;
        size_t prefix_len;
        size_t row_len;
        size_t source_len;
        size_t i;
        char *source;

        prefix_len = strlen(prefix);
        row_len = strlen(row);
        source_len = prefix_len + rows * row_len;
        source = (char *)malloc(source_len + 1);
        fails += expect(source != NULL, "ordinary large table fixture allocates");
        if (source != NULL) {
            memcpy(source, prefix, prefix_len);
            for (i = 0; i < rows; i++) {
                memcpy(source + prefix_len + i * row_len, row, row_len);
            }
            source[source_len] = '\0';
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.boring = 1;
            opts.table_buffer_mode = MDF_TABLE_BUFFER_FULL;
            st = render_capture(MDF_FORMAT_ANSI, &opts, source, 4096, &cap);
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "ordinary full-buffer table streams beyond the retention limit");
            fails += expect_trace_matches_writes(&cap,
                                                 "ordinary large table writes match traces");
            fails += expect_contains(cap.out, "x",
                                     "ordinary large table produces rendered rows");
            capture_free(&cap);
            free(source);
        }
    }
    return fails;
}

static size_t count_text(const char *text, const char *needle)
{
    size_t count;
    const char *found;

    count = 0;
    if (text == NULL) return 0;
    while ((found = strstr(text, needle)) != NULL) {
        count++;
        text = found + strlen(needle);
    }
    return count;
}

static int test_table_release_boundary(void)
{
    static const struct {
        size_t rows;
        size_t bytes;
        int header;
        int bytewise;
    } cases[] = {
        {2, 65535, 0, 0}, {2, 65536, 0, 1}, {4, 65536, 0, 0}, {4, 65536, 1, 1}, {1024, 6144, 0, 0}
    };
    static const mdf_format formats[] = {MDF_FORMAT_ANSI, MDF_FORMAT_HTML};
    char *row;
    size_t i;
    size_t f;
    int fails;

    row = (char *)malloc(32768);
    if (!row) return expect(0, "table release fixture allocates");
    fails = 0;
    for (f = 0; f < sizeof(formats) / sizeof(formats[0]); f++) {
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            mdf_options opts;
            mdf_sink sink;
            mdf *inst;
            capture cap;
            size_t r;
            size_t writes;
            size_t released;
            mdf_status st;

            inst = NULL;
            memset(&cap, 0, sizeof(cap));
            mdf_options_init(&opts);
            opts.table_buffer_mode = MDF_TABLE_BUFFER_FULL;
            opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
            opts.write_trace.userdata = &cap;
            opts.write_trace.emit = capture_trace;
            sink.userdata = &cap;
            sink.write = capture_write;
            st = mdf_create(formats[f], &opts, &inst);
            if (st == MDF_OK && formats[f] == MDF_FORMAT_HTML) st = mdf_set_html_title(inst, "mdf");
            for (r = 0; st == MDF_OK && r < cases[i].rows; r++) {
                size_t n;
                size_t off;

                n = cases[i].bytes / cases[i].rows + (r < cases[i].bytes % cases[i].rows);
                memset(row, ' ', n);
                memcpy(row, "|Data", 5);
                row[n - 1] = '|';
                if (cases[i].bytewise) {
                    for (off = 0; st == MDF_OK && off < n; off++) st = mdf_feed(inst, row + off, 1, &sink);
                } else {
                    st = mdf_feed(inst, row, n, &sink);
                }
                if (r + 1 == cases[i].rows)
                    fails += expect(!count_text(cap.out, "Data"), "an incomplete row cannot settle the layout");
                if (st == MDF_OK) st = mdf_feed(inst, "\n", 1, &sink);
                if (st == MDF_OK && !r && cases[i].header) st = mdf_feed(inst, "|---|\n", 6, &sink);
            }
            released = cases[i].bytes == 65536 || cases[i].rows == 1024 ? cases[i].rows : 0;
            fails += expect(st == MDF_OK && count_text(cap.out, "Data") == released,
                            "the completing LF releases exactly the rows at the retention limit");
            writes = cap.write_count;
            if (st == MDF_OK) st = mdf_set_geometry(inst, 50, 0, 0);
            if (st == MDF_OK) st = mdf_flush(inst, &sink);
            fails += expect(st == MDF_OK && cap.write_count == writes, "resize and flush leave row timing intact");
            if (st == MDF_OK) st = mdf_feed(inst, "|Data|\n", 7, &sink);
            fails += expect(st == MDF_OK && count_text(cap.out, "Data") == cases[i].rows + 1,
                            "subsequent rows stream at LF without replay");
            if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
            fails += expect(st == MDF_OK && count_text(cap.out, "Data") == cases[i].rows + 1,
                            "finish closes the table without replay");
            if (formats[f] == MDF_FORMAT_ANSI)
                fails += expect_trace_matches_writes(&cap, "table release traces match sink writes");
            if (inst) inst->destroy(inst);
            capture_free(&cap);
        }
    }
    free(row);
    return fails;
}

static int test_quoted_fence_prefixes(void)
{
    static const struct {
        const char *markdown;
        const char *visible;
        size_t markers;
    } cases[] = {
        {"\t```\n\thello\n\t```\n\n**after**", "```\nhello\n```\n\nafter\n", 0},
        {"> \t```\n> \thello\n> \t```\n\n**after**", "> ```\n> hello\n> ```\n\nafter\n", 3},
        {"> *hello\n- *first*\n- second\n", "> hello\n- first\n- second\n", 1},
        {"> _hello\n1. first\n2. _second_\n", "> hello\n1. first\n2. second\n", 1},
        {"> hello\n> 2024\n", "> hello 2024\n", 1},
        {"> hello\n> 1.", "> hello 1.\n", 1},
        {"- item\n  > hi\n  > 1. hello", "- item\n  > hi\n  >\n  > 1. hello\n", 3},
        {"- item\n  > hi\n  > 1) hello", "- item\n  > hi\n  >\n  > 1) hello\n", 3},
        {"- item\n  > hi\n  > 1. hello\n  > 2. bye\n", "- item\n  > hi\n  >\n  > 1. hello\n  > 2. bye\n", 4},
        {"1. x\n   > hello\n   > 1. a\n   > 2. b\n   > 3. c\n   > 4. d\n   > 5. e\n   > 6. f\n   > 7. g\n   > 8. h\n   > 9. i\n   > 10. j\n",
         "1. x\n   > hello\n   >\n   > 1. a\n   > 2. b\n   > 3. c\n   > 4. d\n   > 5. e\n   > 6. f\n   > 7. g\n   > 8. h\n   > 9. i\n   > 10. j\n", 12},
        {"> hello  \n> 1. b\n", "> hello\n>\n> 1. b\n", 3},
        {"> hello  \n> - b\n", "> hello\n>\n> - b\n", 3},
        {"> > hello  \n> > 1. b\n", "> > hello\n> >\n> > 1. b\n", 6},
        {"- item\n  > hi  \n  > 1. hello\n", "- item\n  > hi\n  >\n  > 1. hello\n", 3},
        {"> hello  \n# title\n", "> hello\n# title\n", 1},
        {"> 1. a  \n> # hello\nBody", "> 1. a\n> # hello\nBody\n", 2},
        {"> - a\n> # hello\nBody", "> - a\n> # hello\nBody\n", 2},
        {"> - hello  \n> #tag\n", "> - hello\n>   #tag\n", 2},
        {"> hello  \n> # title\n", "> hello\n> # title\n", 2},
        {"> *hello  \n> b*\n", "> hello\n> b\n", 2},
        {"> hello  \n\nb\n", "> hello\n\nb\n", 1},
        {"> hello  \n", "> hello\n", 1},
        {"- a\n  > # hello\n- b\n", "- a\n  > # hello\n- b\n", 1},
        {"1. a\n   > # hello\n2. b\n", "1. a\n   > # hello\n2. b\n", 1},
        {"- a\n  > # hello\n  > text\n- b\n", "- a\n  > # hello\n  > text\n- b\n", 2},
        {"> # hello\ntext\n", "> # hello\ntext\n", 1},
        {"> # hello\n> text\n", "> # hello\n> text\n", 2},
        {"- before\n\n> hello\n- first\n- second", "- before\n\n> hello\n- first\n- second\n", 1},
        {"> hello\n2. first\n3. second", "> hello\n2. first\n3. second\n", 1},
        {"> hello\n2024", "> hello 2024\n", 1},
        {"> hello\n2024\n", "> hello 2024\n", 1},
        {"> hello\n1.\nx", "> hello 1. x\n", 1},
        {"> - a\n>   > ```\n>   > hello\n>   > world\n>   > ```\n", "> - a\n>   > hello\n>   > world\n", 5},
        {"> 1. a\n>    > ```\n>    > hello\n>    > world\n>    > ```\n", "> 1. a\n>    > hello\n>    > world\n", 5},
        {"- item\n\n> ```text\n> hello\n> world\n> ```\n", "- item\n\n> hello\n> world\n", 2},
        {"- item\n\n  > ```text\n  > hello\n  > world\n  > ```\n", "- item\n\n  > hello\n  > world\n", 2},
        {"- item\n  > ```text\n  > hello\n  > world\n  > ```\n", "- item\n  > hello\n  > world\n", 2},
        {"- first\n  > hello\n- second\n", "- first\n  > hello\n- second\n", 1},
        {"1. first\n   > hello\n2. second\n", "1. first\n   > hello\n2. second\n", 1},
        {"- x\n  > hello\n4x\n+ y\n", "- x\n  > hello 4x\n- y\n", 1},
        {"- item\n  > > ```\n  > > hello\n  > > world\n  > > ```\n", "- item\n  > > hello\n  > > world\n", 4},
        {"> - hello\n>   `", "> - hello `\n", 1},
        {"> - hello\n>   ``\n", "> - hello ``\n", 1},
        {"- item\n\n  > > ```\n  > > hello\n  > > world\n  > > ```\n", "- item\n\n  > > hello\n  > > world\n", 4},
        {"> 1. a\n>    ```\n>    hello\n>    ```\n>    text\n> 1. b", "> 1. a\n>    hello\n\n>    text\n> 2. b\n", 4},
        {"> 1. a\n>    ```\n>    hello\n>    ```\n> plain\n> 1. b", "> 1. a\n>    hello\n\n> plain\n>\n> 1. b\n", 5},
        {"> 1. a\n>    ```\n>    hello\n>    ```\nplain\n1. b", "> 1. a\n>    hello\n\nplain\n\n1. b\n", 2},
        {"> > - a\n> >   ```\n> >   hello\n> >   ```\n> >   text\n> > - b", "> > - a\n> >   hello\n\n> >   text\n> > - b\n", 8},
        {"> - a\n>   ```\n>   hello\n>   ```\n>   ```\n>   world\n>   ```\n>   text\n> - b",
         "> - a\n>   hello\n\n>   world\n\n>   text\n> - b\n", 5},
        {"> 1. item\n>    ```\n>    hello\n>      world\n>    ```\n", "> 1. item\n>    hello\n>      world\n", 3},
        {"> 100. item\n>      ```\n>      hello\n>      world\n>      ```\n", "> 100. item\n>      hello\n>      world\n", 3},
        {"> - item\n>   ```\n>   hello\n>   world\n>   ```\n", "> - item\n>   hello\n>   world\n", 3},
        {"> - x\n>   `hello`\n", "> - x hello\n", 1},
        {"> outer\n> > hello\n> back\n", "> outer\n> > hello\n> back\n", 4},
        {"> a\n> > hello\n> b\n", "> a\n> > hello\n> b\n", 4},
        {"> > > hello\n> > back\n> done\n", "> > > hello\n> > back\n> done\n", 6},
        {"> hello\n> same\n", "> hello same\n", 1},
        {"Some text\n> ```\n> hello\n> world\n> ```\n", "Some text\n\n> hello\n> world\n", 2},
        {"Some *text*\n> hello\n", "Some text\n\n> hello\n", 1},
        {"> intro\n> > ```\n> > hello\n> > world\n> > ```\n", "> intro\n> > hello\n> > world\n", 5},
        {"> ```\n>   > hello\n> world\n> ```\n", ">   > hello\n> world\n", 3},
        {"> ```\n> > hello\n> > world\n> ```\n", "> > hello\n> > world\n", 4},
        {"> a\n>     alpha\n>     beta\n", "> a\n> alpha\n> beta\n", 3},
        {">     hello\noutside\n", "> hello\n\noutside\n", 1},
        {"> >     hello\noutside\n", "> > hello\n\noutside\n", 2},
        {">     hello\n> inside\n", "> hello\n\n> inside\n", 2},
        {"  > ```\n  > hello\n   > hello\n  > ```\n", "> hello\n> hello\n", 2},
        {"  > ```\n  >   hello\n >   hello\n  > ```\n", ">   hello\n>   hello\n", 2},
        {">     > hello\n", "> > hello\n", 2}
    };
    static const int widths[] = {12, 20, 80};
    mdf_options opts;
    capture whole;
    capture fed;
    int styled;
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (styled = 0; styled <= 1; styled++) {
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            opts.boring = !styled;
            for (j = 0; j < sizeof(widths) / sizeof(widths[0]); j++) {
                char *plain;

                opts.width = widths[j];
                fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, cases[i].markdown, 4096, &whole) == MDF_OK &&
                                !whole.failed, cases[i].markdown);
                fails += expect(incremental_capture(&opts, cases[i].markdown, 1, &fed) == MDF_OK && !fed.failed,
                                cases[i].markdown);
                plain = whole.out ? strip_ansi(whole.out) : NULL;
                fails += expect(plain && !strcmp(plain, cases[i].visible), cases[i].markdown);
                free(plain);
                fails += expect_capture_writes_equal(&fed, &whole, cases[i].markdown);
                fails += expect_trace_matches_writes(&whole, cases[i].markdown);
                fails += expect_trace_matches_writes(&fed, cases[i].markdown);
                capture_free(&whole);
                capture_free(&fed);
            }
            fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, cases[i].markdown, 1, &fed) == MDF_OK &&
                            !fed.failed && count_text(fed.out, "&gt;") == cases[i].markers &&
                            strstr(fed.out, strstr(cases[i].markdown, "alpha") ? "alpha" : "hello"), cases[i].markdown);
            if (strstr(cases[i].markdown, "- item\n\n  >")) {
                const char *indent;

                indent = styled ? "color:rgb(220,220,220);\">  </span>" : "color:rgb(0,0,0);\">  &gt;";
                fails += expect(count_text(fed.out, indent) == 2, "both HTML quote prefixes keep the list indent");
            }
            capture_free(&fed);
        }
    }
    return fails;
}

static int test_literal_code_token_levels(void)
{
    static const char *const text[] = {"abcdef", "> code", "界xyz"};
    static const int levels[] = {0, 1, 2, 6, 9};
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.width = 6;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(text) / sizeof(text[0]); i++) {
        for (j = 0; j < sizeof(levels) / sizeof(levels[0]); j++) {
            mdf *inst;
            mdf_token code[] = {
                {MDF_TOKEN_CODE_BLOCK_START, NULL, 0, 0},
                {MDF_TOKEN_CODE_TEXT, NULL, 0, 0},
                {MDF_TOKEN_CODE_BLOCK_END, NULL, 0, 0}
            };
            size_t k;

            code[1].text = text[i];
            code[1].len = strlen(text[i]);
            code[1].level = levels[j];
            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
            for (k = 0; k < sizeof(code) / sizeof(code[0]); k++)
                fails += expect(mdf_write_token(inst, &code[k], &sink) == MDF_OK, text[i]);
            fails += expect(mdf_finish(inst, &sink) == MDF_OK && cap.out_len == code[1].len + 1 &&
                            !memcmp(cap.out, text[i], code[1].len) && cap.out[code[1].len] == '\n',
                            "manual code token level cannot remove literal bytes");
            fails += expect_trace_matches_writes(&cap, text[i]);
            capture_free(&cap);
            inst->destroy(inst);
        }
    }
    return fails;
}

static int test_repeated_quoted_code(void)
{
    static const char *const quotes[] = {"> ", "> > ", "  > ", "  >   > ", "> > > ", "> > > > ", "> > > > > "};
    static const char *const lines[] = {"one.two.three.four", "foo", "aaaaaaaaaaaaaa",
                                       "     abc/def", "a.界界/xyz", "> one.two.three.four"};
    mdf_options opts;
    capture fed;
    capture whole;
    char input[160];
    size_t i;
    size_t j;
    int margin;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    for (i = 0; i < sizeof(quotes) / sizeof(quotes[0]); i++) {
        const char *q;

        q = quotes[i];
        for (j = 0; j < sizeof(lines) / sizeof(lines[0]); j++) {
            sprintf(input, "%s```\n%s%s\n%s%s\n%s```\n", q, q, lines[j], q, lines[j], q);
            for (margin = 0; margin < 2; margin++) {
                opts.margin_left = 2 * margin;
                opts.margin_right = margin;
                for (opts.width = 3 + opts.margin_left + opts.margin_right; opts.width <= 22; opts.width++) {
                    size_t half;

                    fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, input, 4096, &whole) == MDF_OK, input);
                    fails += expect(incremental_capture(&opts, input, 1, &fed) == MDF_OK, input);
                    half = whole.out_len / 2;
                    fails += expect(half && 2 * half == whole.out_len &&
                                    !memcmp(whole.out, whole.out + half, half), input);
                    if (opts.width == 10 && !margin && !i && !j)
                        fails += expect_output_equals(&whole, "> one.two.\n> three.\n> four\n"
                                                     "> one.two.\n> three.\n> four\n", input);
                    fails += expect_capture_writes_equal(&fed, &whole, input);
                    fails += expect_trace_matches_writes(&whole, input);
                    fails += expect_trace_matches_writes(&fed, input);
                    if (!j && i < 2) {
                        char resumed[192];

                        sprintf(resumed, "%snote\n\n%s", q, input);
                        capture_free(&fed);
                        fails += expect(incremental_capture(&opts, resumed, 1, &fed) == MDF_OK, resumed);
                        fails += expect_trace_matches_writes(&fed, resumed);
                        fails += expect(fed.out_len > whole.out_len &&
                                        !memcmp(fed.out + fed.out_len - whole.out_len, whole.out, whole.out_len),
                                        "resumed code keeps the same quote markers, wrapping and margins");
                    }
                    capture_free(&whole);
                    capture_free(&fed);
                    if (fails) return fails;
                }
            }
        }
    }
    return fails;
}

static int expect_adaptive_rows(const capture *cap, size_t rows)
{
    const char *p;
    size_t next;
    size_t value;
    int j;
    int fails;

    next = 0;
    fails = 0;
    p = cap->out == NULL ? "" : cap->out;
    while ((p = strchr(p, 'R')) != NULL) {
        value = 0;
        for (j = 1; j <= 4 && p[j] >= '0' && p[j] <= '9'; j++)
            value = value * 10 + (size_t)(p[j] - '0');
        if (j == 5) {
            fails += expect(value == next, "adaptive table emits each row once, in order");
            next++;
        }
        p++;
    }
    fails += expect(next == rows, "adaptive table loses no buffered or later rows");
    return fails;
}

static int test_adaptive_table_contract(void)
{
    static const size_t fragments[] = {1, 7, 4096};
    static const char suffix[] = "\nAfterAdaptive\n\n| SmallHead |\n|---|\n| small |\n";
    mdf_options opts;
    mdf_format format;
    mdf_status st;
    mdf_status retry_st;
    mdf *inst;
    mdf_sink sink;
    capture whole;
    capture split;
    char *markdown;
    const char *quote;
    const char *border;
    const char *end;
    const char *first_row;
    failing_allocator allocator;
    size_t rows;
    size_t row;
    size_t len;
    size_t body_len;
    size_t fill;
    size_t j;
    size_t committed;
    size_t failure_write;
    size_t cut;
    size_t step;
    size_t oom_failures;
    int scenario;
    int kind;
    int fails;

    fails = 0;
    for (kind = 0; kind < 2; kind++) {
        format = kind == 0 ? MDF_FORMAT_ANSI : MDF_FORMAT_HTML;
        for (scenario = 0; scenario < (contract_memory_checks ? 1 : 3); scenario++) {
            rows = scenario == 1 ? 650 : 1100;
            quote = scenario == 2 ? "> " : "";
            markdown = (char *)malloc(rows * 192 + 16384);
            fails += expect(markdown != NULL, "adaptive table fixture allocates");
            if (markdown == NULL) continue;
            len = scenario == 2 ? 0 : (size_t)sprintf(markdown, "| HeadUnique |\n|---|\n");
            for (row = 0; row < rows; row++) {
                len += (size_t)sprintf(markdown + len, "%s| R%04lu", quote, (unsigned long)row);
                if (scenario != 1 && row == 1000)
                    len += (size_t)sprintf(markdown + len, " PriorSettledColumnWidth");
                if (scenario != 1 && row == 1080)
                    len += (size_t)sprintf(markdown + len, " LateValueThatMustWrapAcrossSettledColumns");
                fill = scenario == 1 ? (row == 600 ? 7000 : 96) : 0;
                if (fill > 0) {
                    markdown[len++] = ' ';
                    memset(markdown + len, 'x', fill);
                    len += fill;
                }
                len += (size_t)sprintf(markdown + len, " |\n");
            }
            body_len = len;
            memcpy(markdown + len, suffix, sizeof(suffix));
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_OFF;
            opts.width = 160;
            opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
            opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
            st = render_capture(format, &opts, markdown, 4096, &whole);
            if (st != MDF_OK || whole.failed) {
                fprintf(stderr, "adaptive format=%d scenario=%d status=%d sink_failed=%d writes=%lu\n",
                        (int)format, scenario, (int)st, whole.failed, (unsigned long)whole.write_count);
            }
            fails += expect(st == MDF_OK && !whole.failed, "source render switches to adaptive rows");
            fails += expect_adaptive_rows(&whole, rows);
            fails += expect(count_text(whole.out, "HeadUnique") == (scenario == 2 ? 0u : 1u),
                            "adaptive transition never repeats its header");
            fails += expect(count_text(whole.out, "SmallHead") == 1 && count_text(whole.out, "AfterAdaptive") == 1,
                            "table closure preserves following text and the next table");
            if (format == MDF_FORMAT_ANSI) {
                fails += expect_trace_matches_writes(&whole, "adaptive table sink writes match traces");
                fails += expect(count_text(whole.out, "+---") == (scenario == 2 ? 5u : 6u),
                                "adaptive table has one opening, header separator and final border");
                if (scenario != 1) {
                    border = whole.out == NULL ? NULL : strstr(whole.out, "+---");
                    end = border == NULL ? NULL : strchr(border + 1, '+');
                    fails += expect(end != NULL && end - border >= 25,
                                    "adaptive column widths include all buffered prefix rows");
                    fails += expect_not_contains(whole.out, "LateValueThatMustWrapAcrossSettledColumns",
                                                 "later wider cells wrap within settled columns");
                }
            } else {
                fails += expect(count_text(whole.out, "<table ") == 2 && count_text(whole.out, "</table>") == 2 &&
                                count_text(whole.out, "<tbody>") == 2 && count_text(whole.out, "</tbody>") == 2,
                                "adaptive HTML remains two complete tables without a transition seam");
            }
            for (j = 0; !contract_memory_checks && j < 3; j++) {
                st = incremental_capture_format(format, &opts, markdown, fragments[j], &split);
                fails += expect(st == MDF_OK && !split.failed, "fragmented adaptive table feeds and flushes render");
                fails += expect_capture_writes_equal(&split, &whole, "adaptive transition preserves exact decisions across feeds");
                if (format == MDF_FORMAT_ANSI)
                    fails += expect_trace_matches_writes(&split, "fragmented adaptive table writes match traces");
                capture_free(&split);
            }
            inst = NULL;
            memset(&split, 0, sizeof(split));
            opts.write_trace.userdata = &split;
            opts.write_trace.emit = capture_trace;
            sink.userdata = &split;
            sink.write = capture_write;
            st = mdf_create(format, &opts, &inst);
            if (st == MDF_OK && format == MDF_FORMAT_HTML) st = mdf_set_html_title(inst, "mdf");
            if (st == MDF_OK) st = mdf_feed(inst, markdown, body_len, &sink);
            fails += expect(st == MDF_OK && split.write_count > 0, "large unfinished table emits before EOF");
            fails += expect_adaptive_rows(&split, rows);
            if (format == MDF_FORMAT_HTML)
                fails += expect(count_text(split.out, "<table ") == 1 && count_text(split.out, "</table>") == 0,
                                "HTML fallback leaves the original table open");
            committed = split.write_count;
            if (st == MDF_OK) st = mdf_flush(inst, &sink);
            fails += expect(st == MDF_OK && split.write_count == committed, "flush never replays adaptive output");
            if (st == MDF_OK) st = mdf_feed(inst, markdown + body_len, sizeof(suffix) - 1, &sink);
            fails += expect(st == MDF_OK && count_text(split.out, "SmallHead") == 0,
                            "the next small table returns to full buffering");
            if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
            fails += expect(st == MDF_OK, "adaptive table closes and continues the document");
            fails += expect_capture_writes_equal(&split, &whole, "adaptive streaming uses one uninterrupted table emission sequence");
            if (format == MDF_FORMAT_ANSI)
                fails += expect_trace_matches_writes(&split, "live adaptive table writes match traces");
            if (inst != NULL) inst->destroy(inst);
            capture_free(&split);
            first_row = whole.out == NULL ? NULL : strstr(whole.out, "R0000");
            if (first_row != NULL) {
                cut = (size_t)(first_row - whole.out) + 3;
                committed = 0;
                failure_write = 0;
                while (failure_write < whole.write_count && committed < cut)
                    committed += whole.writes[failure_write++].len;
                inst = NULL;
                memset(&split, 0, sizeof(split));
                split.write_limit = failure_write;
                opts.write_trace.userdata = &split;
                st = mdf_create(format, &opts, &inst);
                if (st == MDF_OK && format == MDF_FORMAT_HTML) st = mdf_set_html_title(inst, "mdf");
                if (st == MDF_OK) st = mdf_feed(inst, markdown, body_len, &sink);
                if (st != MDF_ERROR_IO || !split.failed)
                    fprintf(stderr, "adaptive rejected sink format=%d scenario=%d status=%d failed=%d\n",
                            (int)format, scenario, (int)st, split.failed);
                fails += expect(st == MDF_ERROR_IO && split.failed,
                                "sink failure while draining buffered rows propagates");
                committed = split.write_count;
                retry_st = inst == NULL ? MDF_OK : mdf_feed(inst, "x", 1, &sink);
                fails += expect(retry_st != MDF_OK && split.write_count == committed,
                                "failed adaptive conversion never retries or duplicates output");
                if (format == MDF_FORMAT_ANSI)
                    fails += expect_trace_matches_writes(&split, "failed adaptive conversion preserves trace identity");
                if (inst != NULL) inst->destroy(inst);
                capture_free(&split);
            }
            if (scenario == 0) {
                oom_failures = 0;
                for (step = 1; step <= 16; step *= 4) {
                    memset(&allocator, 0, sizeof(allocator));
                    memset(&split, 0, sizeof(split));
                    inst = NULL;
                    opts.allocator.userdata = &allocator;
                    opts.allocator.alloc = failing_alloc;
                    opts.allocator.realloc = NULL;
                    opts.allocator.free = failing_free;
                    opts.write_trace.userdata = &split;
                    st = mdf_create(format, &opts, &inst);
                    if (st == MDF_OK && format == MDF_FORMAT_HTML) st = mdf_set_html_title(inst, "mdf");
                    cut = (size_t)(strstr(markdown, "| R1023") - markdown);
                    if (st == MDF_OK) st = mdf_feed(inst, markdown, cut, &sink);
                    fails += expect(st == MDF_OK, "allocation failure setup buffers the prefix");
                    allocator.fail_at = allocator.calls + step;
                    if (st == MDF_OK)
                        st = mdf_feed(inst, markdown + cut, (size_t)(strchr(markdown + cut, '\n') - (markdown + cut)) + 1, &sink);
                    if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
                    if (allocator.failed) {
                        oom_failures++;
                        fails += expect(st != MDF_OK && !split.failed,
                                        "allocation failure during adaptive conversion remains an error");
                    } else {
                        fails += expect(st == MDF_OK, "adaptive conversion succeeds with cached allocations");
                    }
                    if (format == MDF_FORMAT_ANSI)
                        fails += expect_trace_matches_writes(&split, "OOM conversion preserves sink and trace identity");
                    if (inst != NULL) inst->destroy(inst);
                    fails += expect(allocator.live == 0, "adaptive conversion releases allocations after failure");
                    capture_free(&split);
                }
                fails += expect(oom_failures > 0, "adaptive conversion exercises actual allocation failures");
            }
            capture_free(&whole);
            free(markdown);
        }
        inst = NULL;
        memset(&split, 0, sizeof(split));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_OFF;
        opts.table_buffer_mode = MDF_TABLE_BUFFER_ROW;
        opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
        opts.write_trace.userdata = &split;
        opts.write_trace.emit = capture_trace;
        st = mdf_create(format, &opts, &inst);
        if (st == MDF_OK && format == MDF_FORMAT_HTML) st = mdf_set_html_title(inst, "mdf");
        if (st == MDF_OK) st = mdf_feed(inst, "| Head |\n|---|\n| EarlyCell |\n", strlen("| Head |\n|---|\n| EarlyCell |\n"), &sink);
        fails += expect(st == MDF_OK && count_text(split.out, "EarlyCell") == 1,
                        "explicit row mode emits after the first body row in either format");
        if (format == MDF_FORMAT_HTML)
            fails += expect(count_text(split.out, "<table ") == 1 && count_text(split.out, "</table>") == 0,
                            "explicit HTML row mode keeps its streamed table open");
        if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
        fails += expect(st == MDF_OK, "explicit row mode finishes in either format");
        if (format == MDF_FORMAT_ANSI)
            fails += expect_trace_matches_writes(&split, "explicit row mode sink writes match traces");
        if (inst != NULL) inst->destroy(inst);
        capture_free(&split);
        markdown = (char *)malloc(71000);
        fails += expect(markdown != NULL, "oversized row fixture allocates");
        if (markdown != NULL) {
            len = (size_t)sprintf(markdown, "| Head |\n|---|\n| ");
            memset(markdown + len, 'x', 70000);
            memcpy(markdown + len + 70000, " |\n", 4);
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_OFF;
            opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
            st = render_capture(format, &opts, markdown, 4096, &whole);
            fails += expect(st == MDF_ERROR_PARSE && !whole.failed, "oversized row remains bounded in source rendering");
            if (format == MDF_FORMAT_ANSI)
                fails += expect_trace_matches_writes(&whole, "oversized row failure preserves trace identity");
            st = incremental_capture_format(format, &opts, markdown, contract_memory_checks ? 4096 : 7, &split);
            fails += expect(st == MDF_ERROR_PARSE && !split.failed, "oversized row remains bounded in incremental rendering");
            fails += expect_capture_writes_equal(&split, &whole, "oversized row failure is independent of fragments");
            capture_free(&split);
            capture_free(&whole);
            free(markdown);
        }
    }
    return fails;
}

static int test_table_pipe_escape_contract(void)
{
    static const char markdown[] =
        "| `h\\|i` | Kind |\n"
        "| --- | --- |\n"
        "| `/output [compact\\|full]` | command |\n"
        "| ``a`\\|b`` | double |\n"
        "| ```c``\\|d``` | triple |\n"
        "| `e\\|f\\|g` | repeated |\n"
        "| `one\\\\|two` | slashes |\n"
        "| `three\\\\\\|four` | slashes |\n"
        "| `path\\to\\file` | path |\n"
        "| `x\\*y` | literal |\n"
        "| **strong\\|text** | strong |\n"
        "| plain\\|text | plain |\n"
        "| \\`literal\\|text | escaped |\n"
        "| `unclosed\\|text | unmatched |\n"
        "\n"
        "Outside: `compact\\|full`\n";
    static const char *const expected[] = {
        "h|i", "/output [compact|full]", "a`|b", "c``|d", "e|f|g",
        "one\\|two", "three\\\\|four", "path\\to\\file", "x\\*y",
        "strong|text", "plain|text", "`literal|text", "`unclosed\\|text",
        "compact\\|full"
    };
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    char *visible;
    size_t i;
    int mode;
    int style;
    int wire;
    int format;
    int fails;

    fails = 0;
    for (mode = 0; mode < 2; mode++) {
        for (style = 0; style < 3; style++) {
            for (wire = 0; wire < 3; wire++) {
                mdf_options_init(&opts);
                opts.width = 120;
                opts.ansi_mode = style == 2 ? MDF_ANSI_OFF : MDF_ANSI_ON;
                opts.boring = style == 1;
                opts.table_buffer_mode = mode == 0 ? MDF_TABLE_BUFFER_FULL : MDF_TABLE_BUFFER_ROW;
                opts.table_wire_mode = (mdf_table_wire_mode)wire;
                st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 4096, &whole);
                fails += expect(st == MDF_OK && !whole.failed, "table pipe escapes render successfully");
                fails += expect_trace_matches_writes(&whole, "table pipe escape writes match traces");
                visible = strip_ansi(whole.out);
                fails += expect(visible != NULL, "table pipe escape output strips styles");
                for (i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
                    fails += expect_contains(visible, expected[i], "table consumes only the code pipe escape");
                }
                free(visible);
                st = incremental_capture(&opts, markdown, 1, &split);
                fails += expect(st == MDF_OK && !split.failed, "fragmented table pipe escapes render successfully");
                fails += expect_trace_matches_writes(&split, "fragmented table pipe escape writes match traces");
                fails += expect_capture_writes_equal(&split, &whole, "table pipe escape decisions survive byte feeds and flushes");
                capture_free(&whole);
                capture_free(&split);
            }
        }
    }
    for (format = MDF_FORMAT_HTML; format <= MDF_FORMAT_HTML_DECK; format++) {
        mdf_options_init(&opts);
        st = render_capture((mdf_format)format, &opts, markdown, 4096, &whole);
        fails += expect(st == MDF_OK && !whole.failed, "HTML table pipe escapes render successfully");
        fails += expect_contains(whole.out, "/output [compact|full]", "HTML code cell consumes the pipe escape");
        fails += expect_contains(whole.out, "compact\\|full", "HTML code outside tables retains its backslash");
        fails += expect_contains(whole.out, "path\\to\\file", "HTML code cell retains other backslashes");
        st = render_capture((mdf_format)format, &opts, markdown, 1, &split);
        fails += expect(st == MDF_OK && !split.failed, "fragmented HTML table pipe escapes render successfully");
        fails += expect(whole.out != NULL && split.out != NULL && strcmp(whole.out, split.out) == 0,
                        "HTML table pipe output survives byte chunks");
        capture_free(&whole);
        capture_free(&split);
    }
    return fails;
}

/* Model the terminal's bold-as-bright palette for tile cells. HTML alone cannot
 * expose a mismatch between a bold block foreground and its normal background. */
static int tile_cells_have_uniform_color(const char *out)
{
    const char *p;
    int bold;
    int fg;
    int bg;
    int fill_bg;
    size_t cells;
    size_t text_cells;

    bold = 0;
    fg = -1;
    bg = -1;
    fill_bg = -1;
    cells = 0;
    text_cells = 0;
    if (out == NULL) return 0;
    p = out;
    while (*p != '\0') {
        if (p[0] == '\033' && p[1] == '[') {
            char *end;
            long code;

            p += 2;
            do {
                code = strtol(p, &end, 10);
                if (end == p) return 0;
                p = end;
                if ((code == 38 || code == 48) && strncmp(p, ";5;", 3) == 0) {
                    int color;

                    color = (int)strtol(p + 3, &end, 10);
                    if (code == 38) fg = 256 + color;
                    else bg = 256 + color;
                    p = end;
                } else if (code == 0) {
                    bold = 0;
                    fg = -1;
                    bg = -1;
                } else if (code == 1) bold = 1;
                else if (code == 22) bold = 0;
                else if (code >= 30 && code <= 37) fg = (int)code - 30;
                else if (code >= 90 && code <= 97) fg = (int)code - 90 + 8;
                else if (code >= 40 && code <= 47) bg = (int)code - 40;
                else if (code >= 100 && code <= 107) bg = (int)code - 100 + 8;
            } while (*p == ';' && *++p != '\0');
            if (*p != 'm') return 0;
            p++;
        } else if (strncmp(p, "█", strlen("█")) == 0) {
            int visible_fg;

            visible_fg = bold && fg >= 0 && fg < 8 ? fg + 8 : fg;
            if (bg < 0 || visible_fg != bg) return 0;
            fill_bg = bg;
            cells++;
            p += strlen("█");
        } else {
            if (bg >= 0 && *p >= ' ' && *p <= '~') {
                if (bg != fill_bg || fg != 0) return 0;
                text_cells++;
            }
            p++;
        }
    }
    return cells > 0 && text_cells > 0;
}

static int test_tile_label_color_contract(void)
{
    static const char *const markdown[] = {
        "```mdf-tile-chart\nPlanning,30\nBuilding,45\nReview,25\n```\n",
        "```mdf-tile-chart,colored-bars=off\nPlanning,30\nBuilding,45\nReview,25\n```\n"
    };
    static const size_t fragments[] = {1, 4096};
    mdf_options opts;
    capture cap;
    mdf_status st;
    size_t theme;
    size_t mode;
    size_t fragment;
    int fails;

    fails = 0;
    for (theme = 0; theme < mdf_theme_count(); theme++) {
        for (mode = 0; mode < sizeof(markdown) / sizeof(markdown[0]); mode++) {
            for (fragment = 0; fragment < sizeof(fragments) / sizeof(fragments[0]); fragment++) {
                mdf_options_init(&opts);
                opts.ansi_mode = MDF_ANSI_ON;
                opts.width = 80;
                opts.theme_name = mdf_theme_name(theme);
                st = render_capture(MDF_FORMAT_ANSI, &opts, markdown[mode], fragments[fragment], &cap);
                fails += expect(st == MDF_OK && !cap.failed, "tile label color render succeeds");
                if (!tile_cells_have_uniform_color(cap.out)) {
                    fprintf(stderr, "tile color mismatch: theme=%s mono=%lu fragment=%lu\n",
                            opts.theme_name, (unsigned long)mode, (unsigned long)fragments[fragment]);
                    fails += expect(0, "tile fills match label backgrounds on bold-as-bright terminals");
                }
                fails += expect_contains(cap.out, "Planning", "tile label remains visible");
                fails += expect_contains(cap.out, "30.0%", "tile percentage remains visible");
                fails += expect_trace_matches_writes(&cap, "tile label color writes match traces");
                capture_free(&cap);
            }
        }
    }
    return fails;
}

static int test_chart_trace_contract(void)
{
    static const char markdown[] =
        "```mdf-bar-chart,sort\n"
        "| Build |,40\n"
        "| Test |,25\n"
        "Ship,10\n"
        "```\n"
        "\n"
        "```mdf-vertical-bar-chart\n"
        "A,1\n"
        "B,3\n"
        "C,2\n"
        "```\n"
        "\n"
        "```mdf-tile-chart\n"
        "Build,40\n"
        "Test,25\n"
        "Ship,10\n"
        "```\n";
    mdf_options opts;
    capture cap;
    mdf_status st;
    char *visible;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 60;
    opts.margin_left = 4;
    opts.margin_right = 3;
    opts.boring = 0;
    {
        static const char *const options[] = {",colored-bars=off", ",unknown=off"};
        char source[640];
        size_t i;
        int pad;

        for (i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
            sprintf(source, "```mdf-bar-chart%s\nBuild,40\nTest,20\n```\n", options[i]);
            fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, source, 4096, &cap) == MDF_OK, source);
            fails += expect_contains(cap.out, i ? "Build,40" : "66.7%", source);
            for (pad = 220; pad <= 260; pad++) {
                capture fed;

                sprintf(source, "```mdf-bar-chart%*s%s\nBuild,40\nTest,20\n```\n", pad, "", options[i]);
                fails += expect(incremental_capture(&opts, source, 1, &fed) == MDF_OK, source);
                fails += expect_capture_writes_equal(&fed, &cap, source);
                fails += expect_trace_matches_writes(&fed, source);
                capture_free(&fed);
            }
            capture_free(&cap);
        }
    }
    {
        static const char *const charts[][2] = {
            {"> ```mdf-bar-chart\n> Build,40\n> Test,25\n> ```\n", "> ```mdf-bar-chart\n>Build,40\n> Test,25\n>```\n"},
            {"> > ```mdf-bar-chart\n> > Build,40\n> > Test,25\n> > ```\n", "> > ```mdf-bar-chart\n>>Build,40\n> >Test,25\n>>```\n"},
            {"> ```mdf-bar-chart\n> >5,40\n> Test,25\n> ```\n", "> ```mdf-bar-chart\n>>5,40\n>Test,25\n>```\n"}
        };
        size_t i;
        capture fed;

        for (i = 0; i < sizeof(charts) / sizeof(charts[0]); i++) {
            fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, charts[i][0], 4096, &cap) == MDF_OK, charts[i][0]);
            fails += expect(incremental_capture(&opts, charts[i][1], 1, &fed) == MDF_OK, charts[i][1]);
            fails += expect_capture_writes_equal(&fed, &cap, charts[i][1]);
            fails += expect_trace_matches_writes(&fed, charts[i][1]);
            fails += expect_contains(fed.out, i == 2 ? ">5" : "Build", charts[i][1]);
            capture_free(&cap);
            capture_free(&fed);
        }
    }
    st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 3, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi chart trace corpus render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi chart writes match traces");
    fails += expect_line_margins(cap.out, 4, 57, "ansi charts honor margins under trace");
    fails += expect_no_styled_line_without_margin(cap.out, "ansi chart styles never precede left margin");
    visible = strip_ansi(cap.out);
    fails += expect(visible != NULL, "ansi chart visible output strips styles");
    fails += expect_contains(visible, "53.3%", "horizontal chart percentage is present");
    fails += expect_contains(visible, "| Build |", "pipe-prefixed chart CSV stays inside the chart fence");
    fails += expect_contains(visible, "│", "vertical chart axis is present");
    fails += expect_contains(visible, "Build 40", "tile chart raw-value legend is present");
    free(visible);
    capture_free(&cap);
    return fails;
}

static int test_runtime_width_autolink_contract(void)
{
    static const char prefix[] = "hello <https://example.com>";
    static const char expected[] = "hello \nhttps://example.com\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t write_count;
    size_t trace_count;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 80;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    fails += expect(st == MDF_OK && inst != NULL,
                    "runtime-width autolink contract creates a renderer");
    if (inst != NULL) {
        if (st == MDF_OK) {
            st = mdf_feed(inst, prefix, strlen(prefix), &sink);
        }
        write_count = cap.write_count;
        trace_count = cap.trace_count;
        if (st == MDF_OK) {
            st = mdf_set_width(inst, 22);
        }
        fails += expect(st == MDF_OK && cap.write_count == write_count && cap.trace_count == trace_count,
                        "runtime-width autolink reflow does not emit before its boundary");
        if (st == MDF_OK) {
            st = mdf_finish_document(inst, &sink);
        }
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "runtime-width autolink reflow completes without capture feedback");
        fails += expect_trace_matches_writes(&cap,
                                             "runtime-width autolink reflow writes match traces");
        fails += expect(cap.out != NULL && strcmp(cap.out, expected) == 0,
                        "runtime-width autolink reflow wraps without replaying its committed separator");
        inst->destroy(inst);
    }
    capture_free(&cap);
    return fails;
}

static int test_fallback_link_punctuation_contract(void)
{
    static const char markdown[] = "[Centaurx](https://github.com/sa6mwa/centaurx).\n";
    static const char *const expected_writes[] = {
        "Centaurx",
        " ",
        "(https://github.com/sa6mwa/centaurx).",
        "\n"
    };
    static const size_t fragments[] = {1, 7};
    mdf_options opts;
    capture cap;
    capture split;
    mdf_status st;
    char *plain;
    size_t i;
    int mode;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 80;
    st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "one-byte fallback-link punctuation render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "fallback-link punctuation writes match traces");
    fails += expect_write_sequence(&cap, expected_writes,
                                   sizeof(expected_writes) / sizeof(expected_writes[0]),
                                   "fallback-link punctuation remains one emission");
    fails += expect_output_equals(&cap, "Centaurx (https://github.com/sa6mwa/centaurx).\n",
                                  "fallback-link punctuation remains attached when rendered");
    capture_free(&cap);
    for (mode = 0; mode < 3; mode++) {
        mdf_options_init(&opts);
        opts.ansi_mode = mode == 0 ? MDF_ANSI_OFF : MDF_ANSI_ON;
        opts.osc8 = 0;
        opts.boring = mode != 2;
        opts.width = 13;
        opts.margin_right = 1;
        st = render_capture(MDF_FORMAT_ANSI, &opts,
                            "([https://abcdef](x)) tail\n", 4096, &cap);
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "parenthesized URI fallback renders successfully");
        plain = cap.out == NULL ? NULL : strip_ansi(cap.out);
        fails += expect(plain != NULL && strcmp(plain, "(https://\nabcdef (x))\ntail\n") == 0,
                        "URI fallback keeps its first chunk with the opening parenthesis");
        free(plain);
        fails += expect_trace_matches_writes(&cap, "parenthesized URI fallback writes match traces");
        fails += expect_line_margins(cap.out, 0, opts.width - opts.margin_right, "URI fallback respects line width");
        for (i = 0; i < sizeof(fragments) / sizeof(fragments[0]); i++) {
            st = incremental_capture(&opts, "([https://abcdef](x)) tail\n", fragments[i], &split);
            fails += expect(st == MDF_OK && split.failed == 0,
                            "fragmented URI fallback renders successfully");
            fails += expect_trace_matches_writes(&split, "fragmented URI fallback writes match traces");
            fails += expect_capture_writes_equal(&split, &cap,
                                                 "URI fallback decisions survive fragmentation");
            capture_free(&split);
        }
        capture_free(&cap);
    }
    return fails;
}

static int check_link_layout(mdf_options *opts, const char *input, const char *expected)
{
    capture whole;
    capture fed;
    char *plain;
    int failed;

    failed = render_capture(MDF_FORMAT_ANSI, opts, input, strlen(input), &whole) != MDF_OK;
    failed |= incremental_capture(opts, input, 1, &fed) != MDF_OK;
    plain = whole.out ? strip_ansi(whole.out) : NULL;
    failed |= !plain || strcmp(plain, expected);
    failed |= expect_trace_matches_writes(&whole, input);
    failed |= expect_trace_matches_writes(&fed, input);
    failed |= expect_capture_writes_equal(&fed, &whole, input);
    if (failed)
        fprintf(stderr, "link punctuation: w=%d ansi=%d input=%s\nexpected=%sactual=%s\n",
                opts->width, opts->ansi_mode, input, expected, plain ? plain : "");
    free(plain);
    capture_free(&whole);
    capture_free(&fed);
    return failed;
}

/* A visible destination can use the last column. A delayed closer may
 * commit it before the punctuation, but must give the same layout as a
 * plain link. Exercise both sides of each wrap threshold. */
static int test_link_punctuation_margins(void)
{
    static const char *const markers[] = {"", "*", "**", "***", "_", "__"};
    static const int columns[] = {7, 8, 9, 13, 14, 20, 40, 80, 100, 120};
    static const char punctuation[] = ".)";
    mdf_options opts;
    char input[64];
    char expected[64];
    size_t i;
    size_t j;
    size_t k;
    int mode;

    mdf_options_init(&opts);
    opts.margin_left = 1;
    opts.margin_right = 1;
    opts.osc8 = 0;
    for (i = 0; i < sizeof(markers) / sizeof(markers[0]); i++) {
        for (j = 0; punctuation[j]; j++) {
            sprintf(input, "%s[docs](x)%s%c next", markers[i], markers[i], punctuation[j]);
            for (k = 0; k < sizeof(columns) / sizeof(columns[0]); k++) {
                opts.width = columns[k] + 2;
                sprintf(expected, " docs%s(x)%s%c%snext\n", columns[k] < 8 ? "\n " : " ",
                        columns[k] == 8 ? "\n " : "", punctuation[j],
                        columns[k] == 8 || columns[k] >= 14 ? " " : "\n ");
                for (mode = 0; mode < 3; mode++) {
                    opts.ansi_mode = mode ? MDF_ANSI_ON : MDF_ANSI_OFF;
                    opts.boring = mode == 1;
                    if (check_link_layout(&opts, input, expected)) return 1;
                }
            }
        }
    }
    return 0;
}

/* Fill the terminal exactly through the closing parenthesis, then
 * gradually make room for the punctuation, separator and following word. */
static int test_fallback_terminal_edge(void)
{
    static const char *const markers[] = {"", "**", "__"};
    static const int columns[] = {17, 20, 40, 80, 100, 120};
    mdf_options opts;
    char input[160];
    char expected[160];
    char url[128];
    const char *pad;
    size_t i;
    size_t j;
    int extra;
    int mode;

    mdf_options_init(&opts);
    opts.osc8 = 0;
    opts.margin_right = 0;
    for (i = 0; i < sizeof(columns) / sizeof(columns[0]); i++) {
        strcpy(url, "https://a.com/");
        memset(url + strlen(url), 'a', sizeof(url) - strlen(url));
        url[columns[i] - 4] = '\0'; /* x (URL) */
        for (j = 0; j < sizeof(markers) / sizeof(markers[0]); j++) {
            for (extra = 0; extra <= 4; extra++) {
                for (mode = 0; mode < 4; mode++) {
                    char punct;

                    opts.ansi_mode = mode & 1 ? MDF_ANSI_ON : MDF_ANSI_OFF;
                    opts.margin_left = mode & 2;
                    pad = opts.margin_left ? "  " : "";
                    punct = mode & 2 ? ')' : '.';
                    opts.width = columns[i] + opts.margin_left + extra;
                    sprintf(input, "%s[x](%s)%s%c Hi", markers[j], url, markers[j], punct);
                    if (extra == 0 || extra == 4)
                        sprintf(expected, "%sx (%s)%c Hi\n", pad, url, punct);
                    else
                        sprintf(expected, "%sx (%s)%c\n%sHi\n", pad, url, punct, pad);
                    if (check_link_layout(&opts, input, expected)) return 1;
                }
            }
        }
    }
    return 0;
}

static int test_parenthesized_link_wrap(void)
{
    static const struct { const char *input; const char *compact; } cases[] = {
        {"**foo**([link](https://a.com) and more)", "foo(link(https://a.com)andmore)"},
        {"([x](https://example.com))", "(x(https://example.com))"},
        {"([x](https://example.com) tail)", "(x(https://example.com)tail)"},
        {"([x](https://example.com)", "(x(https://example.com)"},
        {"([x](https://example.com).", "(x(https://example.com)."},
        {"[x](https://example.com).", "x(https://example.com)."},
        {"- ([x](https://example.com))", "-(x(https://example.com))"}
    };
    static const int margins[][2] = {{0, 0}, {0, 1}, {4, 1}, {2, 3}};
    mdf_options opts;
    capture whole;
    capture fed;
    size_t i;
    size_t m;
    int styled;
    int width;

    mdf_options_init(&opts);
    opts.osc8 = 0;
    for (m = 0; m < sizeof(margins) / sizeof(margins[0]); m++) {
        opts.margin_left = margins[m][0];
        opts.margin_right = margins[m][1];
        for (width = 18; width <= 32; width++) {
            opts.width = width;
            for (styled = 0; styled < 2; styled++) {
                opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
                for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
                    char *plain;
                    size_t j;
                    size_t n;
                    int failed;

                    failed = render_capture(MDF_FORMAT_ANSI, &opts, cases[i].input, 4096, &whole) != MDF_OK;
                    failed |= incremental_capture(&opts, cases[i].input, 1, &fed) != MDF_OK;
                    failed |= expect_trace_matches_writes(&whole, cases[i].input);
                    failed |= expect_trace_matches_writes(&fed, cases[i].input);
                    failed |= expect_capture_writes_equal(&fed, &whole, cases[i].input);
                    plain = whole.out ? strip_ansi(whole.out) : NULL;
                    if (plain && opts.margin_right)
                        failed |= expect_line_margins(plain, opts.margin_left, width - opts.margin_right, cases[i].input);
                    if (plain) {
                        n = 0;
                        for (j = 0; plain[j]; j++)
                            if (plain[j] != ' ' && plain[j] != '\n') plain[n++] = plain[j];
                        plain[n] = '\0';
                    }
                    failed |= !plain || strcmp(plain, cases[i].compact) != 0;
                    if (failed)
                        fprintf(stderr, "fallback w=%d margins=%d/%d styled=%d input=%s output=%s\n",
                                width, opts.margin_left, opts.margin_right, styled, cases[i].input, whole.out ? whole.out : "");
                    free(plain);
                    capture_free(&fed);
                    capture_free(&whole);
                    if (failed) return 1;
                }
            }
        }
    }
    return 0;
}

static int test_long_link_margin_contract(void)
{
#define LONG_LINK_URL "https://www.clasohlson.com/se/Netatmo-smart-vaderstation-WiFi/p/36-5561?msockid=3054df9ac0a06177121bc900c1fb60c4&utm_source=openai"
    static const char url[] = LONG_LINK_URL;
    static const char *const markdown[] = {
        "Text ([site](" LONG_LINK_URL ")).\n",
        "- Text ([site](" LONG_LINK_URL ")).\n",
        "1. Text ([site](" LONG_LINK_URL ")).\n",
        "> Text ([site](" LONG_LINK_URL ")).\n",
        "> - Text ([site](" LONG_LINK_URL ")).\n",
        "- Text [site](" LONG_LINK_URL ") tail.\n"
    };
#undef LONG_LINK_URL
    static const size_t fragments[] = {1, 7};
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    char *plain;
    char *compact;
    size_t i;
    size_t j;
    size_t off;
    size_t kept;
    int mode;
    int margin;
    int fails;

    fails = 0;
    for (mode = 0; mode < 3; mode++) {
        for (margin = 0; margin <= 2; margin += 2) {
            for (i = 0; i < sizeof(markdown) / sizeof(markdown[0]); i++) {
                mdf_options_init(&opts);
                opts.ansi_mode = mode == 0 ? MDF_ANSI_OFF : MDF_ANSI_ON;
                opts.boring = mode == 1;
                opts.osc8 = 0;
                opts.width = 31;
                opts.margin_right = 1;
                opts.margin_left = margin;
                st = render_capture(MDF_FORMAT_ANSI, &opts, markdown[i], 4096, &whole);
                fails += expect(st == MDF_OK && whole.failed == 0,
                                "long fallback link renders with configured margins");
                fails += expect_trace_matches_writes(&whole,
                                                     "long fallback link writes match traces");
                fails += expect_line_margins(whole.out, margin, opts.width - opts.margin_right,
                                            "long fallback link remains inside the configured width");
                plain = whole.out == NULL ? NULL : strip_ansi(whole.out);
                fails += expect(plain != NULL, "long fallback link has visible output");
                if (plain != NULL) {
                    fails += expect_not_contains(plain, "\n\n", "long fallback link has no extra blank line");
                    fails += expect_not_contains(plain, "\n    \n", "long list link has no empty continuation line");
                    fails += expect_not_contains(plain, "\n  >   \n", "long quoted list link has no empty continuation line");
                    fails += expect_not_contains(plain, "\n  > \n", "long quote link has no empty continuation line");
                    compact = (char *)malloc(strlen(plain) + 1);
                    fails += expect(compact != NULL, "long fallback link output can be checked");
                    if (compact != NULL) {
                        kept = 0;
                        for (off = 0; plain[off] != '\0'; off++) {
                            if (plain[off] != ' ' && plain[off] != '\n' && plain[off] != '>')
                                compact[kept++] = plain[off];
                        }
                        compact[kept] = '\0';
                        fails += expect_contains(compact, url,
                                                 "long fallback link retains every destination byte");
                        free(compact);
                    }
                    free(plain);
                }
                for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
                    st = render_capture(MDF_FORMAT_ANSI, &opts, markdown[i], fragments[j], &split);
                    fails += expect(st == MDF_OK && split.failed == 0,
                                    "fragmented long fallback link renders");
                    fails += expect_trace_matches_writes(&split,
                                                         "fragmented long fallback link writes match traces");
                    fails += expect_capture_writes_equal(&split, &whole,
                                                         "long fallback link decisions survive source fragments");
                    capture_free(&split);
                    st = incremental_capture(&opts, markdown[i], fragments[j], &split);
                    fails += expect(st == MDF_OK && split.failed == 0,
                                    "incremental long fallback link renders");
                    fails += expect_trace_matches_writes(&split,
                                                         "incremental long fallback link writes match traces");
                    fails += expect_capture_writes_equal(&split, &whole,
                                                         "long fallback link decisions survive feeds and flushes");
                    capture_free(&split);
                }
                capture_free(&whole);
            }
        }
    }
    return fails;
}

static int test_terminal_wrapped_links_contract(void)
{
#define TERMINAL_URL "https://www.clasohlson.com/se/Netatmo-smart-vaderstation-WiFi/p/36-5561?msockid=3054df9ac0a06177121bc900c1fb60c4&utm_source=openai"
    static const char *const markdown[] = {
        "Text ([site](" TERMINAL_URL ")). alpha beta gamma delta epsilon.\n",
        "- Text ([site](" TERMINAL_URL ")). alpha beta gamma delta epsilon.\n",
        "> - Text ([site](" TERMINAL_URL ")). alpha beta gamma delta epsilon.\n",
        "<" TERMINAL_URL "> alpha beta gamma delta epsilon.\n",
        TERMINAL_URL " alpha beta gamma delta epsilon.\n",
        "[" TERMINAL_URL "](" TERMINAL_URL ") alpha beta gamma delta epsilon.\n"
    };
    static const size_t fragments[] = {1, 7};
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    char *plain;
    size_t i;
    size_t j;
    int margin;
    int mode;
    int fails;

    fails = 0;
    for (mode = 0; mode < 3; mode++) {
        for (margin = 0; margin <= 6; margin += 2) {
            for (i = 0; i < sizeof(markdown) / sizeof(markdown[0]); i++) {
                mdf_options_init(&opts);
                opts.ansi_mode = mode == 0 ? MDF_ANSI_OFF : MDF_ANSI_ON;
                opts.boring = mode == 1;
                opts.width = 30;
                opts.margin_left = margin;
                st = render_capture(MDF_FORMAT_ANSI, &opts, markdown[i], 4096, &whole);
                fails += expect(st == MDF_OK && whole.failed == 0,
                                "terminal-wrapped link renders successfully");
                fails += expect_contains(whole.out, TERMINAL_URL,
                                         "zero-right-margin URL is byte-contiguous, without LF, spaces or SGR inside it");
                fails += expect_trace_matches_writes(&whole,
                                                     "terminal-wrapped link writes match traces");
                for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
                    st = incremental_capture(&opts, markdown[i], fragments[j], &split);
                    fails += expect(st == MDF_OK && split.failed == 0,
                                    "incremental terminal-wrapped link renders");
                    fails += expect_trace_matches_writes(&split,
                                                         "terminal-wrapped incremental writes match traces");
                    fails += expect_capture_writes_equal(&split, &whole,
                                                         "terminal wrap decisions survive feeds and flushes");
                    capture_free(&split);
                }
                capture_free(&whole);
            }
        }
    }
#undef TERMINAL_URL
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.width = 12;
    opts.margin_left = 2;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "[x](https://x/01234567890) abc defgh ijkl\n", 1, &whole);
    fails += expect(st == MDF_OK, "text after a naturally wrapped URL renders");
    plain = whole.out == NULL ? NULL : strip_ansi(whole.out);
    fails += expect(plain != NULL &&
                    strcmp(plain, "  x\n  (https://x/01234567890) abc defgh\n  ijkl\n") == 0,
                    "following words use the terminal cursor after natural URL wrapping");
    free(plain);
    fails += expect_trace_matches_writes(&whole, "natural wrap cursor regression writes match traces");
    capture_free(&whole);
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "[x](https://x/0123456789) abc defgh ijkl\n", 1, &whole);
    fails += expect(st == MDF_OK, "URL ending at the exact terminal edge renders");
    fails += expect_output_equals(&whole,
                                   "  x\n  (https://x/0123456789)\n  abc defgh\n  ijkl\n",
                                   "exact-edge URI preserves terminal delayed wrap when the next word is placed");
    fails += expect_trace_matches_writes(&whole, "exact-edge URL writes match traces");
    capture_free(&whole);
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "www.1234567890.com abc defgh ijkl\n", 1, &whole);
    fails += expect(st == MDF_OK, "bare www URL uses terminal autowrap");
    fails += expect_output_equals(&whole, "  www.1234567890.com abc\n  defgh ijkl\n",
                                   "words after a bare www URL use the physical continuation column");
    fails += expect_trace_matches_writes(&whole, "bare www URL writes match traces");
    capture_free(&whole);
    return fails;
}

static int test_scheme_relative_url_cursor_contract(void)
{
    static const char markdown[] = "//localhost/abcdefghijklmnopqrstuvwxyz a b c d e f\n";
    static const struct {
        int left;
        const char *expected;
    } cases[] = {
        {0, "//localhost/abcdefghijklmnopqrstuvwxyz a\nb c d e f\n"},
        {2, "  //localhost/abcdefghijklmnopqrstuvwxyz\n  a b c d e f\n"},
        {6, "      //localhost/abcdefghijklmnopqrstuvwxyz a b c d e f\n"}
    };
    static const size_t fragments[] = {1, 7};
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    char *plain;
    size_t i;
    size_t j;
    int mode;
    int fails;

    fails = 0;
    for (mode = 0; mode < 3; mode++) {
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            mdf_options_init(&opts);
            opts.ansi_mode = mode == 0 ? MDF_ANSI_OFF : MDF_ANSI_ON;
            opts.boring = mode == 1;
            opts.width = 20;
            opts.margin_left = cases[i].left;
            st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 4096, &whole);
            fails += expect(st == MDF_OK && whole.failed == 0, "scheme-relative URL renders");
            plain = whole.out == NULL ? NULL : strip_ansi(whole.out);
            fails += expect(plain != NULL && strcmp(plain, cases[i].expected) == 0,
                            "scheme-relative URL uses the physical column for following words");
            free(plain);
            fails += expect_contains(whole.out, "//localhost/abcdefghijklmnopqrstuvwxyz",
                                     "scheme-relative URL bytes stay contiguous");
            fails += expect_trace_matches_writes(&whole, "scheme-relative URL writes match traces");
            for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
                st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, fragments[j], &split);
                fails += expect(st == MDF_OK && split.failed == 0, "fragmented scheme-relative URL renders");
                fails += expect_trace_matches_writes(&split, "fragmented scheme-relative URL writes match traces");
                fails += expect_capture_writes_equal(&split, &whole, "scheme-relative URL source fragments preserve decisions");
                capture_free(&split);
                st = incremental_capture(&opts, markdown, fragments[j], &split);
                fails += expect(st == MDF_OK && split.failed == 0, "incremental scheme-relative URL renders");
                fails += expect_trace_matches_writes(&split, "incremental scheme-relative URL writes match traces");
                fails += expect_capture_writes_equal(&split, &whole, "scheme-relative URL feeds and flushes preserve decisions");
                capture_free(&split);
            }
            capture_free(&whole);
        }
    }
    return fails;
}

static int test_styled_prefixed_terminal_urls_contract(void)
{
#define STYLED_URL "https://example.com/abcdefghijklmnopqrstuvwxyz"
    static const struct {
        const char *markdown;
        const char *url;
        int width;
        const char *left2_output;
    } cases[] = {
        {"**" STYLED_URL "**\n", STYLED_URL, 12, NULL},
        {"*" STYLED_URL "* a b c d e f\n", STYLED_URL, 12,
         "  " STYLED_URL "\n  a b c d e\n  f\n"},
        {"***" STYLED_URL "***. a b c d e f\n", STYLED_URL, 12, NULL},
        {"__" STYLED_URL "__ a b c d e f\n", STYLED_URL, 12, NULL},
        /* Partial host styling is unsupported. The stars are address bytes. */
        {"**https://example**.com/abcdefghijklmnopqrstuvwxyz a b c d e f\n",
         "https://example**.com/abcdefghijklmnopqrstuvwxyz", 12, NULL},
        {"**https://example.com/a*b*c** next\n", "https://example.com/a*b*c", 12, NULL},
        {"https://abc.com/a?next=https://example.com/a\n", "https://abc.com/a?next=https://example.com/a", 14, NULL},
        {"**https://abc.com/a?next=https://example.com/a**\n", "https://abc.com/a?next=https://example.com/a", 14, NULL},
        {"*foo " STYLED_URL "*. end\n", STYLED_URL, 16, NULL},
        {"**foo https://x/a**. end\n", "https://x/a", 17, NULL},
        {"- **" STYLED_URL "** a b c d e f\n", STYLED_URL, 12, NULL},
        {"> **" STYLED_URL "** a b c d e f\n", STYLED_URL, 12, NULL},
        {"- //localhost/abcdefghijklmnopqrstuv a b c d e f\n", "//localhost/abcdefghijklmnopqrstuv", 20,
         "  - //localhost/abcdefghijklmnopqrstuv a\n    b c d e f\n"},
        {"> - //localhost/abcdefghijklmnopqrstuv a b c d e f\n", "//localhost/abcdefghijklmnopqrstuv", 20, NULL},
        {"**//localhost/abcdefghijklmnopqrstuv** a b c d e f\n", "//localhost/abcdefghijklmnopqrstuv", 20, NULL},
        {"//abcdefghijklmnopqrstuv a b c d e f\n", "//abcdefghijklmnopqrstuv", 12,
         "  //abcdefghijklmnopqrstuv a b c d e\n  f\n"},
        {"- //abcdefghijklmnopqrstuv a b c d e f\n", "//abcdefghijklmnopqrstuv", 12, NULL},
        {"**//abcdefghijklmnopqrstuv** a b c d e f\n", "//abcdefghijklmnopqrstuv", 12, NULL}
    };
#undef STYLED_URL
    static const size_t fragments[] = {1, 7};
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    char *plain;
    size_t i;
    size_t j;
    int margin;
    int mode;
    int before;
    int fails;

    fails = 0;
    for (mode = 0; mode < 3; mode++) {
        for (margin = 0; margin <= 6; margin += 2) {
            for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
                before = fails;
                mdf_options_init(&opts);
                opts.ansi_mode = mode == 0 ? MDF_ANSI_OFF : MDF_ANSI_ON;
                opts.boring = mode == 1;
                opts.width = cases[i].width;
                opts.margin_left = margin;
                st = render_capture(MDF_FORMAT_ANSI, &opts, cases[i].markdown, 4096, &whole);
                fails += expect(st == MDF_OK && whole.failed == 0, "styled/prefixed URL renders");
                fails += expect_contains(whole.out, cases[i].url, "styled/prefixed URL is byte-contiguous");
                fails += expect_write_contains(&whole, cases[i].url, "styled/prefixed URL is one decision emission");
                fails += expect_trace_matches_writes(&whole, "styled/prefixed URL sink writes match traces");
                if (margin == 2 && cases[i].left2_output != NULL) {
                    plain = whole.out == NULL ? NULL : strip_ansi(whole.out);
                    fails += expect(plain != NULL && strcmp(plain, cases[i].left2_output) == 0,
                                    "following words use the styled/prefixed URL's physical column");
                    free(plain);
                }
                for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
                    st = render_capture(MDF_FORMAT_ANSI, &opts, cases[i].markdown, fragments[j], &split);
                    fails += expect(st == MDF_OK && split.failed == 0, "fragmented styled/prefixed URL renders");
                    fails += expect_trace_matches_writes(&split, "fragmented styled/prefixed URL sink writes match traces");
                    fails += expect_capture_writes_equal(&split, &whole, "styled/prefixed URL preserves source decisions");
                    capture_free(&split);
                    st = incremental_capture(&opts, cases[i].markdown, fragments[j], &split);
                    fails += expect(st == MDF_OK && split.failed == 0, "incremental styled/prefixed URL renders");
                    fails += expect_trace_matches_writes(&split, "incremental styled/prefixed URL sink writes match traces");
                    fails += expect_capture_writes_equal(&split, &whole, "styled/prefixed URL preserves feed/flush decisions");
                    capture_free(&split);
                }
                capture_free(&whole);
                if (fails != before) {
                    fprintf(stderr, "  URL case %lu mode %d margin %d: %s",
                            (unsigned long)i, mode, margin, cases[i].markdown);
                }
            }
        }
        mdf_options_init(&opts);
        opts.ansi_mode = mode == 0 ? MDF_ANSI_OFF : MDF_ANSI_ON;
        opts.boring = mode == 1;
        opts.margin_left = 2;
        opts.margin_right = 2;
        /* Also hard-wrap URLs with a second scheme in the query. */
        for (i = 0; i < 10; i++) {
            opts.width = cases[i].width;
            st = render_capture(MDF_FORMAT_ANSI, &opts, cases[i].markdown, 1, &whole);
            fails += expect(st == MDF_OK && !whole.failed, "positive right margin still wraps styled URLs");
            fails += expect_line_margins(whole.out, 2, opts.width - 2, cases[i].markdown);
            if (mode == 2 && strncmp(cases[i].markdown, "*foo ", 5) == 0) {
                fails += expect_contains(whole.out, "\n  \033[3m\033[34mexample.com/", "URL continuation restores italics");
                fails += expect_contains(whole.out, "\n  \033[3m\033[34myz\033[0m. end", "dot follows the final reset");
            }
            fails += expect_trace_matches_writes(&whole, "hard-wrapped styled URL writes match traces");
            st = incremental_capture(&opts, cases[i].markdown, 1, &split);
            fails += expect(st == MDF_OK && !split.failed, cases[i].markdown);
            fails += expect_trace_matches_writes(&split, cases[i].markdown);
            fails += expect_capture_writes_equal(&split, &whole, cases[i].markdown);
            capture_free(&split);
            capture_free(&whole);
        }
        opts.margin_right = 0;
        opts.emission_buffer.initial_cap = 16;
        opts.emission_buffer.max_cap = 32;
        st = render_capture(MDF_FORMAT_ANSI, &opts, cases[0].markdown, 4096, &whole);
        fails += expect(st == MDF_ERROR_NOMEM && !whole.failed, "styled URL fails instead of splitting an oversized emission");
        fails += expect_no_write_contains(&whole, "https://", "oversized styled URL emits no partial URI");
        fails += expect_trace_matches_writes(&whole, "oversized styled URL writes match traces");
        st = incremental_capture(&opts, cases[0].markdown, 1, &split);
        fails += expect(st == MDF_ERROR_NOMEM && !split.failed, "incremental styled URL respects the emission bound");
        fails += expect_trace_matches_writes(&split, "incremental oversized styled URL writes match traces");
        fails += expect_capture_writes_equal(&split, &whole, "oversized styled URL preserves failure decisions across feeds");
        capture_free(&split);
        capture_free(&whole);
    }
    return fails;
}

static int test_link_destination_parentheses_contract(void)
{
    static const struct {
        const char *markdown;
        const char *url;
        const char *visible;
        const char *fallback;
    } cases[] = {
        {"David Teece’s [*Profiting from Technological Innovation*](https://doi.org/10.1016/0048-7333(86)90027-2) offers a stronger explanation of the commercial outcome than...\n",
         "https://doi.org/10.1016/0048-7333(86)90027-2",
         "David Teece’s Profiting from Technological Innovation offers a stronger explanation of the commercial outcome than...\n",
         "David Teece’s Profiting from Technological Innovation (https://doi.org/10.1016/0048-7333(86)90027-2) offers a stronger explanation of the commercial outcome than...\n"},
        {"[docs](https://x/a(b(c)d)e) tail\n", "https://x/a(b(c)d)e",
         "docs tail\n", "docs (https://x/a(b(c)d)e) tail\n"},
        {"([docs](https://x/a(b)c(d)e)).\n", "https://x/a(b)c(d)e",
         "(docs).\n", "(docs (https://x/a(b)c(d)e)).\n"},
        {"*before [docs](https://x/a(b)c) after*\n", "https://x/a(b)c",
         "before docs after\n", "before docs (https://x/a(b)c) after\n"},
        {"**[docs](https://x/a(b)c)**\n", "https://x/a(b)c",
         "docs\n", "docs (https://x/a(b)c)\n"},
        {"[docs](https://x/a\\(b\\)c) tail\n", "https://x/a(b)c",
         "docs tail\n", "docs (https://x/a(b)c) tail\n"},
        {"[docs](https://x/a\\)b) tail\n", "https://x/a)b",
         "docs tail\n", "docs (https://x/a)b) tail\n"},
        {"[docs](https://x/a\\(b) tail\n", "https://x/a(b",
         "docs tail\n", "docs (https://x/a(b) tail\n"},
        {"*before [docs](https://x/a\\)b) after*\n", "https://x/a)b",
         "before docs after\n", "before docs (https://x/a)b) after\n"},
        {"[docs](https://x/a(b)c)", "https://x/a(b)c",
         "docs\n", "docs (https://x/a(b)c)\n"},
        {"[broken](https://x/a(b)\n\n[docs](https://x/ok)\n", "https://x/ok",
         "[broken](https://x/a(b)\n\ndocs\n", "[broken](https://x/a(b)\n\ndocs (https://x/ok)\n"},
        {"[docs](https://x/a\\\\(b)c) tail\n", "https://x/a\\(b)c",
         "docs tail\n", "docs (https://x/a\\(b)c) tail\n"},
        {"[docs](https://x/a%28b%29c) tail\n", "https://x/a%28b%29c",
         "docs tail\n", "docs (https://x/a%28b%29c) tail\n"},
        {"[broken](https://x/a(b)", NULL,
         "[broken](https://x/a(b)\n", "[broken](https://x/a(b)\n"},
    };
    static const size_t chunks[] = {1, 2, 7};
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    char destination[256];
    char *plain;
    size_t i;
    size_t j;
    int variant;
    int fails;

    fails = 0;
    for (variant = 0; variant < 4; variant++) {
        mdf_options_init(&opts);
        opts.width = 240;
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = variant != 2;
        opts.osc8 = variant != 0;
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            st = render_capture(variant == 3 ? MDF_FORMAT_HTML : MDF_FORMAT_ANSI,
                                &opts, cases[i].markdown, 4096, &whole);
            fails += expect(st == MDF_OK && whole.failed == 0,
                            "parenthesized link destination renders successfully");
            if (variant != 3) {
                fails += expect_trace_matches_writes(&whole,
                                                     "parenthesized link sink writes match traces");
            }
            if (cases[i].url != NULL && variant != 0) {
                if (variant == 3) {
                    sprintf(destination, "href=\"%s\"", cases[i].url);
                } else {
                    sprintf(destination, "\033]8;;%s\033\\", cases[i].url);
                }
                fails += expect_contains(whole.out, destination,
                                         "hyperlink retains the complete parenthesized destination");
            }
            if (variant != 3) {
                plain = whole.out == NULL ? NULL : strip_ansi(whole.out);
                fails += expect(plain != NULL &&
                                strcmp(plain, variant == 0 ? cases[i].fallback : cases[i].visible) == 0,
                                "parenthesized link consumes only its closing delimiter");
                free(plain);
            }
            for (j = 0; j < sizeof(chunks) / sizeof(chunks[0]); j++) {
                st = render_capture(variant == 3 ? MDF_FORMAT_HTML : MDF_FORMAT_ANSI,
                                    &opts, cases[i].markdown, chunks[j], &split);
                fails += expect(st == MDF_OK && split.failed == 0,
                                "fragmented parenthesized link renders successfully");
                if (variant != 3) {
                    fails += expect_trace_matches_writes(&split,
                                                         "fragmented parenthesized link writes match traces");
                }
                fails += expect_capture_writes_equal(&split, &whole,
                                                     "link destination decisions survive input fragmentation");
                capture_free(&split);
                if (variant != 3) {
                    st = incremental_capture(&opts, cases[i].markdown, chunks[j], &split);
                    fails += expect(st == MDF_OK && split.failed == 0,
                                    "parenthesized link survives incremental flushes");
                    fails += expect_trace_matches_writes(&split,
                                                         "incremental parenthesized link writes match traces");
                    fails += expect_capture_writes_equal(&split, &whole,
                                                         "link destination decisions survive feed and flush boundaries");
                    capture_free(&split);
                }
            }
            capture_free(&whole);
        }
    }
    return fails;
}

static int test_table_link_destination_parentheses_contract(void)
{
    static const char markdown[] =
        "| Link | Text |\n| --- | --- |\n"
        "| [*DOI*](https://doi.org/10.1016/0048-7333(86)90027-2) | first |\n"
        "| [docs](https://x/a(b(c)d)e) | second |\n";
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    int mode;
    int format;
    int fails;

    fails = 0;
    for (mode = 0; mode < 2; mode++) {
        for (format = 0; format < 2; format++) {
            mdf_options_init(&opts);
            opts.width = 120;
            opts.ansi_mode = MDF_ANSI_ON;
            opts.osc8 = 1;
            opts.table_buffer_mode = mode == 0 ? MDF_TABLE_BUFFER_FULL : MDF_TABLE_BUFFER_ROW;
            st = render_capture(format == 0 ? MDF_FORMAT_ANSI : MDF_FORMAT_HTML,
                                &opts, markdown, 4096, &whole);
            fails += expect(st == MDF_OK && whole.failed == 0,
                            "table mode preserves parenthesized link destinations");
            fails += expect_contains(whole.out,
                                     format == 0 ? "\033]8;;https://doi.org/10.1016/0048-7333(86)90027-2\033\\" :
                                                   "href=\"https://doi.org/10.1016/0048-7333(86)90027-2\"",
                                     "table DOI hyperlink retains its complete destination");
            fails += expect_contains(whole.out,
                                     format == 0 ? "\033]8;;https://x/a(b(c)d)e\033\\" :
                                                   "href=\"https://x/a(b(c)d)e\"",
                                     "later table hyperlink retains nested parentheses");
            st = render_capture(format == 0 ? MDF_FORMAT_ANSI : MDF_FORMAT_HTML,
                                &opts, markdown, 1, &split);
            fails += expect(st == MDF_OK && split.failed == 0,
                            "fragmented table parenthesized link renders successfully");
            if (format == 0) {
                fails += expect_trace_matches_writes(&whole,
                                                     "table parenthesized link writes match traces");
                fails += expect_trace_matches_writes(&split,
                                                     "fragmented table parenthesized link writes match traces");
            }
            fails += expect_capture_writes_equal(&split, &whole,
                                                 "configured table mode is independent of input fragments");
            capture_free(&whole);
            capture_free(&split);
        }
    }
    return fails;
}

static int test_osc8_link_wrapping_contract(void)
{
    static const struct {
        const char *markdown;
        int width;
        const char *expected;
    } cases[] = {
        {"abc (se [tabellbilagan](https://x))\n", 21, "abc (se\ntabellbilagan)\n"},
        {"abc ([tabellbilagan](https://x))\n", 18, "abc\n(tabellbilagan)\n"},
        {"abc ([tabellbilagan](https://x))\n", 19, "abc (tabellbilagan)\n"},
        {"abc (se [tabellbilagan](https://x)).\n", 22, "abc (se\ntabellbilagan).\n"},
        {"abc (se [a tabellbilagan](https://x))\n", 23, "abc (se a\ntabellbilagan)\n"},
        {"abc (se [**tabellbilagan**](https://x))\n", 21, "abc (se\ntabellbilagan)\n"},
        {"abc (se [`tabellbilagan`](https://x))\n", 21, "abc (se\ntabellbilagan)\n"},
        {"abc (se [tabellbilagan](https://x))", 21, "abc (se\ntabellbilagan)\n"},
        {"abc [tabellbilagan](https://x)\n", 17, "abc tabellbilagan\n"},
        {"abc [tabellbilagan](https://x), tail\n", 17, "abc\ntabellbilagan,\ntail\n"},
        {"abc (se [tabellbilagan](https://x)))\n", 22, "abc (se\ntabellbilagan))\n"},
        {"abc (se [räksmörgås](https://x))\n", 18, "abc (se\nräksmörgås)\n"},
        {"abc (se [界界界](https://x))\n", 14, "abc (se\n界界界)\n"},
        {"x [tabellbilagan](https://x))\n", 13, "x\ntabellbilagan\n)\n"},
        {"([](https://x))\n", 80, "()\n"},
        {"([](https://x)) tail\n", 80, "() tail\n"},
        {"abc [hello**world**](https://x)\n", 10, "abc\nhelloworld\n"},
        {"abc [hello**world**](https://x)\n", 14, "abc helloworld\n"},
        {"[**https://example.com**](https://x)\n", 8, "https://\nexample.\ncom\n"},
        {"([https://x](https://x))\n", 8, "(\nhttps://\nx)\n"},
        {"([https://x](https://x))\n", 9, "(\nhttps://x\n)\n"},
        {"([https://x](https://x))\n", 10, "(https://x\n)\n"},
        {"([https://x](https://x))\n", 11, "(https://x)\n"},
        {"abc ([https://x](https://x))\n", 8, "abc\n(\nhttps://\nx)\n"},
        {"[**https://example.com**](https://x)\n", 80, "https://example.com\n"},
        {"[**https://example.com**](https://x)\n", 7, "https\n://exam\nple.com\n"},
        {"[**https://example.com**](https://x)\n", 3, "htt\nps\n://\nexa\nmpl\ne.c\nom\n"},
        {"[http**s://example.com**](https://x)\n", 8, "https://\nexample.\ncom\n"},
        {"[http**s:**//example.com](https://x)\n", 8, "https://\nexample.\ncom\n"},
        {"[https:**/**/example.com](https://x)\n", 8, "https://\nexample.\ncom\n"},
        {"[https:/**/example.com**](https://x)\n", 7, "https\n://exam\nple.com\n"},
        {"[https:**/**/example.com](https://x)\n", 7, "https\n://exam\nple.com\n"},
        {"[one:`/`two](https://x)\n", 6, "one:\n/two\n"},
        {"[**one:/two**](https://x)\n", 6, "one:\n/two\n"},
        {"[https:**/**](https://x)\n", 7, "https:/\n"},
        {"> [**https://x**](https://x)\n", 8, ">\n> https\n> ://x\n"},
        {"[\"**https://x**\"](https://x)\n", 8, "\"https\n://x\"\n"},
        {"[\"**https://**\"](https://x)\n", 9, "\"https\n://\"\n"},
        {"abc [hello**world**](https://x))\n", 11, "abc\nhelloworld)\n"},
        {"abc [hello**world**](https://x))\n", 10, "abc\nhelloworld\n)\n"},
        {"abc [he**llo wor**ld](https://x))\n", 9, "abc hello\nworld)\n"},
        {"abc [hello`world`](https://x))\n", 11, "abc\nhelloworld)\n"},
        {"([hello**world**](https://x))\n", 12, "(helloworld)\n"},
        {"([hello**world**](https://x))\n", 10, "(\nhelloworld\n)\n"},
        {"([abcd ef](https://x))\n", 4, "(\nabcd\nef)\n"},
        {"[\"hello\"](https://x)\n", 6, "\"hell\no\"\n"},
        {"['hello'](https://x)\n", 6, "'hell\no'\n"},
        {"[“hello”](https://x)\n", 6, "“hell\no”\n"},
        {"[‘hello’](https://x)\n", 6, "‘hell\no’\n"},
        {"[\"hel**lo**\"](https://x)\n", 6, "\"hell\no\"\n"},
        {"[“he**llo**”](https://x)\n", 6, "“hell\no”\n"},
        {"[ab\"cd](https://x)\n", 3, "ab\n\"cd\n"},
        {"> [\"a\"](https://x)\n", 3, ">\n> \"\n> a\n> \"\n"},
        {"abc [  hi](https://x)\n", 80, "abc   hi\n"},
        {"abc [  hi](https://x)\n", 8, "abc   hi\n"},
        {"abc [  hi](https://x)\n", 6, "abc \nhi\n"},
        {"[  hi](https://x)\n", 80, "  hi\n"},
        {"abc [  hi there](https://x) end\n", 80, "abc   hi there end\n"},
        {"abc [  **hi** there](https://x)\n", 6, "abc \nhi\nthere\n"},
        {"abc [  **hi** there](https://x)\n", 80, "abc   hi there\n"},
        {"abc [  ](https://x) end\n", 80, "abc    end\n"},
        {"([  hi](https://x))\n", 80, "(  hi)\n"},
        {"[abc](x)?\"\n", 4, "abc\n?\"\n"},
        {"[abc](x)!'\n", 4, "abc\n!'\n"},
        {"[abc](x).\"\n", 4, "abc\n.\"\n"},
        {"[abc](x),\"\n", 4, "abc\n,\"\n"},
        {"[abc](x);'\n", 4, "abc\n;'\n"},
        {"[abc](x):\"\n", 4, "abc\n:\"\n"},
        {"[abc](x)?\"\n", 5, "abc?\"\n"},
        {"[abc](x)?\" tail\n", 4, "abc\n?\"\ntail\n"},
        {"[abc](x)??\"\n", 4, "abc\n??\"\n"},
        {"[abc](x)?\"\"\n", 4, "abc\n?\"\"\n"},
        {"[abc](x)?\"", 4, "abc\n?\"\n"},
        {"[abc](x)?”\n", 4, "abc\n?”\n"},
        {"[abc](x)!’\n", 4, "abc\n!’\n"},
        {"[abc](x)?“\n", 4, "abc\n?“\n"},
        {"[abc](x)!‘\n", 4, "abc\n!‘\n"},
        {"[abc](x)?” tail\n", 4, "abc\n?”\ntail\n"},
        {"[abc](x)?d\n", 4, "abc?\nd\n"},
        {"[abc](x)\"\n", 4, "abc\"\n"},
        {"[abc](x)????\"\n", 4, "abc\n???\n?\"\n"},
        {"[abc](x)????”\n", 4, "abc\n???\n?”\n"},
        {"[abc](x)?—\n", 4, "abc?\n—\n"},
        {"[abc](x)?€\n", 4, "abc?\n€\n"},
        {"[abc](x)?é\n", 4, "abc?\né\n"},
        {"[abc](x)?界\n", 4, "abc?\n界\n"},
        {"[abc](x)?)\"\n", 4, "abc?\n)\"\n"},
        {"> [a](x)?\"\n", 4, "> a\n> ?\"\n"},
        {"> [a](x)?”\n", 4, "> a\n> ?”\n"},
    };
    static const size_t chunks[] = {1, 2, 7, 4096};
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    char *plain;
    size_t i;
    size_t j;
    int boring;
    int margin;
    int variant;
    int fails;

    fails = 0;
    for (variant = 0; variant < 4; variant++) {
        boring = variant % 2;
        margin = variant / 2;
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            char *expected;
            size_t source_pos;
            size_t expected_pos;

            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.osc8 = 1;
            opts.boring = boring;
            opts.margin_left = margin ? 2 : 0;
            opts.margin_right = margin ? 3 : 0;
            opts.width = cases[i].width + opts.margin_left + opts.margin_right;
            expected = (char *)malloc(strlen(cases[i].expected) * 3 + 3);
            fails += expect(expected != NULL, "margin-adjusted link expectation allocates");
            if (expected == NULL) continue;
            expected_pos = 0;
            for (source_pos = 0; cases[i].expected[source_pos] != '\0'; source_pos++) {
                if (margin && (source_pos == 0 || cases[i].expected[source_pos - 1] == '\n')) {
                    expected[expected_pos++] = ' ';
                    expected[expected_pos++] = ' ';
                }
                expected[expected_pos++] = cases[i].expected[source_pos];
            }
            expected[expected_pos] = '\0';
            st = render_capture(MDF_FORMAT_ANSI, &opts, cases[i].markdown, 4096, &whole);
            fails += expect(st == MDF_OK && whole.failed == 0,
                            "OSC8 link wrapping renders successfully");
            fails += expect_trace_matches_writes(&whole,
                                                 "OSC8 link wrapping writes match traces");
            if (strstr(cases[i].expected, "://") != NULL) {
                size_t write_idx;
                size_t separators;

                separators = 0;
                for (write_idx = 0; write_idx < whole.write_count; write_idx++) {
                    char *visible;

                    visible = strip_ansi(whole.writes[write_idx].data);
                    fails += expect(visible != NULL, "URI decision text is available");
                    if (visible != NULL && strstr(visible, "://") != NULL) separators++;
                    free(visible);
                }
                if (strstr(cases[i].markdown, "[https://") == NULL) {
                    fails += expect(separators == 1, "styled URI separator stays in one sink decision");
                }
                fails += expect_line_margins(whole.out, opts.margin_left,
                                             opts.width - opts.margin_right,
                                             "styled URI decisions respect content width");
            }
            if (strstr(cases[i].markdown, "abc [  ") != NULL) {
                const char *separator;
                const char *opening;

                separator = whole.out == NULL ? NULL : strstr(whole.out, "abc ");
                opening = whole.out == NULL ? NULL : strstr(whole.out, "\033]8;;https://x\033\\");
                fails += expect(separator != NULL && opening != NULL && separator < opening,
                                "separator before leading label spaces is outside the hyperlink");
            }
            if (strstr(cases[i].markdown, "hello**world**") != NULL ||
                strstr(cases[i].markdown, "hello`world`") != NULL) {
                size_t write_idx;
                size_t complete_words;

                complete_words = 0;
                for (write_idx = 0; write_idx < whole.write_count; write_idx++) {
                    if (strstr(whole.writes[write_idx].data, "hello") != NULL &&
                        strstr(whole.writes[write_idx].data, "world") != NULL) complete_words++;
                }
                fails += expect(complete_words == 1,
                                "mixed-style link word is one sink decision");
            }
            plain = whole.out == NULL ? NULL : strip_ansi(whole.out);
            fails += expect(plain != NULL && strcmp(plain, expected) == 0,
                            "OSC8 link wraps with its closing punctuation");
            if (plain != NULL && strcmp(plain, expected) != 0) {
                fprintf(stderr, "source: %s\nexpected: %sactual: %s", cases[i].markdown,
                        expected, plain);
            }
            free(plain);
            free(expected);
            for (j = 0; j < sizeof(chunks) / sizeof(chunks[0]); j++) {
                st = incremental_capture(&opts, cases[i].markdown, chunks[j], &split);
                fails += expect(st == MDF_OK && split.failed == 0,
                                "fragmented OSC8 link wrapping renders successfully");
                fails += expect_trace_matches_writes(&split,
                                                     "fragmented OSC8 link writes match traces");
                fails += expect_capture_writes_equal(&split, &whole,
                                                     "OSC8 link decisions survive feed and flush boundaries");
                capture_free(&split);
            }
            capture_free(&whole);
        }
    }

    for (variant = 0; variant < 4; variant++) {
        static const char prefix[] = "abc (se [a tabellbilagan](https://x)";
        mdf *inst;
        mdf_sink sink;
        size_t writes_before_geometry;

        inst = NULL;
        memset(&whole, 0, sizeof(whole));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.osc8 = 1;
        opts.boring = variant % 2;
        opts.width = 23;
        opts.write_trace.userdata = &whole;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &whole;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        if (st == MDF_OK) st = mdf_feed(inst, prefix, strlen(prefix), &sink);
        if (st == MDF_OK) st = mdf_flush(inst, &sink);
        fails += expect(st == MDF_OK, "pending OSC8 final word feeds and flushes successfully");
        plain = whole.out == NULL ? NULL : strip_ansi(whole.out);
        fails += expect(plain != NULL && strcmp(plain, "abc (se a") == 0,
                        "earlier link word reaches the sink immediately");
        free(plain);
        fails += expect_no_write_contains(&whole, "tabellbilagan",
                                         "only the final link word waits for its suffix");
        writes_before_geometry = whole.write_count;
        if (st == MDF_OK) st = mdf_set_geometry(inst, variant < 2 ? 21 : 14, 2, 3);
        fails += expect(st == MDF_OK && whole.write_count == writes_before_geometry,
                        "pending link geometry changes do not emit before the suffix decision");
        if (st == MDF_OK) st = mdf_feed(inst, ")\n", 2, &sink);
        if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
        fails += expect(st == MDF_OK && whole.failed == 0,
                        "pending OSC8 final word finishes successfully");
        if (variant < 2) {
            fails += expect_write_contains(&whole, opts.boring ? "tabellbilagan\033]8;;\033\\)" :
                                           "tabellbilagan\033]8;;\033\\\033[0m)",
                                           "final link word and closing punctuation use one sink write");
        }
        fails += expect_no_write_contains(&whole, "a tabellbilagan",
                                         "link words are separate sink decisions");
        fails += expect_trace_matches_writes(&whole, "pending OSC8 final word writes match traces");
        plain = whole.out == NULL ? NULL : strip_ansi(whole.out);
        fails += expect(plain != NULL && strcmp(plain, variant < 2 ? "abc (se a\n  tabellbilagan)\n" :
                                               "abc (se a\n  tabellbil\n  agan)\n") == 0,
                        "pending link uses the geometry current at its suffix decision");
        free(plain);
        if (inst != NULL) inst->destroy(inst);
        capture_free(&whole);
    }
    {
        char emission_buffer[20];

        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.osc8 = 1;
        opts.boring = 1;
        opts.width = 80;
        opts.emission_buffer.data = emission_buffer;
        opts.emission_buffer.cap = sizeof(emission_buffer);
        opts.emission_buffer.max_cap = sizeof(emission_buffer);
        opts.emission_buffer.fixed = 1;
        st = render_capture(MDF_FORMAT_ANSI, &opts,
                            "[tabellbilagan](https://x))\n", 1, &whole);
        fails += expect(st == MDF_ERROR_NOMEM && whole.failed == 0,
                        "link suffix cannot exceed the fixed emission buffer");
        fails += expect_no_write_contains(&whole, "tabellbilagan",
                                         "oversized link decision never bypasses the emission buffer");
        fails += expect_trace_matches_writes(&whole,
                                             "bounded link failure keeps sink and trace identity");
        capture_free(&whole);

        opts.width = 40;
        st = render_capture(MDF_FORMAT_ANSI, &opts,
                            "[abcdefghij](https://x)!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!! tail\n", 1, &whole);
        fails += expect(st == MDF_ERROR_NOMEM && whole.failed == 0,
                        "overflow suffix portion cannot exceed the fixed emission buffer");
        fails += expect_write_contains(&whole, "abcdefghij",
                                       "bounded overflow failure occurs after the label decision");
        fails += expect_no_write_contains(&whole, "!",
                                         "oversized suffix decision never bypasses the emission buffer");
        fails += expect_trace_matches_writes(&whole,
                                             "bounded suffix failure keeps sink and trace identity");
        capture_free(&whole);
    }
    return fails;
}

static int test_osc8_link_allocation_contract(void)
{
    static const char *const inputs[] = {
        "[hello](https://x) tail\n",
        "([  **hello** world](https://x)) tail\n",
        "[abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz](https://x)) tail\n"
    };
    mdf_options opts;
    failing_allocator allocator;
    chunk_source data;
    mdf_source source;
    mdf_sink sink;
    capture cap;
    mdf *inst;
    mdf_status st;
    size_t i;
    size_t step;
    size_t off;
    int mode;
    int boring;
    int fails;

    fails = 0;
    for (boring = 0; boring < 2; boring++) {
        for (mode = 0; mode < 2; mode++) {
            for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
                for (step = 1; step < 128; step++) {
                    memset(&allocator, 0, sizeof(allocator));
                    memset(&cap, 0, sizeof(cap));
                    inst = NULL;
                    mdf_options_init(&opts);
                    opts.ansi_mode = MDF_ANSI_ON;
                    opts.osc8 = 1;
                    opts.boring = boring;
                    opts.width = 40;
                    opts.allocator.userdata = &allocator;
                    opts.allocator.alloc = failing_alloc;
                    opts.allocator.realloc = NULL;
                    opts.allocator.free = failing_free;
                    opts.write_trace.userdata = &cap;
                    opts.write_trace.emit = capture_trace;
                    sink.userdata = &cap;
                    sink.write = capture_write;
                    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
                    fails += expect(st == MDF_OK, "allocation-failure OSC8 renderer creates");
                    if (st != MDF_OK) {
                        capture_free(&cap);
                        break;
                    }
                    allocator.fail_at = allocator.calls + step;
                    if (mode == 0) {
                        data.src = inputs[i];
                        data.len = strlen(inputs[i]);
                        data.off = 0;
                        data.chunk = 4096;
                        source.userdata = &data;
                        source.read = chunk_read;
                        st = mdf_render(inst, &source, &sink);
                    } else {
                        for (off = 0; st == MDF_OK && off < strlen(inputs[i]); off++) {
                            st = mdf_feed(inst, inputs[i] + off, 1, &sink);
                            if (st == MDF_OK) st = mdf_flush(inst, &sink);
                        }
                        if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
                    }
                    if (allocator.failed) {
                        fails += expect(st == MDF_ERROR_NOMEM,
                                        "OSC8 allocation failure returns NOMEM with a successful sink");
                        /* Whole-document parser startup may return NOMEM
                         * before supplying a renderer diagnostic. Every
                         * renderer failure and incremental failure must
                         * carry the accurate diagnostic. */
                        if (mode != 0 || inst->error(inst)[0] != '\0') {
                            fails += expect(strcmp(inst->error(inst), "out of memory") == 0,
                                            "OSC8 allocation failure reports out of memory");
                        }
                        if (st != MDF_ERROR_NOMEM) {
                            fprintf(stderr, "allocation step %lu mode %d boring %d input %lu: %s\n",
                                    (unsigned long)step, mode, boring, (unsigned long)i, inst->error(inst));
                        }
                    } else {
                        fails += expect(st == MDF_OK, "OSC8 rendering succeeds without allocation failure");
                    }
                    fails += expect(cap.failed == 0, "allocation regression sink always succeeds");
                    fails += expect_trace_matches_writes(&cap,
                                                         "allocation failures preserve sink and trace identity");
                    inst->destroy(inst);
                    fails += expect(allocator.live == 0, "failed OSC8 rendering releases all allocations");
                    capture_free(&cap);
                    if (!allocator.failed) break;
                }
                fails += expect(step > 1 && step < 128,
                                "OSC8 allocation sweep exercises failures and reaches success");
            }
        }
    }
    return fails;
}

static int test_osc8_split_link_buffer_contract(void)
{
    static const char *const inputs[] = {
        "[abcdefghijklmnopqrstuvwxyz](https://x)\n",
        "[abcdefgh**ijklmnop**qrstuvwxyz](https://x)) tail\n"
    };
    static const size_t capacities[] = {24, 32, 40, 96};
    static const size_t fragments[] = {1, 7};
    char emission_buffer[96];
    mdf_options opts;
    chunk_source data;
    mdf_source source;
    mdf_sink sink;
    mdf *inst;
    capture whole;
    capture split;
    mdf_status st;
    size_t i;
    size_t j;
    size_t k;
    size_t write_idx;
    int boring;
    int fails;

    fails = 0;
    for (boring = 0; boring < 2; boring++) {
        for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
            for (j = 0; j < sizeof(capacities) / sizeof(capacities[0]); j++) {
                mdf_options_init(&opts);
                opts.ansi_mode = MDF_ANSI_ON;
                opts.osc8 = 1;
                opts.boring = boring;
                opts.width = 8;
                opts.emission_buffer.data = emission_buffer;
                opts.emission_buffer.cap = capacities[j];
                opts.emission_buffer.max_cap = capacities[j];
                opts.emission_buffer.fixed = 1;
                memset(&whole, 0, sizeof(whole));
                inst = NULL;
                opts.write_trace.userdata = &whole;
                opts.write_trace.emit = capture_trace;
                sink.userdata = &whole;
                sink.write = capture_write;
                data.src = inputs[i];
                data.len = strlen(inputs[i]);
                data.off = 0;
                data.chunk = 4096;
                source.userdata = &data;
                source.read = chunk_read;
                st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
                if (st == MDF_OK) st = mdf_render(inst, &source, &sink);
                if (st == MDF_ERROR_NOMEM && inst != NULL) {
                    fails += expect(strcmp(inst->error(inst), "out of memory") == 0,
                                    "split label capacity failure reports out of memory");
                }
                if (inst != NULL) inst->destroy(inst);
                fails += expect(st == MDF_OK || st == MDF_ERROR_NOMEM,
                                "split link capacity failure is NOMEM, never a sink error");
                if (boring == 0 && capacities[j] == 24) {
                    fails += expect(st == MDF_ERROR_NOMEM,
                                    "styled split label exceeds the 24-byte emission buffer");
                }
                if (capacities[j] == sizeof(emission_buffer)) {
                    fails += expect(st == MDF_OK, "split label fits the larger fixed emission buffer");
                }
                fails += expect(whole.failed == 0, "bounded split label sink succeeds");
                fails += expect_trace_matches_writes(&whole,
                                                     "bounded split label writes match traces");
                for (write_idx = 0; write_idx < whole.write_count; write_idx++) {
                    fails += expect(whole.writes[write_idx].len <= capacities[j],
                                    "split label never bypasses the fixed emission buffer");
                }
                for (k = 0; k < sizeof(fragments) / sizeof(fragments[0]); k++) {
                    mdf_status split_st;

                    split_st = incremental_capture(&opts, inputs[i], fragments[k], &split);
                    fails += expect(split_st == st && split.failed == 0,
                                    "fragmented split label preserves bounded-buffer status");
                    fails += expect_trace_matches_writes(&split,
                                                         "bounded fragmented split writes match traces");
                    fails += expect_capture_writes_equal(&split, &whole,
                                                         "bounded split decisions survive fragmentation");
                    capture_free(&split);
                }
                capture_free(&whole);
            }
        }
    }
    return fails;
}

static int test_attached_entity_limits(void)
{
    static const struct {
        const char *markdown;
        const char *visible;
        size_t preceding_word;
        size_t decided;
    } cases[] = {
        {"a*b*c*d&amp;*foo", "abcd&amp;foo", 0, 9},
        {"a*b*c*&amp;*foo", "abc&amp;foo", 0, 8},
        {"a*b*c*d*&amp;foo", "abcd&foo", 0, 4},
        {"a*b*c**d&amp;**foo", "abcd&amp;foo", 0, 9},
        {"a*b*c*d&nbsp;*foo", "abcd&nbsp;foo", 0, 10},
        {"a*b*:_d&amp;_foo", "ab:d&amp;foo", 3, 3},
        {"a/b?c*d&amp;*foo", "a/b?cd&amp;foo", 4, 11},
        {"a/b?c*d&amp;*foo.io", "a/b?cd&amp;foo.io", 4, 11},
        {"a*b*c*d&amp;*foo&amp;bar", "abcd&amp;foo&bar", 0, 9}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    size_t limit;
    size_t keep;
    size_t resolved;
    int bytewise;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.osc8 = 0;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        /* Four bytes forces file backing. Higher limits cut the word at
         * every visible byte while still allowing the next word to fit. */
        for (limit = 4; limit <= strlen(cases[i].visible); limit++) {
            /* A colon or question mark that ends a word renews its budget. */
            keep = cases[i].preceding_word + limit;
            if (limit == 4 || keep > strlen(cases[i].visible)) keep = strlen(cases[i].visible);
            for (bytewise = 0; bytewise <= 1; bytewise++) {
                memset(&cap, 0, sizeof(cap));
                if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
                fails += expect(mdf_set_word_buffer(inst, limit, limit != 4) == MDF_OK, "set attached word limit");
                if (bytewise) fails += feed_bytewise(inst, &sink, &cap, cases[i].markdown);
                else fails += expect(mdf_feed(inst, cases[i].markdown, strlen(cases[i].markdown), &sink) == MDF_OK,
                                     cases[i].markdown);
                resolved = cases[i].decided < keep ? cases[i].decided : keep;
                fails += expect(cap.out_len == resolved && !memcmp(cap.out, cases[i].visible, resolved),
                                cases[i].markdown);
                fails += expect_trace_matches_writes(&cap, cases[i].markdown);
                fails += feed_checked_byte(inst, &sink, &cap, " ");
                fails += expect(cap.out_len == keep && memcmp(cap.out, cases[i].visible, keep) == 0,
                                cases[i].markdown);
                fails += feed_bytewise(inst, &sink, &cap, "after");
                fails += expect(mdf_finish_document(inst, &sink) == MDF_OK &&
                                cap.out_len == keep + 7 && memcmp(cap.out + keep, " after\n", 7) == 0,
                                "truncation preserves the separator and next word");
                fails += expect_trace_matches_writes(&cap, cases[i].markdown);
                inst->destroy(inst);
                capture_free(&cap);
            }
        }
    }
    return fails;
}

static int test_punctuation_token_boundaries(void)
{
    static const struct {
        const char *text;
        size_t limit;
        const char *writes[13];
        size_t count;
        size_t decision;
        size_t decided_writes;
    } cases[] = {
        {"abc:\"xyz", 4, {"abc:", "\n"}, 2, 0, 0},
        {"abc:\\\"xyz", 4, {"abc:", "\n"}, 2, 0, 0},
        {"abc:&quot;xyz", 4, {"abc:", "\n"}, 2, 0, 0},
        {"https:&quot;xyz", 4, {"http", "\n"}, 2, 0, 0},
        {"http:\\'xyz", 8, {"http:'xy", "\n"}, 2, 0, 0},
        {"abc,&quot;xyz", 6, {"abc,\"x", "\n"}, 2, 0, 0},
        {"abc;\\\"xyz", 6, {"abc;\"x", "\n"}, 2, 0, 0},
        {"abc:&qux", 4, {"abc:", "&qux", "\n"}, 3, 8, 1},
        {"abc;\\*", 4, {"abc;", "*", "\n"}, 3, 6, 1},
        {"- a:&amp;", 2, {"-", " ", "a:", "&", "\n"}, 5, 6, 3},
        {"-  a:&amp;", 2, {"-", " ", "a:", "&", "\n"}, 5, 7, 3},
        {"a:&amp;", 2, {"a:", "&", "\n"}, 3, 4, 1},
        {"a,(b", 2, {"a,", "(b", "\n"}, 3, 3, 1},
        {"a;[b", 2, {"a;", "[b", "\n"}, 3, 3, 1},
        {"_Note:_important_, please_", 80, {"Note:", "important", ",", " ", "please", "\n"}, 6, 8, 1},
        {"_Note：_重要_, please_ now", 4, {"Note", " ", "plea", " ", "now", "\n"}, 6, 12, 1},
        {"_Note;_ok_, next_", 80, {"Note;", "ok", ",", " ", "next", "\n"}, 6, 8, 1},
        {"_a&#160;_foo after", 4, {"a&#1", " ", "afte", "\n"}, 4, 13, 1},
        {"*ab**cd**ef**gh** end* now", 4, {"ab", "cd", " ", "end", " ", "now", "\n"}, 7, 5, 1},
        {"*ab**cd**ef**gh** end* now", 2, {"ab", " ", "en", " ", "no", "\n"}, 6, 5, 1},
        {"*one**two words* next", 80, {"one", "two", " ", "words", " ", "next", "\n"}, 7, 6, 1},
        {"*[x](url)**text* after", 80, {"x", " ", "(url)", "text", " ", "after", "\n"}, 7, 9, 2},
        {"**Note:***important* text", 80, {"Note:", "important", " ", "text", "\n"}, 5, 10, 1},
        {"**Note:****bold** end", 80, {"Note:", "bold", " ", "end", "\n"}, 5, 10, 1},
        {"__Note:____bold__ end", 7, {"Note:", "bo", " ", "end", "\n"}, 5, 10, 1},
        {"**See (**Note:** read this) carefully** now", 80,
         {"See", " ", "(", "Note:", " ", "read", " ", "this)", " ", "carefully", " ", "now", "\n"}, 13, 6, 1},
        {"**See abc(**Note:** read) now** end", 3,
         {"See", " ", "abc", " ", "rea", " ", "now", " ", "end", "\n"}, 10, 6, 1},
        {"*a **b\302\240***c*** d** e* f", 3,
         {"a", " ", "b\302\240", " ", "d", " ", "e", " ", "f", "\n"}, 10, 3, 1},
        {"*a **b\302\240***c*** d** e* f", 1,
         {"a", " ", "b", " ", "d", " ", "e", " ", "f", "\n"}, 10, 3, 1},
        {"*a **2 *\302\2403** e* f", 3,
         {"a", " ", "2", " ", "*\302\240", " ", "e", " ", "f", "\n"}, 10, 3, 1},
        {"**Note:***important*” text", 80, {"Note:", "important”", " ", "text", "\n"}, 5, 10, 1},
        {"__snake_case__ now plain", 80, {"snake_case", " ", "now", " ", "plain", "\n"}, 6, 15, 1},
        {"__hello _world___ next", 80, {"hello", " ", "world", " ", "next", "\n"}, 6, 8, 1},
        {"*[link](url)**bold** and more* next", 80,
         {"link", " ", "(url)", "bold", " ", "and", " ", "more", " ", "next", "\n"}, 11, 12, 2},
        {"_see https://x/a*b*c\302\240**bold** rest_ next", 19,
         {"see", " ", "https://x/a*b*c\302\240", "bo", " ", "rest", " ", "next", "\n"}, 9, 5, 1},
        {"https:\"foo\"", 4, {"http", "\n"}, 2, 0, 0},
        {"http:'foo'", 16, {"http:'foo'", "\n"}, 2, 0, 0},
        {"https://x", 4, {"http", "\n"}, 2, 0, 0},
        {"https:/x", 4, {"http", "/x", "\n"}, 3, 8, 1},
        {"https:/ ", 4, {"http", "/", "\n"}, 3, 8, 2},
        {"https: ", 4, {"http", "\n"}, 2, 7, 1}
    };
    mdf_options opts;
    mdf_token token;
    mdf_sink sink;
    mdf_source source;
    chunk_source data;
    mdf *inst;
    capture cap;
    size_t i;
    size_t mode;
    size_t off;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    source.userdata = &data;
    source.read = chunk_read;
    memset(&token, 0, sizeof(token));
    token.type = MDF_TOKEN_TEXT;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *text = cases[i].text;
        size_t len = strlen(text);

        /* List padding changes the parser's text tokens. For plain input
         * also exercise every manual token split, including no split. */
        for (mode = 0; mode < (text[0] == '-' ? 2 : len + 2); mode++) {
            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
            fails += expect(mdf_set_word_buffer(inst, cases[i].limit, 1) == MDF_OK, text);
            if (mode == 0) {
                data.src = text;
                data.len = len;
                data.off = 0;
                data.chunk = len;
                fails += expect(mdf_render(inst, &source, &sink) == MDF_OK, text);
            } else if (mode == 1) {
                for (off = 0; off < len; off++) {
                    fails += feed_checked_byte(inst, &sink, &cap, text + off);
                    if (off + 1 == cases[i].decision)
                        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].decided_writes, text);
                    if (!cases[i].decision || off + 1 < cases[i].decision)
                        fails += expect(cap.write_count <= (text[0] == '-' ? 1u : 0u), text);
                }
                fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, text);
            } else {
                token.text = text;
                token.len = mode - 1;
                fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK, text);
                if (!cases[i].decision || token.len < cases[i].decision)
                    fails += expect(!cap.write_count && !cap.trace_count, text);
                else if (token.len == cases[i].decision)
                    fails += expect_write_sequence(&cap, cases[i].writes, cases[i].decided_writes, text);
                if (token.len < len) {
                    token.text += token.len;
                    token.len = len - token.len;
                    fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK, text);
                }
                fails += expect(mdf_finish(inst, &sink) == MDF_OK, text);
            }
            fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count, text);
            fails += expect_trace_matches_writes(&cap, text);
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_punctuation_before_literal(void)
{
    static const struct {
        const char *prefix;
        const char *literal;
        size_t limit;
        size_t decision;
        const char *writes[3];
    } cases[] = {
        {"foo?", "barb", 4, 1, {"foo?", "barb", "\n"}},
        {"foo?", "bar!", 4, 1, {"foo?", "bar!", "\n"}},
        {"ab!", "?bar", 4, 2, {"ab!?", "bara", "\n"}},
        {"a", "?b", 8, 0, {"a?baz", "\n"}},
        {"foo!", "*abc", 4, 1, {"foo!", "*abc", "\n"}},
        {"foo?", "_abc", 4, 1, {"foo?", "_abc", "\n"}},
        {"foo!", "&amp;", 8, 1, {"foo!", "&amp;az", "\n"}},
        {"foo?", "\\*ab", 4, 1, {"foo?", "\\*ab", "\n"}},
        {"foo,", "barb", 4, 1, {"foo,", "barb", "\n"}},
        {"foo:", "\"b", 8, 0, {"foo:\"baz", "\n"}},
        {"a?", "\"b", 8, 0, {"a?\"baz", "\n"}},
        {"a!", "\302\240b", 8, 0, {"a!\302\240baz", "\n"}},
        {"a?", "\342\200\235b", 8, 0, {"a?\342\200\235baz", "\n"}},
        {"a?", "\342\200\242b", 8, 3, {"a?", "\342\200\242baz", "\n"}}
    };
    mdf_options opts;
    mdf_token token;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    size_t offset;
    size_t length;
    int bytewise;
    int styled;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    memset(&token, 0, sizeof(token));
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        length = strlen(cases[i].literal);
        for (styled = 0; styled <= 1; styled++) {
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            for (bytewise = 0; bytewise <= 1; bytewise++) {
                memset(&cap, 0, sizeof(cap));
                if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
                fails += expect(mdf_set_word_buffer(inst, cases[i].limit, 1) == MDF_OK, "bound mixed word");
                token.type = MDF_TOKEN_TEXT;
                token.text = cases[i].prefix;
                token.len = strlen(token.text);
                fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK, token.text);
                fails += expect(!cap.write_count && !cap.trace_count, "punctuation awaits visible input");
                for (offset = 0; offset < length;) {
                    if (bytewise) {
                        fails += expect(mdf_write_literal(inst, cases[i].literal + offset, 1, &sink) == MDF_OK,
                                        cases[i].literal);
                        offset++;
                    } else {
                        token.type = MDF_TOKEN_LITERAL_TEXT;
                        token.text = cases[i].literal;
                        token.len = length;
                        fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK, token.text);
                        offset = length;
                    }
                    fails += expect_write_sequence(&cap, cases[i].writes,
                                                   cases[i].decision && offset >= cases[i].decision, cases[i].literal);
                    fails += expect_trace_matches_writes(&cap, cases[i].literal);
                }
                token.type = MDF_TOKEN_TEXT;
                token.text = "az";
                token.len = 2;
                fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK, "resume Markdown");
                fails += expect(mdf_finish(inst, &sink) == MDF_OK, "finish mixed tokens");
                fails += expect_write_sequence(&cap, cases[i].writes, cases[i].decision ? 3 : 2, cases[i].literal);
                fails += expect_trace_matches_writes(&cap, cases[i].literal);
                inst->destroy(inst);
                capture_free(&cap);
            }
        }
    }
    return fails;
}

static int test_manual_dotted_word(void)
{
    static const char *const writes[] = {"abc.Def", " ", "ok", "\n"};
    static const char *const limited[] = {"abc.", " ", "ok", "\n"};
    static const char text[] = "abc.Def";
    mdf_options opts;
    mdf_token token;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t off;
    size_t fragment;
    int truncate;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    memset(&token, 0, sizeof(token));
    token.type = MDF_TOKEN_TEXT;
    for (truncate = 0; truncate <= 1; truncate++) {
        for (fragment = 1; fragment < sizeof(text); fragment++) {
            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return 1;
            if (truncate) fails += expect(mdf_set_word_buffer(inst, 4, 1) == MDF_OK, "set four-byte prefix");
            for (off = 0; off < sizeof(text) - 1; off += token.len) {
                token.text = text + off;
                token.len = sizeof(text) - 1 - off;
                if (token.len > fragment) token.len = fragment;
                fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK &&
                                !cap.write_count && !cap.trace_count, "capital after a dot continues the word");
            }
            token.text = " ok";
            token.len = 3;
            fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK, "space decides the dotted word");
            fails += expect_write_sequence(&cap, truncate ? limited : writes, 1, "one budget per dotted word");
            fails += expect(mdf_finish(inst, &sink) == MDF_OK, "finish manual dotted word");
            fails += expect_write_sequence(&cap, truncate ? limited : writes, 4, "next word gets a fresh budget");
            fails += expect_trace_matches_writes(&cap, "manual dotted word traces match sink writes");
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_manual_inline_boundaries(int styled)
{
    static const char *const pending[] = {
        "example.com?next=xyz", "abc/d?efgh", "abc/d?ef&am", "abc/d?ef\\",
        "abc/d?ef*", "a*b*cde", "foo:*", "foo:**", "foo:/*", "foo:/",
        "[unfinished", "word&am", "(", "hello!\342\200", "*[broken", "**<broken",
        "*hello world**", "``a```b``", "``a```"
    };
    static const char *const query_writes[][3] = {
        {"example.com?", "next=xyz", "\n"},
        {"abc/d?", "efgh", "\n"}
    };
    static const char *const literal_writes[][3] = {
        {"example.com?", "next=xyz!", "\n"},
        {"abc/d?", "efgh!", "\n"}
    };
    static const mdf_token_type boundaries[] = {
        MDF_TOKEN_DOCUMENT_END, MDF_TOKEN_NEWLINE, MDF_TOKEN_PARAGRAPH_END
    };
    const size_t implicit_end = sizeof(boundaries) / sizeof(boundaries[0]);
    mdf_options opts;
    mdf_token token;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    size_t i;
    size_t end;
    size_t off;
    size_t count;
    int streamed;
    int literal;
    int bytewise;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.width = 80;
    opts.osc8 = 0;
    opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(pending) / sizeof(pending[0]); i++) {
        /* A surplus closer cannot restore a marker after a word has streamed. */
        streamed = strcmp(pending[i], "*hello world**") == 0;
        fails += expect(incremental_capture(&opts, streamed ? "*hello world*" : pending[i], 1,
                                             &baseline) == MDF_OK, pending[i]);
        fails += expect_trace_matches_writes(&baseline, "incremental EOF traces match writes");
        if (i < 2) fails += expect_write_sequence(&baseline, query_writes[i], 3, pending[i]);
        for (bytewise = 0; bytewise <= 1; bytewise++) {
            /* The last iteration uses implicit EOF through finish alone. */
            for (end = 0; end <= implicit_end; end++) {
                memset(&cap, 0, sizeof(cap));
                opts.write_trace.userdata = &cap;
                opts.write_trace.emit = capture_trace;
                if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
                memset(&token, 0, sizeof(token));
                token.type = MDF_TOKEN_TEXT;
                token.len = bytewise ? 1 : strlen(pending[i]);
                for (off = 0; pending[i][off]; off += token.len) {
                    token.text = pending[i] + off;
                    fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK, pending[i]);
                }
                count = cap.write_count;
                fails += expect((streamed ? count > 0 : count == (i < 10 ? 1u : 0u)) &&
                                cap.trace_count == count, pending[i]);
                if (i < 2) fails += expect_write_sequence(&cap, query_writes[i], 1, pending[i]);
                literal = 0;
                if (end < implicit_end && boundaries[end] == MDF_TOKEN_NEWLINE) {
                    literal = i < 2 || !strcmp(pending[i], "a*b*cde") || !strcmp(pending[i], "foo:/");
                    fails += expect(mdf_write_literal(inst, NULL, 0, &sink) == MDF_OK &&
                                    mdf_write_literal(inst, "!", 1, &sink) ==
                                        (literal ? MDF_OK : MDF_ERROR_INVALID) &&
                                    cap.write_count == count && cap.trace_count == count,
                                    "only closed Markdown accepts a literal continuation");
                }
                if (end < implicit_end) {
                    memset(&token, 0, sizeof(token));
                    token.type = boundaries[end];
                    fails += expect(mdf_write_token(inst, &token, &sink) == MDF_OK, pending[i]);
                    if (i < 2) {
                        count = token.type == MDF_TOKEN_PARAGRAPH_END ? 2 : 3;
                        fails += expect_write_sequence(&cap, literal ? literal_writes[i] : query_writes[i],
                                                       count, pending[i]);
                        fails += expect_trace_matches_writes(&cap, "emit immediately at the deciding token");
                    }
                }
                fails += expect(mdf_finish(inst, &sink) == MDF_OK, "manual inline finish succeeds");
                if (literal && i < 2) fails += expect_write_sequence(&cap, literal_writes[i], 3, pending[i]);
                else if (literal) {
                    const char *writes[3];

                    writes[0] = i == 5 ? (styled ? "a\033[3m\033[34mb" : "ab") : "foo:";
                    writes[1] = i == 5 ? (styled ? "\033[0mcde!" : "cde!") : "/!";
                    writes[2] = "\n";
                    fails += expect_write_sequence(&cap, writes, 3, pending[i]);
                }
                else fails += expect_capture_writes_equal(&cap, &baseline, pending[i]);
                count = cap.write_count;
                fails += expect(mdf_finish(inst, &sink) == MDF_OK && cap.write_count == count,
                                "repeated finish cannot emit the same bytes twice");
                fails += expect_trace_matches_writes(&cap, "manual inline traces match writes");
                inst->destroy(inst);
                capture_free(&cap);
            }
        }
        capture_free(&baseline);
    }
    return fails;
}

static int test_osc8_manual_finish_contract(void)
{
    static const struct {
        const char *text;
        int width;
        const char *expected;
    } cases[] = {
        {"[hello](https://x)", 80, "hello\n"},
        {"[one two](https://x)", 80, "one two\n"},
        {"([hello](https://x))", 80, "(hello)\n"},
        {"[hello**world**](https://x)", 80, "helloworld\n"},
        {"[  hi](https://x)", 80, "  hi\n"},
        {"[hello](https://x)", 4, "hell\no\n"},
        {"[one two](https://x)", 4, "one\ntwo\n"},
        {"([](https://x))", 80, "()\n"},
        {"[abc](https://x)?\"", 4, "abc\n?\"\n"},
        {"[abc](https://x)?”", 4, "abc\n?”\n"},
    };
    mdf_options opts;
    mdf_token token;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    mdf_status st;
    char *plain;
    size_t i;
    size_t off;
    size_t count;
    int boring;
    int mode;
    int fails;

    fails = 0;
    for (boring = 0; boring < 2; boring++) {
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            memset(&baseline, 0, sizeof(baseline));
            /* Compare explicit EOF, implicit finish, and byte-sized tokens. */
            for (mode = 0; mode < 3; mode++) {
                memset(&cap, 0, sizeof(cap));
                mdf_options_init(&opts);
                opts.ansi_mode = MDF_ANSI_ON;
                opts.osc8 = 1;
                opts.boring = boring;
                opts.width = cases[i].width;
                opts.write_trace.userdata = &cap;
                opts.write_trace.emit = capture_trace;
                sink.userdata = &cap;
                sink.write = capture_write;
                inst = NULL;
                st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
                fails += expect(st == MDF_OK, "manual OSC8 renderer creates");
                memset(&token, 0, sizeof(token));
                token.type = MDF_TOKEN_TEXT;
                for (off = 0; st == MDF_OK && off < strlen(cases[i].text); off += token.len) {
                    token.text = cases[i].text + off;
                    token.len = mode == 2 ? 1 : strlen(cases[i].text);
                    st = mdf_write_token(inst, &token, &sink);
                }
                fails += expect(st == MDF_OK, "manual OSC8 text tokens succeed");
                if (st == MDF_OK && mode == 0) {
                    memset(&token, 0, sizeof(token));
                    token.type = MDF_TOKEN_DOCUMENT_END;
                    st = mdf_write_token(inst, &token, &sink);
                    fails += expect(st == MDF_OK, "manual OSC8 explicit EOF succeeds");
                }
                if (st == MDF_OK) st = mdf_finish(inst, &sink);
                fails += expect(st == MDF_OK && !cap.failed, "manual OSC8 finish succeeds");
                plain = strip_ansi(cap.out != NULL ? cap.out : "");
                fails += expect(plain != NULL && strcmp(plain, cases[i].expected) == 0,
                                "manual OSC8 finish preserves the complete label and wrapping");
                free(plain);
                if (strcmp(cases[i].expected, "()\n") != 0) {
                    fails += expect_contains(cap.out, "\033]8;;https://x\033\\", "manual OSC8 finish opens hyperlink");
                    fails += expect_contains(cap.out, "\033]8;;\033\\", "manual OSC8 finish closes hyperlink");
                }
                fails += expect_trace_matches_writes(&cap, "manual OSC8 finish writes match traces");
                if (mode != 0) {
                    fails += expect_capture_writes_equal(&cap, &baseline,
                                                        "manual finish and fragmented tokens match explicit EOF emissions");
                }
                count = cap.write_count;
                if (st == MDF_OK) st = mdf_finish(inst, &sink);
                fails += expect(st == MDF_OK && cap.write_count == count,
                                "repeated manual OSC8 finish emits nothing");
                if (mode == 0) baseline = cap;
                else capture_free(&cap);
                memset(&cap, 0, sizeof(cap));
                if (st == MDF_OK) {
                    memset(&token, 0, sizeof(token));
                    token.type = MDF_TOKEN_TEXT;
                    token.text = "[again](https://y)";
                    token.len = strlen(token.text);
                    st = mdf_write_token(inst, &token, &sink);
                    if (st == MDF_OK) st = mdf_finish(inst, &sink);
                    plain = strip_ansi(cap.out != NULL ? cap.out : "");
                    fails += expect(st == MDF_OK && plain != NULL &&
                                        strcmp(plain, cases[i].width == 4 ? "agai\nn\n" : "again\n") == 0,
                                    "manual OSC8 renderer can finish another session");
                    free(plain);
                    fails += expect_trace_matches_writes(&cap, "reused manual OSC8 finish writes match traces");
                }
                if (inst != NULL) inst->destroy(inst);
                capture_free(&cap);
            }
            capture_free(&baseline);
        }
    }
    return fails;
}

static int test_osc8_manual_finish_failure_contract(void)
{
    char emission_buffer[64];
    mdf_options opts;
    mdf_token token;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t count;
    int boring;
    int bounded;
    int fails;

    fails = 0;
    for (boring = 0; boring < 2; boring++) {
        for (bounded = 0; bounded < 2; bounded++) {
            memset(&cap, 0, sizeof(cap));
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.osc8 = 1;
            opts.boring = boring;
            opts.width = 160;
            opts.write_trace.userdata = &cap;
            opts.write_trace.emit = capture_trace;
            if (bounded) {
                opts.emission_buffer.data = emission_buffer;
                opts.emission_buffer.cap = sizeof(emission_buffer);
                opts.emission_buffer.fixed = 1;
            }
            sink.userdata = &cap;
            sink.write = bounded ? capture_write : reject_capture_write;
            inst = NULL;
            st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
            fails += expect(st == MDF_OK, "manual OSC8 failure renderer creates");
            memset(&token, 0, sizeof(token));
            token.type = MDF_TOKEN_TEXT;
            token.text = bounded ? "[hello](https://x)!!!!!!!!!!!!!!!!!!!!"
                                   "!!!!!!!!!!!!!!!!!!!!"
                                   "!!!!!!!!!!!!!!!!!!!!"
                                   "!!!!!!!!!!!!!!!!!!!!"
                                 : "[hello](https://x)";
            token.len = strlen(token.text);
            if (st == MDF_OK) st = mdf_write_token(inst, &token, &sink);
            fails += expect(st == MDF_OK && cap.write_count == 0 && !cap.failed,
                            "manual OSC8 failure is deferred until finish");
            if (st == MDF_OK) st = mdf_finish(inst, &sink);
            fails += expect(st == (bounded ? MDF_ERROR_NOMEM : MDF_ERROR_IO),
                            "manual OSC8 finish distinguishes emission capacity and sink failures");
            if (inst != NULL) {
                fails += expect(strcmp(inst->error(inst), bounded ? "out of memory" : "sink write failed") == 0,
                                "manual OSC8 finish preserves failure diagnostics");
                fails += expect(bounded ? !cap.failed : cap.failed,
                                "manual OSC8 capacity failure does not call the rejecting sink");
                fails += expect_trace_matches_writes(&cap, "failed manual OSC8 finish traces only successful writes");
                count = cap.write_count;
                sink.write = capture_write;
                st = mdf_finish(inst, &sink);
                fails += expect(st == MDF_OK && cap.write_count == count,
                                "failed manual OSC8 finish discards the failed session");
                inst->destroy(inst);
            }
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_osc8_emission_capacity_contract(void)
{
    static const char *const inputs[] = {
        "[                              hi](https://x)\n",
        "[abcdefghij](https://x)!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!! tail\n"
    };
    static const size_t fragments[] = {0, 1, 7};
    char emission_buffer[96];
    mdf_options opts;
    chunk_source data;
    mdf_source source;
    mdf_sink sink;
    mdf *inst;
    capture whole;
    capture split;
    mdf_status st;
    size_t i;
    size_t j;
    size_t off;
    size_t n;
    size_t write_idx;
    size_t failure_write;
    size_t limit;
    int policy;
    int roomy;
    int boring;
    int fails;

    fails = 0;
    for (boring = 0; boring < 2; boring++) {
        for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
            for (policy = 0; policy < 4; policy++) {
                for (roomy = 0; roomy < 2; roomy++) {
                    limit = roomy ? sizeof(emission_buffer) : 24;
                    mdf_options_init(&opts);
                    opts.ansi_mode = MDF_ANSI_ON;
                    opts.osc8 = 1;
                    opts.boring = boring;
                    opts.width = i == 0 ? 80 : 40;
                    if (policy == 3) {
                        opts.emission_buffer.initial_cap = 16;
                        opts.emission_buffer.max_cap = limit;
                    } else {
                        opts.emission_buffer.data = emission_buffer;
                        opts.emission_buffer.cap = policy == 2 ? sizeof(emission_buffer) : limit;
                        opts.emission_buffer.fixed = policy != 1;
                        /* Policies 0/1 test the capacity bound without an
                         * explicit maximum; policy 2 tests a smaller max. */
                        if (policy == 2) opts.emission_buffer.max_cap = limit;
                    }
                    memset(&whole, 0, sizeof(whole));
                    for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
                        memset(&split, 0, sizeof(split));
                        opts.write_trace.userdata = &split;
                        opts.write_trace.emit = capture_trace;
                        sink.userdata = &split;
                        sink.write = capture_write;
                        inst = NULL;
                        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
                        fails += expect(st == MDF_OK, "bounded OSC8 capacity renderer creates");
                        if (st == MDF_OK && fragments[j] == 0) {
                            data.src = inputs[i];
                            data.len = strlen(inputs[i]);
                            data.off = 0;
                            data.chunk = 4096;
                            source.userdata = &data;
                            source.read = chunk_read;
                            st = mdf_render(inst, &source, &sink);
                        } else {
                            for (off = 0; st == MDF_OK && off < strlen(inputs[i]); off += n) {
                                n = strlen(inputs[i]) - off;
                                if (n > fragments[j]) n = fragments[j];
                                st = mdf_feed(inst, inputs[i] + off, n, &sink);
                                if (st == MDF_OK) st = mdf_flush(inst, &sink);
                            }
                            if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
                        }
                        fails += expect(st == (roomy ? MDF_OK : MDF_ERROR_NOMEM) && !split.failed,
                                        "OSC8 leading spaces and overflow suffix capacity failures are NOMEM");
                        if (!roomy && inst != NULL) {
                            fails += expect(strcmp(inst->error(inst), "out of memory") == 0,
                                            "OSC8 capacity failure exposes the memory diagnostic");
                        }
                        fails += expect_trace_matches_writes(&split, "OSC8 capacity failures preserve sink/trace identity");
                        for (write_idx = 0; write_idx < split.write_count; write_idx++) {
                            fails += expect(split.writes[write_idx].len <= limit,
                                            "OSC8 decisions never bypass the configured emission bound");
                        }
                        if (!roomy) {
                            fails += expect_no_write_contains(&split, i == 0 ? "hi" : "!",
                                                            "rejected OSC8 decision does not reach the sink");
                        }
                        if (inst != NULL) inst->destroy(inst);
                        if (j == 0) {
                            whole = split;
                        } else {
                            fails += expect_capture_writes_equal(&split, &whole,
                                                                 "bounded OSC8 decisions survive fragmented feeds and flushes");
                            capture_free(&split);
                        }
                    }
                    if (roomy) {
                        failure_write = 0;
                        for (write_idx = 0; write_idx < whole.write_count; write_idx++) {
                            if (strstr(whole.writes[write_idx].data,
                                       i == 0 ? "                              " : "!!!") != NULL) {
                                failure_write = write_idx;
                                break;
                            }
                        }
                        fails += expect(failure_write > 0, "successful OSC8 render emits the target decision");
                        if (failure_write > 0) {
                            st = render_capture_limited(MDF_FORMAT_ANSI, &opts, inputs[i], 1,
                                                        failure_write, &split);
                            fails += expect(st == MDF_ERROR_IO && split.failed,
                                            "genuine sink rejection of the same OSC8 decision remains IO");
                            fails += expect_trace_matches_writes(&split, "sink rejection traces only successful writes");
                            capture_free(&split);
                        }
                    }
                    capture_free(&whole);
                }
            }
        }
    }
    return fails;
}

static int test_osc8_link_edge_contract(void)
{
    static const struct {
        const char *markdown;
        const char *expected;
    } prefix_cases[] = {
        {"> [ab](https://x))\n", ">\n> ab\n> )\n"},
        {"- [ab](https://x))\n", "- \n  ab\n  )\n"},
    };
    static const struct {
        const char *markdown;
        int width;
        const char *expected;
        const char *styled_suffix;
    } cases[] = {
        {"**[one](https://x)! tail**\n", 80, "one! tail\n",
         "\033]8;;\033\\\033[0m\033[1m\033[1;37m!"},
        {"**[one](https://x)!! tail**\n", 4, "one!\n!\ntail\n",
         "\033[0m\n\033[1m\033[1;37m!"},
    };
    mdf_options opts;
    capture cap;
    mdf_status st;
    char *plain;
    size_t i;
    int boring;
    int fails;

    fails = 0;
    for (boring = 0; boring < 2; boring++) {
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.osc8 = 1;
        opts.boring = boring;
        opts.width = 4;
        opts.margin_left = 1;
        st = render_capture_limited(MDF_FORMAT_ANSI, &opts, "> > [ab](https://x)\n", 1, 128, &cap);
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "OSC8 link advances when quote prefix exhausts the line");
        fails += expect_trace_matches_writes(&cap,
                                             "exhausted-prefix link writes match traces");
        plain = cap.out == NULL ? NULL : strip_ansi(cap.out);
        fails += expect(plain != NULL && strcmp(plain, " > >\n > > a\n > > b\n") == 0,
                        "exhausted-prefix link preserves each label character");
        free(plain);
        capture_free(&cap);
    }

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.osc8 = 1;
        opts.width = cases[i].width;
        st = render_capture(MDF_FORMAT_ANSI, &opts, cases[i].markdown, 1, &cap);
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "OSC8 link suffix inside emphasis renders successfully");
        fails += expect_trace_matches_writes(&cap,
                                             "emphasized OSC8 link writes match traces");
        plain = cap.out == NULL ? NULL : strip_ansi(cap.out);
        fails += expect(plain != NULL && strcmp(plain, cases[i].expected) == 0,
                        "emphasized OSC8 suffix keeps its wrap position");
        fails += expect(cap.out != NULL && strstr(cap.out, cases[i].styled_suffix) != NULL,
                        "emphasized OSC8 suffix resumes its enclosing style");
        free(plain);
        capture_free(&cap);
    }

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 1;
    opts.boring = 1;
    opts.width = 80;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "([one two](https://x))\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "parenthesized multiword OSC8 link renders successfully");
    fails += expect_trace_matches_writes(&cap,
                                         "parenthesized multiword OSC8 writes match traces");
    fails += expect(cap.out != NULL &&
                    strstr(cap.out, "(\033]8;;https://x\033\\one ") != NULL,
                    "OSC8 opens before the first label word, after the literal parenthesis");
    capture_free(&cap);

    st = render_capture(MDF_FORMAT_ANSI, &opts, "([one](https://x))\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "parenthesized single-word OSC8 link renders successfully");
    fails += expect_trace_matches_writes(&cap,
                                         "parenthesized single-word OSC8 writes match traces");
    fails += expect(cap.out != NULL &&
                    strstr(cap.out, "(\033]8;;https://x\033\\one\033]8;;\033\\)") != NULL,
                    "single-word OSC8 excludes both literal parentheses");
    capture_free(&cap);

    st = render_capture(MDF_FORMAT_ANSI, &opts, "([https://x](https://x))\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "parenthesized URL-shaped OSC8 label renders successfully");
    fails += expect_trace_matches_writes(&cap,
                                         "parenthesized URL-shaped OSC8 writes match traces");
    fails += expect(cap.out != NULL &&
                    strstr(cap.out, "(\033]8;;https://x\033\\https://x\033]8;;\033\\)") != NULL,
                    "URL-shaped OSC8 label excludes both literal parentheses");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 1;
    opts.width = 80;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*italic* [one](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "OSC8 link after italic span renders successfully");
    fails += expect_trace_matches_writes(&cap,
                                         "post-italic OSC8 writes match traces");
    fails += expect(cap.out != NULL &&
                    strstr(cap.out, "italic\033[0m \033]8;;https://x\033\\") != NULL,
                    "pending italic style resets before the OSC8 label");
    capture_free(&cap);

    for (i = 0; i < sizeof(prefix_cases) / sizeof(prefix_cases[0]); i++) {
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.osc8 = 1;
        opts.boring = 1;
        opts.width = 4;
        st = render_capture(MDF_FORMAT_ANSI, &opts, prefix_cases[i].markdown, 1, &cap);
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "OSC8 suffix after structural prefix renders successfully");
        fails += expect_trace_matches_writes(&cap,
                                             "structural-prefix OSC8 writes match traces");
        plain = cap.out == NULL ? NULL : strip_ansi(cap.out);
        fails += expect(plain != NULL && strcmp(plain, prefix_cases[i].expected) == 0,
                        "OSC8 suffix fits within the structural content width");
        free(plain);
        capture_free(&cap);
    }
    return fails;
}

static int test_osc8_quote_style_contract(void)
{
    static const struct {
        const char *markdown;
        int width;
        const char *styled_following;
    } cases[] = {
        {"> before [one](https://x) after\n", 80, "\033[38;5;183m after"},
        {"> before [one](https://x)) after\n", 80, "\033[0m\033[38;5;183m) after"},
        {"> [one](https://x)) ok\n", 5, "\033[38;5;183m)"},
        {"> [abc](x)?\" tail\n", 6, "\033[38;5;183m?\""},
        {"> [abc](x)?” tail\n", 6, "\033[38;5;183m?”"},
    };
    static const size_t chunks[] = {1, 2, 7, 4096};
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.osc8 = 1;
        opts.theme_name = "dracula";
        opts.width = cases[i].width;
        st = render_capture(MDF_FORMAT_ANSI, &opts, cases[i].markdown, 4096, &whole);
        fails += expect(st == MDF_OK && whole.failed == 0,
                        "OSC8 link inside a colored blockquote renders successfully");
        fails += expect_trace_matches_writes(&whole,
                                             "colored blockquote OSC8 writes match traces");
        fails += expect(whole.out != NULL && strstr(whole.out, cases[i].styled_following) != NULL,
                        "colored blockquote resumes its style after an OSC8 link");
        for (j = 0; j < sizeof(chunks) / sizeof(chunks[0]); j++) {
            st = incremental_capture(&opts, cases[i].markdown, chunks[j], &split);
            fails += expect(st == MDF_OK && split.failed == 0,
                            "fragmented colored blockquote renders successfully");
            fails += expect_trace_matches_writes(&split,
                                                 "fragmented colored blockquote writes match traces");
            fails += expect_capture_writes_equal(&split, &whole,
                                                 "quote style survives feed and flush boundaries");
            capture_free(&split);
        }
        capture_free(&whole);
    }
    return fails;
}

static int test_styled_nested_quote_break(void)
{
    static const char markdown[] = "> > a **bold  \n> > more** end\n";
    static const int widths[] = {10, 80};
    mdf_options opts;
    capture whole;
    capture split;
    size_t i;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.width = widths[i];
        fails += expect(incremental_capture(&opts, markdown, sizeof(markdown) - 1, &whole) == MDF_OK,
                        "nested quote hard break renders");
        fails += expect(incremental_capture(&opts, markdown, 1, &split) == MDF_OK,
                        "nested quote hard break renders bytewise");
        fails += expect_contains(whole.out, "\n\033[90m>\033[0m \033[90m>\033[0m\033[1m\033[1;37m more\033[0m",
                                 "strong style resumes after both quote markers");
        fails += expect_capture_writes_equal(&split, &whole, "nested quote writes agree across feed sizes");
        fails += expect_trace_matches_writes(&whole, "nested quote whole-feed writes match traces");
        fails += expect_trace_matches_writes(&split, "nested quote bytewise writes match traces");
        capture_free(&whole);
        capture_free(&split);
    }
    return fails;
}

static int test_osc8_label_style_contract(void)
{
    static const struct {
        const char *markdown;
        const char *theme;
        int width;
        const char *continuation;
    } cases[] = {
        {"# [one two three](https://x) after\n", "default", 80,
         "\033[4m\033[1;34mone two three"},
        {"# [one two three](https://x) after\n", "default", 12,
         "\033[4m\033[1;34mone two"},
        {"> [one two three](https://x) after\n", "dracula", 80,
         "\033[4m\033[1;38;5;141mone two three"},
        {"# **[one](https://x)) after**\n", "default", 80,
         "\033[1m\033[1;37m after"},
        {"# **[one](https://x)) after**\n", "dracula", 80,
         "\033[1m\033[1;38;5;117m after"},
        {"# *[one](https://x)) after*\n", "dracula", 80,
         "\033[3m\033[38;5;141m after"},
        {"# ***[one](https://x)) after***\n", "dracula", 80,
         "\033[1m\033[3m\033[1;38;5;204m after"},
        {"# **[one](https://x)) after**\n", "dracula", 10,
         "\033[1m\033[1;38;5;117mafter"},
        {"> **[abcdefghij](https://x)!! tail**\n", "dracula", 12,
         "\033[1m\033[1;38;5;117m!! tail"},
        {"> **[abcdefghij](https://x)!!! tail**\n", "dracula", 12,
         "\033[1m\033[1;38;5;117m!!! tail"},
        {"> *[abcdefghij](https://x)!! tail*\n", "dracula", 12,
         "\033[3m\033[38;5;141m!! tail"},
        {"> ***[abcdefghij](https://x)!! tail***\n", "dracula", 12,
         "\033[1m\033[3m\033[1;38;5;204m!! tail"},
        {"> **[abcdefghij](https://x)!!!!!!!!!!!! tail**\n", "dracula", 12,
         "\033[1m\033[1;38;5;117m!! tail"},
        {"> > **[abcdefgh](https://x)!! tail**\n", "dracula", 12,
         "\033[1m\033[1;38;5;117m!! tail"},
        {"> [abcdefghij](https://x)!! tail\n", "dracula", 12,
         "\033[38;5;183m!! tail"},
        {"> **[abc](x)?\" tail**\n", "dracula", 6,
         "\033[1m\033[1;38;5;117m?\""},
        {"> *[abc](x)!’ tail*\n", "dracula", 6,
         "\033[3m\033[38;5;141m!’"},
        {"# **[abc](x)?\" tail**\n", "dracula", 6,
         "\033[1m\033[1;38;5;117m?\""},
    };
    static const size_t chunks[] = {1, 2, 7, 4096};
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    size_t i;
    size_t j;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.osc8 = 1;
        opts.theme_name = cases[i].theme;
        opts.width = cases[i].width;
        st = render_capture(MDF_FORMAT_ANSI, &opts, cases[i].markdown, 4096, &whole);
        fails += expect(st == MDF_OK && whole.failed == 0, "styled OSC8 span renders successfully");
        fails += expect_trace_matches_writes(&whole, "styled OSC8 span writes match traces");
        fails += expect_contains(whole.out, cases[i].continuation,
                                 "OSC8 output preserves link and enclosing span styles");
        if (strstr(cases[i].markdown, "!!!!!!!!!!!!") != NULL) {
            fails += expect_write_contains(&whole, "\033[1m\033[1;38;5;117m!!!!!!!!!!",
                                            "fitting overflow suffix portion is one styled sink decision");
        }
        if (whole.out != NULL) {
            fails += expect_line_margins(whole.out, 0, opts.width,
                                         "styled OSC8 output stays within the configured width");
        }
        for (j = 0; j < sizeof(chunks) / sizeof(chunks[0]); j++) {
            st = incremental_capture(&opts, cases[i].markdown, chunks[j], &split);
            fails += expect(st == MDF_OK && split.failed == 0, "fragmented OSC8 label renders successfully");
            fails += expect_trace_matches_writes(&split, "fragmented OSC8 label writes match traces");
            fails += expect_capture_writes_equal(&split, &whole,
                                                 "OSC8 label styles survive feed and flush boundaries");
            capture_free(&split);
        }
        capture_free(&whole);
    }
    return fails;
}

static int test_autolink_punctuation_contract(void)
{
    static const char markdown[] = "<https://example.com/path>.\n";
    static const char *const expected_writes[] = {
        "https://example.com/path.",
        "\n"
    };
    mdf_options opts;
    capture cap;
    mdf_status st;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 80;
    st = render_capture(MDF_FORMAT_ANSI, &opts, markdown, 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "one-byte autolink punctuation render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "autolink punctuation writes match traces");
    fails += expect_write_sequence(&cap, expected_writes,
                                   sizeof(expected_writes) / sizeof(expected_writes[0]),
                                   "autolink punctuation remains one emission");
    fails += expect_output_equals(&cap, "https://example.com/path.\n",
                                  "autolink punctuation remains attached when rendered");
    capture_free(&cap);
    return fails;
}

static int test_adjacent_autolink_decisions(void)
{
    static const struct {
        int width;
        int right;
        int styled;
        int resize;
        const char *prefix;
        const char *tail;
        const char *writes[8];
        size_t before_link;
        size_t after_close;
        size_t after_tail;
        size_t total;
    } cases[] = {
        {15, 1, 0, 0, "See *abc*", " now",
         {"See", " ", "abc", "\n", "https://bar", "\n", "now", "\n"}, 3, 4, 5, 8},
        {19, 1, 0, 0, "See *abc*", " now",
         {"See", " ", "abc", "https://bar", "\n", "now", "\n"}, 3, 3, 4, 7},
        {19, 1, 0, 0, "See *abc*", ". now",
         {"See", " ", "abc", "\n", "https://bar.", " ", "now", "\n"}, 3, 3, 5, 8},
        {12, 1, 0, 0, "", ". now",
         {"https://bar", "\n", ".", " ", "now", "\n"}, 0, 0, 3, 6},
        {15, 0, 0, 0, "See *abc*", " now",
         {"See", " ", "abc", "https://bar", " ", "now", "\n"}, 3, 3, 4, 7},
        {80, 0, 1, 0, "*Hello*", " now",
         {"\033[3m\033[34mHello", "\033[0m\033[4m\033[1;34mhttps://bar", "\033[0m ", "now", "\n"}, 1, 1, 2, 5},
        {80, 0, 1, 60, "*Hello*", ". now",
         {"\033[3m\033[34mHello", "\033[0m\033[4m\033[1;34mhttps://bar\033[0m.", " ", "now", "\n"}, 1, 1, 2, 5}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        opts.width = cases[i].width;
        opts.margin_right = cases[i].right;
        opts.ansi_mode = cases[i].styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += feed_bytewise(inst, &sink, &cap, cases[i].prefix);
        fails += feed_checked_byte(inst, &sink, &cap, "<");
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].before_link, "opener decides emphasis");
        fails += feed_bytewise(inst, &sink, &cap, "https://bar");
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].before_link, "unconfirmed link cannot wrap");
        fails += feed_checked_byte(inst, &sink, &cap, ">");
        if (cases[i].resize) fails += expect(mdf_set_width(inst, cases[i].resize) == MDF_OK, "resize pending link");
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].after_close, "confirmed link decides wrap");
        fails += feed_checked_byte(inst, &sink, &cap, cases[i].tail);
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].after_tail, "separator or punctuation decides link");
        fails += expect_trace_matches_writes(&cap, "adjacent link decision matches trace");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].tail + 1);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish adjacent link");
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].total, "adjacent link preserves layout and styles");
        fails += expect_trace_matches_writes(&cap, "adjacent link stream matches trace");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_runtime_width_autolink_margin_contract(void)
{
    static const char *const task_writes[] = {"  ", "-", " ", "[x]", " ", "\n", "  ", "a.com", "\n", "  ", "next", "\n"};
    static const char prefix[] = "alpha <https://example.com>";
    static const char suffix[] = " tail\n";
    static const char expected[] = "  alpha \n  https://example.com\n  tail\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t writes_before_resize;
    size_t traces_before_resize;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 80;
    opts.margin_left = 2;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) {
        st = mdf_feed(inst, prefix, strlen(prefix), &sink);
    }
    writes_before_resize = cap.write_count;
    traces_before_resize = cap.trace_count;
    if (st == MDF_OK) {
        st = mdf_set_width(inst, 22);
    }
    fails += expect(st == MDF_OK && cap.write_count == writes_before_resize &&
                    cap.trace_count == traces_before_resize,
                    "runtime-width autolink margin reflow does not emit before its boundary");
    if (st == MDF_OK) {
        st = mdf_feed(inst, suffix, strlen(suffix), &sink);
    }
    if (st == MDF_OK) {
        st = mdf_finish_document(inst, &sink);
    }
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "runtime-width autolink margin reflow completes without capture feedback");
    fails += expect_trace_matches_writes(&cap,
                                         "runtime-width autolink margin writes match traces");
    fails += expect(cap.out != NULL && strcmp(cap.out, expected) == 0,
                    "runtime-width autolink margin follows its reflowed newline");
    if (inst != NULL) {
        inst->destroy(inst);
    }
    capture_free(&cap);

    /* The wide separator is final. Only the deferred link can move
     * when the narrower continuation drops the task indentation. */
    memset(&cap, 0, sizeof(cap));
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.osc8 = 0;
    opts.margin_right = 1;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
    fails += feed_bytewise(inst, &sink, &cap, "- [x] <https://a.com>");
    fails += expect_write_sequence(&cap, task_writes, 5, "wide task before resize");
    fails += expect(mdf_set_width(inst, 8) == MDF_OK, "resize a pending task autolink");
    fails += expect_write_sequence(&cap, task_writes, 5, "resize leaves the task separator committed");
    fails += expect_trace_matches_writes(&cap, "resize emits no task link trace");
    fails += feed_checked_byte(inst, &sink, &cap, " ");
    fails += expect_write_sequence(&cap, task_writes, 8, "resized task link uses five columns");
    fails += feed_bytewise(inst, &sink, &cap, "next");
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish resized task");
    fails += expect_write_sequence(&cap, task_writes, 12, "resized task link and next word");
    fails += expect_trace_matches_writes(&cap, "resized task link traces");
    inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_runtime_width_quoted_list_autolink_contract(void)
{
    static const char prefix[] = "> 1. <https://example.com>";
    static const char suffix[] = " next\n";
    static const char complete[] = "> 1. <https://example.com> next\n";
    static const char expected_boring[] =
        "> 1.\n>    https://example.com next\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    mdf_status st;
    size_t writes_before_resize;
    size_t traces_before_resize;
    int boring;
    int fails;

    fails = 0;
    for (boring = 0; boring <= 1; boring++) {
        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        memset(&baseline, 0, sizeof(baseline));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = boring;
        opts.osc8 = 0;
        opts.width = 20;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        if (st == MDF_OK) {
            st = mdf_feed(inst, prefix, strlen(prefix), &sink);
        }
        writes_before_resize = cap.write_count;
        traces_before_resize = cap.trace_count;
        if (st == MDF_OK) {
            st = mdf_set_width(inst, 21);
        }
        fails += expect(st == MDF_OK && cap.write_count == writes_before_resize &&
                        cap.trace_count == traces_before_resize,
                        "quoted-list autolink reflow waits for its emission boundary");
        if (st == MDF_OK) {
            st = mdf_feed(inst, suffix, strlen(suffix), &sink);
        }
        if (st == MDF_OK) {
            st = mdf_finish_document(inst, &sink);
        }
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "quoted-list autolink reflow finishes");
        fails += expect_trace_matches_writes(&cap,
                                             "quoted-list autolink reflow writes match traces");
        if (inst != NULL) {
            inst->destroy(inst);
        }

        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.boring = boring;
        opts.osc8 = 0;
        opts.width = 21;
        st = incremental_capture(&opts, complete, 1, &baseline);
        fails += expect(st == MDF_OK && baseline.failed == 0,
                        "quoted-list autolink baseline stream finishes");
        fails += expect_trace_matches_writes(&baseline,
                                             "quoted-list autolink baseline writes match traces");
        fails += expect(cap.out != NULL && baseline.out != NULL &&
                        strcmp(cap.out, baseline.out) == 0,
                        "quoted-list autolink reflow does not replay an empty prefix line");
        if (boring) {
            fails += expect(cap.out != NULL && strcmp(cap.out, expected_boring) == 0,
                            "quoted-list autolink reflow has exact visible layout");
        }
        capture_free(&cap);
        capture_free(&baseline);
    }
    return fails;
}

static int test_runtime_width_autolink_noop_contract(void)
{
    static const char prefix[] = "<https://example.com/path>";
    static const char suffix[] = " world\n";
    static const char complete[] = "<https://example.com/path> world\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    mdf_status st;
    size_t writes_before_resize;
    size_t traces_before_resize;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    memset(&baseline, 0, sizeof(baseline));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 26;
    opts.margin_left = 1;
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) {
        st = mdf_feed(inst, prefix, strlen(prefix), &sink);
    }
    writes_before_resize = cap.write_count;
    traces_before_resize = cap.trace_count;
    if (st == MDF_OK) {
        st = mdf_set_width(inst, 26);
    }
    fails += expect(st == MDF_OK && cap.write_count == writes_before_resize &&
                    cap.trace_count == traces_before_resize,
                    "runtime-width autolink noop does not emit before its boundary");
    if (st == MDF_OK) {
        st = mdf_feed(inst, suffix, strlen(suffix), &sink);
    }
    if (st == MDF_OK) {
        st = mdf_finish_document(inst, &sink);
    }
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "runtime-width autolink noop completes without capture feedback");
    fails += expect_trace_matches_writes(&cap,
                                         "runtime-width autolink noop writes match traces");
    if (inst != NULL) {
        inst->destroy(inst);
    }

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 26;
    opts.margin_left = 1;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, complete, strlen(complete), &baseline);
    fails += expect(st == MDF_OK && baseline.failed == 0,
                    "runtime-width autolink noop baseline render succeeds");
    fails += expect(cap.out != NULL && baseline.out != NULL && strcmp(cap.out, baseline.out) == 0,
                    "runtime-width autolink noop preserves bytes and left margins");
    capture_free(&cap);
    capture_free(&baseline);
    return fails;
}

static int test_runtime_width_link_tail_contract(void)
{
    static const char prefix[] = "**hello <https://example.com/abcdef>xyz";
    static const char suffix[] = " next**\n";
    static const char complete[] = "**hello <https://example.com/abcdef>xyz next**\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    mdf_status st;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 80;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) {
        st = mdf_feed(inst, prefix, strlen(prefix), &sink);
    }
    if (st == MDF_OK) {
        st = mdf_set_width(inst, 60);
    }
    if (st == MDF_OK) {
        st = mdf_feed(inst, suffix, strlen(suffix), &sink);
    }
    if (st == MDF_OK) {
        st = mdf_finish_document(inst, &sink);
    }
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "runtime-width link reflow preserves buffered suffix input");
    fails += expect_trace_matches_writes(&cap,
                                         "runtime-width link suffix writes match traces");
    if (inst != NULL) {
        inst->destroy(inst);
    }

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 60;
    st = render_capture(MDF_FORMAT_ANSI, &opts, complete, strlen(complete), &baseline);
    fails += expect(st == MDF_OK && baseline.failed == 0,
                    "runtime-width link suffix baseline render succeeds");
    fails += expect(cap.out != NULL && baseline.out != NULL && strcmp(cap.out, baseline.out) == 0,
                    "runtime-width link reflow matches the final-width document output");
    capture_free(&cap);
    capture_free(&baseline);
    return fails;
}

static int test_runtime_width_code_margin_contract(void)
{
    static const char prefix[] = "hello (`foo`";
    static const char suffix[] = "). next\n";
    static const char complete[] = "hello (`foo`). next\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    mdf_status st;
    size_t i;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 8;
    opts.margin_left = 2;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    for (i = 0; st == MDF_OK && i < strlen(prefix); i++) {
        st = mdf_feed(inst, prefix + i, 1, &sink);
    }
    if (st == MDF_OK) {
        st = mdf_set_width(inst, 8);
    }
    if (st == MDF_OK) {
        st = mdf_feed(inst, suffix, strlen(suffix), &sink);
    }
    if (st == MDF_OK) {
        st = mdf_finish_document(inst, &sink);
    }
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "runtime-width code reflow preserves committed margins");
    fails += expect_trace_matches_writes(&cap,
                                         "runtime-width code margin writes match traces");
    if (inst != NULL) {
        inst->destroy(inst);
    }

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 8;
    opts.margin_left = 2;
    st = render_capture(MDF_FORMAT_ANSI, &opts, complete, 1, &baseline);
    fails += expect(st == MDF_OK && baseline.failed == 0,
                    "runtime-width code margin baseline render succeeds");
    fails += expect(cap.out != NULL && baseline.out != NULL && strcmp(cap.out, baseline.out) == 0,
                    "runtime-width code reflow does not replay committed margins");
    capture_free(&cap);
    capture_free(&baseline);
    return fails;
}

static int test_emphasized_code_margin(void)
{
    static const char prefix[] = "*see `abcdefgh`";
    static const char suffix[] = ".* after";
    static const char *const layouts[] = {"see\nabcdefgh.\nafter\n", "see abcdefgh.\nafter\n"};
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    mdf *inst;
    mdf_status st;
    char *plain;
    size_t i;
    int wider;
    int fails;

    fails = 0;
    for (wider = 0; wider <= 1; wider++) {
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.width = 13;
        opts.margin_right = 1;
        opts.ansi_mode = MDF_ANSI_ON;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        inst = NULL;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        for (i = 0; st == MDF_OK && i < sizeof(prefix) - 1; i++) st = mdf_feed(inst, prefix + i, 1, &sink);
        if (st == MDF_OK) st = mdf_set_geometry(inst, 13 + wider, 0, 1);
        fails += expect(st == MDF_OK && cap.write_count == 1 && cap.trace_count == 1 &&
                        cap.out && !strcmp(cap.out, "\033[3m\033[34msee"),
                        "geometry preserves the one committed word before movable code");
        if (st == MDF_OK) st = mdf_feed(inst, suffix, sizeof(suffix) - 1, &sink);
        if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
        plain = cap.out ? strip_ansi(cap.out) : NULL;
        fails += expect(st == MDF_OK && plain && !strcmp(plain, layouts[wider]),
                        "code and punctuation use the current margin and width");
        fails += expect_trace_matches_writes(&cap, "emphasized code placement matches the trace");
        free(plain);
        capture_free(&cap);
        if (inst) inst->destroy(inst);
    }
    return fails;
}

static int test_runtime_width_list_prefix_progress_contract(void)
{
    static const char prefix[] = "1. `12345678` [next](https://test.com/x)";
    static const char suffix[] = "\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    mdf_status st;
    mdf_status baseline_status;
    size_t writes_before_resize;
    size_t traces_before_resize;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    memset(&baseline, 0, sizeof(baseline));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 80;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) {
        st = mdf_feed(inst, prefix, strlen(prefix), &sink);
    }
    writes_before_resize = cap.write_count;
    traces_before_resize = cap.trace_count;
    if (st == MDF_OK) {
        st = mdf_set_width(inst, 3);
    }
    if (st == MDF_OK) {
        st = mdf_set_width(inst, 80);
    }
    fails += expect(st == MDF_OK && cap.write_count == writes_before_resize &&
                    cap.trace_count == traces_before_resize,
                    "runtime-width list-prefix reflow makes bounded progress without early output");
    if (st == MDF_OK) {
        st = mdf_feed(inst, suffix, strlen(suffix), &sink);
    }
    if (st == MDF_OK) {
        st = mdf_finish_document(inst, &sink);
    }
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "runtime-width list-prefix reflow completes without exhausting its decision buffer");
    fails += expect_trace_matches_writes(&cap,
                                         "runtime-width list-prefix reflow writes match traces");
    if (inst != NULL) {
        inst->destroy(inst);
    }

    inst = NULL;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 80;
    opts.write_trace.userdata = &baseline;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &baseline;
    sink.write = capture_write;
    baseline_status = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (baseline_status == MDF_OK) {
        baseline_status = mdf_feed(inst, prefix, strlen(prefix), &sink);
    }
    if (baseline_status == MDF_OK) {
        baseline_status = mdf_feed(inst, suffix, strlen(suffix), &sink);
    }
    if (baseline_status == MDF_OK) {
        baseline_status = mdf_finish_document(inst, &sink);
    }
    fails += expect(baseline_status == MDF_OK && baseline.failed == 0,
                    "runtime-width list-prefix feed baseline succeeds");
    fails += expect_trace_matches_writes(&baseline,
                                         "runtime-width list-prefix baseline writes match traces");
    if (inst != NULL) {
        inst->destroy(inst);
    }
    fails += expect(cap.out != NULL && baseline.out != NULL && strcmp(cap.out, baseline.out) == 0,
                    "runtime-width list-prefix resize round-trip preserves final-width output");
    capture_free(&cap);
    capture_free(&baseline);
    return fails;
}

static int test_html_link_safety_contract(void)
{
    static const char markdown[] =
        "# [heading](javascript:alert%281%29)\n"
        "\n"
        "> [quote](data:text/html,boom)\n"
        "\n"
        "| Unsafe | Safe |\n"
        "| --- | --- |\n"
        "| [cell](vbscript:msgbox%281%29) | [site](https://example.com) |\n"
        "\n"
        "[file](file:///etc/passwd) [entity](&#106;avascript:alert%281%29) [rel](docs/page) [frag](#top) [proto](//example.com)\n"
        "<javascript:alert%281%29>\n";
    mdf_options opts;
    capture cap;
    mdf_status st;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    st = render_capture(MDF_FORMAT_HTML, &opts, markdown, 3, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "html link safety corpus render succeeds");
    fails += expect_not_contains(cap.out, "href=\"javascript:", "html rejects javascript hrefs");
    fails += expect_not_contains(cap.out, "href=\"data:", "html rejects data hrefs");
    fails += expect_not_contains(cap.out, "href=\"vbscript:", "html rejects vbscript hrefs");
    fails += expect_not_contains(cap.out, "href=\"file:", "html rejects file hrefs");
    fails += expect_not_contains(cap.out, "href=\"&#106;avascript:", "html rejects entity-obfuscated hrefs");
    fails += expect_contains(cap.out, "href=\"https://example.com\"", "html preserves https hrefs");
    fails += expect_contains(cap.out, "href=\"docs/page\"", "html preserves relative hrefs");
    fails += expect_contains(cap.out, "href=\"#top\"", "html preserves fragment hrefs");
    fails += expect_contains(cap.out, "href=\"//example.com\"", "html preserves protocol-relative hrefs");
    capture_free(&cap);
    return fails;
}

static int test_ansi_nested_emphasis_edge_contract(void)
{
    static const char literal_identifier[] = "*Use **_private*** next\n";
    static const struct {
        int width;
        const char *output;
    } layouts[] = {
        {80, "Use _private next\n"},
        {12, "Use _private\nnext\n"}
    };
    mdf_options opts;
    capture cap;
    mdf_status st;
    size_t i;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
        capture bytewise;

        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_OFF;
        opts.width = layouts[i].width;
        fails += expect(incremental_capture(&opts, literal_identifier, sizeof(literal_identifier) - 1, &cap) == MDF_OK,
                        "literal underscore before enclosing closers renders in one feed");
        fails += expect(incremental_capture(&opts, literal_identifier, 1, &bytewise) == MDF_OK,
                        "literal underscore before enclosing closers renders bytewise");
        fails += expect_output_equals(&cap, layouts[i].output, "enclosing emphasis preserves the literal identifier");
        fails += expect_capture_writes_equal(&bytewise, &cap, "enclosing emphasis writes agree across feed sizes");
        fails += expect_trace_matches_writes(&cap, "enclosing emphasis whole-feed writes match traces");
        fails += expect_trace_matches_writes(&bytewise, "enclosing emphasis bytewise writes match traces");
        capture_free(&cap);
        capture_free(&bytewise);
    }
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo_bar*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi unmatched nested underscore render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi unmatched nested underscore writes match traces");
    fails += expect_contains(cap.out, "foo_bar", "ansi unmatched nested underscore preserves tail");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "_foo*bar_\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi unmatched nested star render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi unmatched nested star writes match traces");
    fails += expect_contains(cap.out, "foo*bar", "ansi unmatched nested star preserves tail");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo \\_bar_ baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi escaped nested delimiter render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi escaped nested delimiter writes match traces");
    fails += expect_contains(cap.out, "foo _bar_ baz", "ansi escaped nested delimiter remains literal");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*\\_)*\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi escaped delimiter in pending emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi escaped delimiter in pending emphasis writes match traces");
    fails += expect_contains(cap.out, "_)", "ansi escaped delimiter in pending emphasis consumes escape");
    fails += expect_not_contains(cap.out, "\\_)", "ansi escaped delimiter in pending emphasis does not expose backslash");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*\\_)*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi chunked escaped delimiter in pending emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi chunked escaped delimiter in pending emphasis writes match traces");
    fails += expect_contains(cap.out, "_)", "ansi chunked escaped delimiter in pending emphasis consumes escape");
    fails += expect_not_contains(cap.out, "\\_)", "ansi chunked escaped delimiter in pending emphasis does not expose backslash");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*\\_foo*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi escaped leading underscore render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi escaped leading underscore writes match traces");
    fails += expect_contains(cap.out, "_foo", "ansi escaped leading underscore consumes escape");
    fails += expect_not_contains(cap.out, "\\_foo", "ansi escaped leading underscore does not expose backslash");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*a\\_*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi escaped trailing underscore render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi escaped trailing underscore writes match traces");
    fails += expect_contains(cap.out, "a_", "ansi escaped trailing underscore consumes escape");
    fails += expect_not_contains(cap.out, "a\\_", "ansi escaped trailing underscore does not expose backslash");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo_bar_baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi intraword underscore render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi intraword underscore writes match traces");
    fails += expect_contains(cap.out, "foo_bar_baz", "ansi intraword underscore remains literal");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*a b_c_d b*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi spaced intraword underscore render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi spaced intraword underscore writes match traces");
    fails += expect_contains(cap.out, "a b_c_d b", "ansi spaced intraword underscore remains literal");
    fails += expect_not_contains(cap.out, "bc_d", "ansi spaced intraword underscore does not drop delimiter");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo___bar___baz*\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi intraword underscore run render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi intraword underscore run writes match traces");
    fails += expect_contains(cap.out, "foo___bar___baz", "ansi intraword underscore run remains literal");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _bar_baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi intraword nested underscore render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi intraword nested underscore writes match traces");
    fails += expect_contains(cap.out, "foo _bar_baz", "ansi intraword nested underscore remains literal");
    fails += expect_not_contains(cap.out, "barbaz", "ansi intraword nested underscore does not drop delimiter");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _bar baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi unmatched nested underscore across words render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi unmatched nested underscore across words writes match traces");
    fails += expect_output_equals(&cap, "foo bar baz\n", "ansi unmatched nested opener is not restored after a committed word");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _ bar_*\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi nonflanking nested underscore render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi nonflanking nested underscore writes match traces");
    fails += expect_contains(cap.out, "foo _ bar_", "ansi nonflanking nested underscore remains literal");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "_foo * bar*_\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi nonflanking nested star render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi nonflanking nested star writes match traces");
    fails += expect_contains(cap.out, "foo * bar*", "ansi nonflanking nested star remains literal");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi pending nested underscore eof render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi pending nested underscore eof writes match traces");
    fails += expect_contains(cap.out, "foo _", "ansi pending nested underscore eof remains literal");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "_foo *\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi pending nested star eof render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi pending nested star eof writes match traces");
    fails += expect_contains(cap.out, "foo *", "ansi pending nested star eof remains literal");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _bar_ baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi nested underscore after space render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi nested underscore after space writes match traces");
    fails += expect_contains(cap.out, "foo bar baz", "ansi nested underscore after space is parsed");
    fails += expect_not_contains(cap.out, "_bar_", "ansi nested underscore after space removes delimiters");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _bar__ baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi longer nested underscore close render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi longer nested underscore close writes match traces");
    fails += expect_contains(cap.out, "foo bar baz", "ansi longer nested underscore close is parsed");
    fails += expect_not_contains(cap.out, "bar__", "ansi longer nested underscore close consumes delimiter run");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo __bar___ baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi longer nested strong underscore close render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi longer nested strong underscore close writes match traces");
    fails += expect_contains(cap.out, "foo bar baz", "ansi longer nested strong underscore close is parsed");
    fails += expect_not_contains(cap.out, "bar_", "ansi longer nested strong underscore close consumes delimiter run");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "_foo *bar** baz_\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi longer nested star close render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi longer nested star close writes match traces");
    fails += expect_contains(cap.out, "foo bar baz", "ansi longer nested star close is parsed");
    fails += expect_not_contains(cap.out, "bar*", "ansi longer nested star close consumes delimiter run");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "_foo **bar*** baz_\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi longer nested strong star close render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi longer nested strong star close writes match traces");
    fails += expect_contains(cap.out, "foo bar baz", "ansi longer nested strong star close is parsed");
    fails += expect_not_contains(cap.out, "bar*", "ansi longer nested strong star close consumes delimiter run");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _bar \\* baz_* qux\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi escaped star inside nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi escaped star inside nested emphasis writes match traces");
    fails += expect_contains(cap.out, "foo bar * baz qux", "ansi escaped star inside nested emphasis remains visible");
    fails += expect_not_contains(cap.out, "_\\", "ansi escaped star inside nested emphasis does not leak delimiter state");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _bar \\[baz\\]_ qux*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi escaped brackets inside nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi escaped brackets inside nested emphasis writes match traces");
    fails += expect_contains(cap.out, "foo bar [baz] qux", "ansi escaped brackets inside nested emphasis remain visible");
    fails += expect_not_contains(cap.out, "\\[", "ansi escaped brackets inside nested emphasis do not leak backslash");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "_*(_\\*__ ]\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi malformed nested close render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi malformed nested close writes match traces");
    fails += expect_output_equals(&cap, "*(*]\n", "ansi malformed nested close matches whole-token escape decisions");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "(_*_)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi parenthesized nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi parenthesized nested emphasis writes match traces");
    fails += expect_output_equals(&cap, "(*)\n",
                                  "ansi parenthesized nested emphasis preserves visible character order");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "(_*_)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "styled ansi parenthesized nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "styled ansi parenthesized nested emphasis writes match traces");
    {
        char *plain;

        plain = strip_ansi(cap.out);
        fails += expect(plain != NULL,
                        "styled ansi parenthesized nested emphasis output can be stripped");
        if (plain != NULL) {
            fails += expect(strcmp(plain, "(*)\n") == 0,
                            "styled ansi parenthesized nested emphasis preserves visible character order");
            free(plain);
        }
    }
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 7;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _bar_ baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi nested underscore wrapped render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi nested underscore wrapped writes match traces");
    fails += expect_contains(cap.out, "foo bar\nbaz", "ansi nested underscore wraps without trailing space");
    fails += expect_not_contains(cap.out, "bar \nbaz", "ansi nested underscore does not emit trailing wrapped space");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**foo _bar_ baz**\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi nested emphasis inside strong render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi nested emphasis inside strong writes match traces");
    fails += expect_contains(cap.out, "foo bar baz", "ansi nested emphasis inside strong is parsed");
    fails += expect_not_contains(cap.out, "_bar_", "ansi nested emphasis inside strong removes delimiters");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**foo *bar* baz**\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi same-delimiter nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi same-delimiter nested emphasis writes match traces");
    fails += expect_output_equals(&cap, "foo bar baz\n", "ansi same-delimiter nested emphasis preserves pending text");
    fails += expect_not_contains(cap.out, "*bar*", "ansi same-delimiter nested emphasis removes delimiters");
    fails += expect_not_contains(cap.out, "baz*", "ansi same-delimiter nested emphasis consumes outer close");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**foo*bar* baz**\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi adjacent same-delimiter nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi adjacent same-delimiter nested emphasis writes match traces");
    fails += expect_output_equals(&cap, "foobar baz\n", "ansi adjacent same-delimiter nested emphasis preserves pending text");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo *bar* baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi same-marker nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi same-marker nested emphasis writes match traces");
    fails += expect_output_equals(&cap, "foo bar baz\n", "ansi same-marker nested emphasis preserves spaces");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo **bar** baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi longer same-marker nested run render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi longer same-marker nested run writes match traces");
    fails += expect_output_equals(&cap, "foo bar baz\n", "ansi longer same-marker nested run preserves spaces");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo * bar* baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi literal operator render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi literal operator writes match traces");
    fails += expect_output_equals(&cap, "foo * bar baz*\n",
                                  "the isolated star is literal, bar closes italics and the final star is unmatched");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo *bar* baz*\nX\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi same-marker nested emphasis followed by text render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi same-marker nested emphasis followed by text writes match traces");
    fails += expect_output_equals(&cap, "foo bar baz X\n", "ansi same-marker nested emphasis closes outer span");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo *bar* baz*\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi same-marker nested emphasis full chunk render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi same-marker nested emphasis full chunk writes match traces");
    fails += expect_output_equals(&cap, "foo bar baz\n", "ansi same-marker nested emphasis full chunk preserves spaces");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "_foo _bar_ baz_\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi same-marker nested underscore render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi same-marker nested underscore writes match traces");
    fails += expect_output_equals(&cap, "foo bar baz\n", "ansi same-marker nested underscore preserves spaces");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**foo **bar** baz**\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi same-marker nested strong render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi same-marker nested strong writes match traces");
    fails += expect_output_equals(&cap, "foo bar baz\n", "ansi same-marker nested strong preserves spaces");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI,
                        &opts,
                        "*foo *bar* baz*\n"
                        "_foo _bar_ baz_\n"
                        "**foo **bar** baz**\n"
                        "__foo __bar__ baz__\n"
                        "***foo **bar** baz***\n",
                        1,
                        &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi consecutive same-marker nested spans render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi consecutive same-marker nested spans writes match traces");
    fails += expect_output_equals(&cap,
                                  "foo bar baz foo bar baz foo bar baz foo bar baz foo bar baz\n",
                                  "ansi consecutive same-marker nested spans preserve spaces");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**foo *bar* baz**\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi same-delimiter nested emphasis full chunk render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi same-delimiter nested emphasis full chunk writes match traces");
    fails += expect_output_equals(&cap, "foo bar baz\n", "ansi same-delimiter nested emphasis full chunk preserves pending text");
    fails += expect_not_contains(cap.out, "baz*", "ansi same-delimiter nested emphasis full chunk consumes outer close");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**foo*bar* baz**\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi adjacent same-delimiter nested emphasis full chunk render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi adjacent same-delimiter nested emphasis full chunk writes match traces");
    fails += expect_output_equals(&cap, "foobar baz\n", "ansi adjacent same-delimiter nested emphasis full chunk preserves pending text");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "***foo _bar_ baz***\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi triple outer nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi triple outer nested emphasis writes match traces");
    fails += expect_contains(cap.out, "foo bar baz", "ansi triple outer nested emphasis is parsed");
    fails += expect_not_contains(cap.out, "_bar_", "ansi triple outer nested emphasis removes delimiters");
    fails += expect_not_contains(cap.out, "baz*", "ansi triple outer nested emphasis consumes outer close");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "***foo _bar_ baz***\n", 64, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi triple outer nested emphasis full chunk render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi triple outer nested emphasis full chunk writes match traces");
    fails += expect_contains(cap.out, "foo bar baz", "ansi triple outer nested emphasis full chunk is parsed");
    fails += expect_not_contains(cap.out, "baz*", "ansi triple outer nested emphasis full chunk consumes outer close");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**foo _bar_ baz**\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled ansi nested emphasis space continuation render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled ansi nested emphasis space continuation writes match traces");
    fails += expect_contains(cap.out,
                             "\033[1m\033[1;37mfoo \033[0m\033[1m\033[3m\033[1;35mbar",
                             "styled ansi nested emphasis resets before combined style");
    fails += expect_contains(cap.out,
                             "bar\033[0m\033[1m\033[1;37m baz",
                             "styled ansi nested emphasis resumes outer style after space");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _bar_ baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled ansi same-kind nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled ansi same-kind nested emphasis writes match traces");
    fails += expect_contains(cap.out,
                             "\033[3m\033[34mfoo \033[0mbar\033[3m\033[34m baz",
                             "styled ansi same-kind nested emphasis leaves inner text unstyled");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "# *foo _bar_ baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled ansi heading same-kind nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled ansi heading same-kind nested emphasis writes match traces");
    fails += expect_contains(cap.out,
                             "\033[1;32m\033[3m\033[34mfoo \033[0m\033[1;32mbar\033[0m\033[1;32m\033[3m\033[34m baz",
                             "styled ansi heading same-kind nested emphasis resumes heading and outer style");
    fails += expect_not_contains(cap.out,
                                 "baz\033[0m\033[0m",
                                 "styled ansi heading same-kind nested emphasis does not double reset");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**foo _bar_, baz**\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled ansi nested emphasis punctuation continuation render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled ansi nested emphasis punctuation continuation writes match traces");
    fails += expect_contains(cap.out,
                             "bar\033[0m\033[1m\033[1;37m, baz",
                             "styled ansi nested emphasis resumes outer style after punctuation");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _[bar](https://e)_ baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi link inside nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi link inside nested emphasis writes match traces");
    fails += expect_contains(cap.out, "foo bar (https://e) baz", "ansi link inside nested emphasis emits parsed link text");
    fails += expect_not_contains(cap.out, "[bar](https://e)", "ansi link inside nested emphasis is parsed");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*foo _[bar](https://e)_ baz*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled ansi link inside nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled ansi link inside nested emphasis writes match traces");
    fails += expect_contains(cap.out, "\033[0m\033[4m\033[1;34mbar", "styled ansi nested link starts with link style after reset");
    fails += expect_not_contains(cap.out, "\033[0m\033[3m\033[34m\033[4m\033[1;34mbar", "styled ansi nested link does not leak nested emphasis into link");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "*[x](u)*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi emphasized link immediate close render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi emphasized link immediate close writes match traces");
    fails += expect_output_equals(&cap, "x (u)\n", "ansi emphasized link immediate close consumes delimiter");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "_[x](u)_\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi underscore emphasized link immediate close render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi underscore emphasized link immediate close writes match traces");
    fails += expect_output_equals(&cap, "x (u)\n", "ansi underscore emphasized link immediate close consumes delimiter");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**[x](u)**\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi strong link immediate close render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi strong link immediate close writes match traces");
    fails += expect_output_equals(&cap, "x (u)\n", "ansi strong link immediate close consumes delimiters");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "# *[x](https://e) y*\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled ansi heading emphasized link render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled ansi heading emphasized link writes match traces");
    fails += expect_contains(cap.out,
                             ")\033[1;32m\033[3m\033[34m y",
                             "styled ansi heading emphasized link resumes owned heading style");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "**foo _[bar](https://e) baz_ qux**\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "styled ansi nested link resumes inner emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "styled ansi nested link resumes inner emphasis writes match traces");
    fails += expect_contains(cap.out, "\033[0m\033[1m\033[3m\033[1;35m\033[4m\033[1;34mbar", "styled ansi strong nested link applies nested style to label");
    fails += expect_contains(cap.out, ")\033[1m\033[3m\033[1;35m baz", "styled ansi nested link resumes combined style after url");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "[`link`](http://link.example) [*em*](http://link.example) [**strong**](http://link.example)\n",
                        1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi osc8 styled link labels render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi osc8 styled link label writes match traces");
    fails += expect_contains(cap.out, "\033]8;;http://link.example\033\\", "ansi osc8 styled link labels retain their destination");
    fails += expect_contains(cap.out,
                             "\033]8;;http://link.example\033\\\033[4m\033[1;34m\033[35mlink",
                             "ansi osc8 inline-code link label is clickable before its code text");
    fails += expect_not_contains(cap.out, "`link`", "ansi osc8 inline-code link label consumes code delimiters");
    fails += expect_not_contains(cap.out, "*em*", "ansi osc8 emphasized link label consumes emphasis delimiters");
    fails += expect_not_contains(cap.out, "**strong**", "ansi osc8 strong link label consumes strong delimiters");
    capture_free(&cap);

    {
        int osc8;

        for (osc8 = 0; osc8 <= 1; osc8++) {
            opts.osc8 = osc8;
            st = render_capture(MDF_FORMAT_ANSI, &opts, "[This **is** a link](https://example.com)\n", 1, &cap);
            fails += expect(st == MDF_OK && !cap.failed, "mixed-style link label renders");
            fails += expect_trace_matches_writes(&cap, "mixed-style label writes match traces");
            fails += expect_contains(cap.out, "\033[1m\033[1;37mis \033[0m\033[4m\033[1;34ma link",
                                     "bold applies only to the emphasized label word");
            fails += expect_contains(cap.out, "https://example.com", "link destination stays contiguous");
            capture_free(&cap);
        }
    }

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "[`code` and *em*](http://link.example)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi osc8 mixed code and emphasis link label render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi osc8 mixed link label writes match traces");
    fails += expect_contains(cap.out, "\033]8;;http://link.example\033\\", "ansi osc8 mixed link label retains its destination");
    fails += expect_not_contains(cap.out, "`code`", "ansi mixed link label consumes code delimiters");
    fails += expect_not_contains(cap.out, "*em*", "ansi mixed link label parses emphasis after code");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "[plain `code` and *em*](http://link.example)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi osc8 plain-prefixed mixed link label render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi osc8 plain-prefixed mixed link label writes match traces");
    fails += expect_contains(cap.out, "\033]8;;http://link.example\033\\", "ansi osc8 plain-prefixed mixed link label retains its destination");
    fails += expect_not_contains(cap.out, "`code`", "ansi plain-prefixed mixed link label consumes code delimiters");
    fails += expect_not_contains(cap.out, "*em*", "ansi plain-prefixed mixed link label consumes emphasis delimiters");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "[plain *em* tail](http://link.example)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi styled link label tail render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi styled link label tail writes match traces");
    fails += expect_contains(cap.out, "em \033[0m\033[4m\033[1;34mtail",
                             "ansi styled link label resets emphasis before its plain tail");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "[foo_bar_baz](http://link.example) [escaped \\*stars\\*](http://link.example)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi literal-delimiter link labels render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi literal-delimiter link label writes match traces");
    fails += expect_contains(cap.out, "foo_bar_baz", "ansi intraword underscore link label remains literal");
    fails += expect_contains(cap.out, "\\*stars\\*", "ansi escaped emphasis delimiters remain literal in link labels");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "[\302\253_foo_\302\273](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi unicode-punctuation underscore link label render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi unicode-punctuation link-label writes match traces");
    fails += expect_output_equals(&cap, "\302\253foo\302\273 (https://x)\n",
                                  "ansi unicode punctuation flanks underscore emphasis in link labels");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[*foo\\* literal](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi escaped emphasis closer link label render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi escaped emphasis closer link label writes match traces");
    fails += expect_contains(cap.out, "*foo\\* literal", "ansi escaped emphasis closer remains literal in link labels");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[x *foo `*` bar* y](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi emphasis around code-span delimiter link label render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi emphasis around code-span delimiter link label writes match traces");
    fails += expect_output_equals(&cap, "x foo * bar y (https://x)\n",
                                  "ansi link-label emphasis ignores delimiters inside code spans");
    capture_free(&cap);

    {
        static const char *const labels[] = {"[*a (**`b`**) c*](u)", "[_a (__`b`__) c_](u)",
                                             "[*a (**``b``**) c*](u)", "[_a (__``b``__) c_](u)"};
        size_t i;
        int fragmented;

        for (i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
            for (fragmented = 0; fragmented <= 1; fragmented++) {
                st = incremental_capture(&opts, labels[i], fragmented ? 1 : strlen(labels[i]), &cap);
                fails += expect(st == MDF_OK, "nested link label around code renders");
                fails += expect_output_equals(&cap, "a (b) c (u)\n", "both label styles close around code");
                fails += expect_trace_matches_writes(&cap, "nested label with code matches trace");
                capture_free(&cap);
            }
            opts.boring = 0;
            st = render_capture(MDF_FORMAT_HTML, &opts, labels[i], 1, &cap);
            fails += expect(st == MDF_OK && cap.out && strstr(cap.out, "<a href=\"u\">") &&
                            strstr(cap.out, ">) c</span></a>") && !strstr(cap.out, ">*</span>"),
                            "the HTML label closes after the enclosing emphasis");
            capture_free(&cap);
            opts.boring = 1;
        }
    }

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[***both***](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi triple-emphasis link label render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi triple-emphasis link label writes match traces");
    fails += expect_output_equals(&cap, "both (https://x)\n",
                                  "ansi triple-emphasis link label consumes nested delimiters");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[***foo**](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi shorter closer triple-emphasis link label render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi shorter closer triple-emphasis link-label writes match traces");
    fails += expect_output_equals(&cap, "*foo (https://x)\n",
                                  "ansi shorter closer preserves CommonMark literal opener prefix");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[*foo**](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi longer emphasis closer link label render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi longer emphasis closer link label writes match traces");
    fails += expect_output_equals(&cap, "foo (https://x)\n",
                                  "ansi longer emphasis closer link label consumes its closing run");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[`a  b`](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi code link label with repeated spaces render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi code link label repeated-space writes match traces");
    fails += expect_output_equals(&cap, "a  b (https://x)\n",
                                  "ansi code link label preserves repeated interior spaces");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[*a **b** c*](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi nested emphasis link label with longer inner runs renders succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi nested emphasis link-label writes match traces");
    fails += expect_output_equals(&cap, "a b c (https://x)\n",
                                  "ansi outer emphasis ignores nested closer runs");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 100;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "[https://pkt.systems/centaur.md](https://pkt.systems/centaur.md)\n",
                        1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi URL link label render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi URL link-label writes match traces");
    fails += expect_write_contains(&cap, "//pkt.systems/centaur.md",
                                   "ansi URL link label emits its URL tail as one decision");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 20;
    st = render_capture(MDF_FORMAT_ANSI, &opts,
                        "# [https://pkt.systems/centaur.md](https://pkt.systems/centaur.md)\n",
                        1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi wrapped URL link label in heading renders successfully");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi wrapped URL link label heading writes match traces");
    fails += expect_contains(cap.out,
                             "\033[4m\033[1;34mhttps://pkt.systems/centaur.md",
                             "ansi terminal-wrapped URL link label keeps styling outside the contiguous URL");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 5;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[https://x](u)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi narrow URL link label render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi narrow URL link-label writes match traces");
    fails += expect_contains(cap.out, "https://",
                             "ansi narrow URL link label keeps its scheme delimiter together");
    fails += expect_not_contains(cap.out, "https:\n//",
                                 "ansi narrow URL link label does not split after its scheme");
    fails += expect_not_contains(cap.out, "https\n://",
                                 "ansi narrow URL link label does not split before its scheme delimiter");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 5;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "https://x\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi narrow streamed URL render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi narrow streamed URL writes match traces");
    fails += expect_contains(cap.out, "https://",
                             "ansi narrow streamed URL keeps its scheme delimiter together");
    fails += expect_not_contains(cap.out, "https:\n//",
                                 "ansi narrow streamed URL does not split after its scheme");
    fails += expect_not_contains(cap.out, "https\n://",
                                 "ansi narrow streamed URL does not split before its scheme delimiter");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 5;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "ftp://x git://x\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi narrow streamed non-HTTP URI render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi narrow streamed non-HTTP URI writes match traces");
    fails += expect_contains(cap.out, "ftp://",
                             "ansi narrow streamed FTP URI keeps its scheme delimiter together");
    fails += expect_contains(cap.out, "git://",
                             "ansi narrow streamed Git URI keeps its scheme delimiter together");
    fails += expect_not_contains(cap.out, "ftp:\n//",
                                 "ansi narrow streamed FTP URI does not split after its scheme");
    fails += expect_not_contains(cap.out, "git:\n//",
                                 "ansi narrow streamed Git URI does not split after its scheme");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 5;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "foo:/barbaz\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi streamed incomplete URI delimiter renders successfully");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi streamed incomplete URI delimiter writes match traces");
    fails += expect_output_equals(&cap, "foo:\n/barb\naz\n",
                                  "ansi incomplete URI delimiter retains the ordinary colon boundary");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 4;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "foo:/", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi EOF incomplete URI delimiter renders successfully");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi EOF incomplete URI delimiter writes match traces");
    fails += expect_output_equals(&cap, "foo:\n/\n",
                                  "ansi EOF incomplete URI delimiter retains its slash");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    opts.width = 80;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "note:longword\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi streamed ordinary colon text renders successfully");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi streamed ordinary colon text writes match traces");
    {
        static const char *const expected[] = {"note:", "longword", "\n"};

        fails += expect_write_sequence(&cap, expected, 3,
                                       "ansi ordinary colon remains a punctuation boundary");
    }
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.osc8 = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[a **b *c* d** e](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi nested emphasis link label render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi nested emphasis link label writes match traces");
    fails += expect_contains(cap.out, "\033]8;;https://x\033\\", "ansi nested emphasis link label retains its destination");
    fails += expect_not_contains(cap.out, "**b *c* d**", "ansi nested emphasis link label consumes nested delimiters");
    fails += expect_not_contains(cap.out, "*c*", "ansi nested emphasis link label consumes inner delimiters");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[` foo `](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi padded code link label render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi padded code link label writes match traces");
    fails += expect_contains(cap.out, "foo (https://x)", "ansi padded code link label normalizes boundary spaces");
    fails += expect_not_contains(cap.out, " foo ", "ansi padded code link label removes one boundary space");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[``foo```](http://link.example)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi malformed code link label render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi malformed code link label writes match traces");
    fails += expect_contains(cap.out, "``foo```", "ansi malformed code link label preserves mismatched delimiters");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[``foo``bar``](http://link.example)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi internal code closer link label render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi internal code closer link label writes match traces");
    fails += expect_contains(cap.out, "foobar``", "ansi link label honors its first code-span closer");
    fails += expect_not_contains(cap.out, "``foo``bar``", "ansi link label consumes only the opening code delimiter");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "_***both***_\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "ansi triple nested emphasis render succeeds");
    fails += expect_trace_matches_writes(&cap, "ansi triple nested emphasis writes match traces");
    fails += expect_contains(cap.out, "both", "ansi triple nested emphasis preserves content");
    fails += expect_not_contains(cap.out, "*both", "ansi triple nested emphasis consumes opening delimiters");
    fails += expect_not_contains(cap.out, "both*", "ansi triple nested emphasis consumes closing delimiters");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.boring = 1;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "[****foo****](https://x)\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi long emphasis-run link label render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi long emphasis-run link label writes match traces");
    fails += expect_output_equals(&cap, "foo (https://x)\n",
                                  "ansi long emphasis-run link label consumes matching delimiters");
    capture_free(&cap);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 40;
    opts.margin_left = 10;
    opts.osc8 = 0;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "([this label](./x))\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "ansi parenthesized link label with margin renders successfully");
    fails += expect_trace_matches_writes(&cap,
                                         "ansi parenthesized link label with margin writes match traces");
    {
        char *plain;

        plain = strip_ansi(cap.out);
        fails += expect(plain != NULL,
                        "ansi parenthesized link label with margin output can be stripped");
        if (plain != NULL) {
            fails += expect(strcmp(plain, "          (this label (./x))\n") == 0,
                            "ansi parenthesized link label with margin retains its prefix");
            free(plain);
        }
    }
    capture_free(&cap);

    {
        static const char prefix[] = "([";
        static const char suffix[] = "](https://x))\n";
        const size_t label_len = 9000;
        size_t source_len;
        char *source;

        source_len = sizeof(prefix) - 1 + label_len + sizeof(suffix);
        source = (char *)malloc(source_len);
        fails += expect(source != NULL, "large parenthesized link-label fixture allocates");
        if (source != NULL) {
            memcpy(source, prefix, sizeof(prefix) - 1);
            memset(source + sizeof(prefix) - 1, 'x', label_len);
            memcpy(source + sizeof(prefix) - 1 + label_len, suffix, sizeof(suffix));
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.boring = 1;
            st = render_capture(MDF_FORMAT_ANSI, &opts, source, source_len, &cap);
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "large parenthesized link-label render succeeds");
            fails += expect_trace_matches_writes(&cap,
                                                 "large parenthesized link-label writes match traces");
            fails += expect_contains(cap.out, "(xxxxx",
                                     "large parenthesized link-label emits its opening parenthesis");
            capture_free(&cap);
            free(source);
        }
    }

    {
        static const char prefix[] = "([";
        static const char suffix[] = "](https://x))\n";
        const size_t label_len = 8190;
        size_t source_len;
        char *source;

        source_len = sizeof(prefix) - 1 + label_len + sizeof(suffix);
        source = (char *)malloc(source_len);
        fails += expect(source != NULL,
                        "oversized styled parenthesized link-label fixture allocates");
        if (source != NULL) {
            memcpy(source, prefix, sizeof(prefix) - 1);
            memset(source + sizeof(prefix) - 1, 'x', label_len);
            memcpy(source + sizeof(prefix) - 1 + label_len, suffix, sizeof(suffix));
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.osc8 = 0;
            opts.width = 10000;
            st = render_capture(MDF_FORMAT_ANSI, &opts, source, 1, &cap);
            fails += expect(st == MDF_ERROR_NOMEM && cap.failed == 0,
                            "oversized styled parenthesized link-label reports NOMEM");
            fails += expect(cap.write_count == 0 && cap.trace_count == 0,
                            "oversized styled parenthesized link-label emits nothing");
            capture_free(&cap);
            free(source);
        }
    }

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 40;
    st = render_capture(MDF_FORMAT_ANSI, &opts, "([this label](./x))\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0,
                    "parenthesized styled link-label render succeeds");
    fails += expect_trace_matches_writes(&cap,
                                         "parenthesized styled link-label writes match traces");
    fails += expect_write_contains(&cap, "(\033[4m\033[1;34mthis",
                                   "parenthesized styled link-label keeps its opening parenthesis with the first word");
    capture_free(&cap);

    {
        static const char suffix[] = "](https://x)\n";
        char source[128];
        char *emission_buffer;
        size_t offset;
        size_t i;

        offset = 0;
        source[offset++] = '[';
        for (i = 0; i < 16; i++) {
            source[offset++] = (i & 1) == 0 ? '*' : '_';
        }
        source[offset++] = 'x';
        for (i = 16; i > 0; i--) {
            source[offset++] = ((i - 1) & 1) == 0 ? '*' : '_';
        }
        memcpy(source + offset, suffix, sizeof(suffix));
        emission_buffer = (char *)malloc(512);
        fails += expect(emission_buffer != NULL,
                        "nested styled link-label emission buffer allocates");
        if (emission_buffer != NULL) {
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.osc8 = 0;
            opts.emission_buffer.data = emission_buffer;
            opts.emission_buffer.cap = 512;
            opts.emission_buffer.fixed = 1;
            opts.emission_buffer.take_ownership = 1;
            st = render_capture(MDF_FORMAT_ANSI, &opts, source, 1, &cap);
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "nested styled link-label uses the configured emission buffer");
            fails += expect_trace_matches_writes(&cap,
                                                 "nested styled link-label keeps emission identity");
            fails += expect_contains(cap.out, "x",
                                     "nested styled link-label preserves visible content");
            capture_free(&cap);
        }
    }

    {
        static const char suffix[] = "](https://x)\n";
        const size_t delimiters = 100000;
        size_t source_len;
        char *source;
        count_sink count;
        clock_t started;
        clock_t elapsed;

        source_len = 1 + delimiters + 1 + delimiters + sizeof(suffix);
        source = (char *)malloc(source_len);
        fails += expect(source != NULL, "deep nested link-label emphasis fixture allocates");
        if (source != NULL) {
            source[0] = '[';
            memset(source + 1, '*', delimiters);
            source[1 + delimiters] = 'x';
            memset(source + 2 + delimiters, '*', delimiters);
            memcpy(source + 2 + delimiters + delimiters, suffix, sizeof(suffix));
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.boring = 1;
            opts.width = 0;
            started = clock();
            st = render_count(MDF_FORMAT_ANSI, &opts, source, source_len, &count);
            elapsed = clock() - started;
            fails += expect(st == MDF_OK && count.failed == 0 && count.bytes > 0,
                            "deep nested link-label emphasis render succeeds");
            fails += expect(elapsed != (clock_t)-1 &&
                            (contract_memory_checks || elapsed <
                             2 * CONTRACT_TIMING_MULTIPLIER * CLOCKS_PER_SEC),
                            "deep nested link-label emphasis remains bounded");
            free(source);
        }
    }

    {
        static const char suffix[] = "literal](https://x)\n";
        const size_t repeats = 1000;
        size_t source_len;
        size_t offset;
        size_t i;
        char *source;
        count_sink count;
        clock_t started;
        clock_t elapsed;

        source_len = 1 + (repeats * (repeats + 1)) / 2 + repeats + sizeof(suffix);
        source = (char *)malloc(source_len);
        fails += expect(source != NULL, "large malformed code link-label fixture allocates");
        if (source != NULL) {
            offset = 0;
            source[offset++] = '[';
            for (i = 1; i <= repeats; i++) {
                memset(source + offset, '`', i);
                offset += i;
                source[offset++] = 'a';
            }
            memcpy(source + offset, suffix, sizeof(suffix));
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.boring = 1;
            started = clock();
            st = render_count(MDF_FORMAT_ANSI, &opts, source, source_len, &count);
            elapsed = clock() - started;
            fails += expect(st == MDF_OK && count.failed == 0 && count.bytes > 0,
                            "large malformed code link-label render succeeds");
            fails += expect(elapsed != (clock_t)-1 &&
                            (contract_memory_checks || elapsed <
                             2 * CONTRACT_TIMING_MULTIPLIER * CLOCKS_PER_SEC),
                            "large malformed code link-label remains bounded");
            free(source);
        }
    }

    {
        static const char suffix[] = "](https://x)\n";
        static const char unit[] = "*a,";
        const size_t repeats = 6000;
        size_t source_len;
        size_t i;
        char *source;

        source_len = 1 + repeats * (sizeof(unit) - 1) + sizeof(suffix);
        source = (char *)malloc(source_len);
        fails += expect(source != NULL, "large unmatched link-label emphasis fixture allocates");
        if (source != NULL) {
            source[0] = '[';
            for (i = 0; i < repeats; i++) {
                memcpy(source + 1 + i * (sizeof(unit) - 1), unit, sizeof(unit) - 1);
            }
            memcpy(source + 1 + repeats * (sizeof(unit) - 1), suffix, sizeof(suffix));
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.boring = 1;
            opts.width = 80;
            st = render_capture(MDF_FORMAT_ANSI, &opts, source, source_len, &cap);
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "large unmatched link-label emphasis render succeeds");
            fails += expect_trace_matches_writes(&cap,
                                                 "large unmatched link-label emphasis writes match traces");
            fails += expect_contains(cap.out, "*a,*a",
                                     "large unmatched link-label emphasis remains literal");
            capture_free(&cap);
            free(source);
        }
    }

    {
        static const char suffix[] = "literal](https://x)\n";
        const size_t backticks = 30000;
        size_t source_len;
        char *source;

        source_len = 1 + backticks + sizeof(suffix);
        source = (char *)malloc(source_len);
        fails += expect(source != NULL, "large unmatched link-label code fixture allocates");
        if (source != NULL) {
            source[0] = '[';
            memset(source + 1, '`', backticks);
            memcpy(source + 1 + backticks, suffix, sizeof(suffix));
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.boring = 1;
            opts.width = 80;
            st = render_capture(MDF_FORMAT_ANSI, &opts, source, source_len, &cap);
            fails += expect(st == MDF_OK && cap.failed == 0,
                            "large unmatched link-label code render succeeds");
            fails += expect_trace_matches_writes(&cap,
                                                 "large unmatched link-label code writes match traces");
            fails += expect_contains(cap.out, "````",
                                     "large unmatched link-label code delimiters remain literal");
            capture_free(&cap);
            free(source);
        }
    }
    return fails;
}

static int check_html_quoted_heading(const char *input, const char *heading, size_t prefixes, size_t quotes)
{
    static const size_t fragments[] = {0, 1, 2, 7};
    mdf_options opts;
    capture cap;
    size_t f;

    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (opts.boring = 0; opts.boring <= 1; opts.boring++) {
        for (f = 0; f < sizeof(fragments) / sizeof(fragments[0]); f++) {
            mdf_status st;
            int failed;

            st = fragments[f] ? incremental_capture_format(MDF_FORMAT_HTML, &opts, input, fragments[f], &cap) :
                 render_capture(MDF_FORMAT_HTML, &opts, input, strlen(input), &cap);
            failed = expect(st == MDF_OK && !cap.failed && cap.out &&
                            count_text(cap.out, "class=\"mdf-heading\"") == 1 &&
                            count_text(cap.out, "class=\"mdf-prefix\"") == prefixes &&
                            count_text(cap.out, "&gt;") == quotes &&
                            strstr(cap.out, "class=\"mdf-content\"><span class=\"mdf-heading\"") &&
                            strstr(cap.out, heading), input);
            capture_free(&cap);
            if (failed) return failed;
        }
    }
    return 0;
}

static int test_html_inline_fence_prefixes(void)
{
    static const char *const prefixes[] = {
        "one\n", "- one\n  ", "1. one\n   ", "> one\n", "> one\n> ",
        "> - one\n>   ", "> > - one\n> >   ", "- one\n  > ",
        "> > 8. one\n> > ", "> > > 8. one\n> > >  ", "> > > 8. one\n> > "
    };
    mdf_options opts;
    size_t i;
    size_t ticks;
    char input[96];

    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        capture reference;
        int failed;

        sprintf(input, "%s`two` three\n", prefixes[i]);
        failed = render_capture(MDF_FORMAT_HTML, &opts, input, strlen(input), &reference) != MDF_OK;
        for (ticks = 3; !failed && ticks <= 5; ticks++) {
            const char *run;
            capture fed;

            run = &"`````"[5 - ticks];
            sprintf(input, "%s%stwo%s three\n", prefixes[i], run, run);
            failed = incremental_capture_format(MDF_FORMAT_HTML, &opts, input, 1, &fed) != MDF_OK;
            failed |= expect(reference.out && fed.out && !strcmp(reference.out, fed.out), input);
            capture_free(&fed);
        }
        capture_free(&reference);
        if (failed) return 1;
    }
    return 0;
}

static int test_html_quoted_headings(void)
{
    static const char *const quotes[] = {"> ", "> > "};
    static const char *const lists[] = {"- item\n", "- item\n\n", "1. item\n\n", "- [x] item\n\n"};
    char input[128];
    char heading[80];
    char tail[16];
    int level;
    int continued;
    size_t q;
    size_t l;

    for (q = 0; q < sizeof(quotes) / sizeof(quotes[0]); q++) {
        for (level = 1; level <= 6; level++) {
            const char *hashes;

            hashes = &"######"[6 - level];
            sprintf(heading, ">%s Inside &amp; more</span></span></span>", hashes);
            for (continued = 0; continued <= 1; continued++) {
                tail[0] = '\0';
                if (continued) sprintf(tail, "\n%sText", quotes[q]);
                sprintf(input, "%sQuoted\n%s%s Inside & more%s", quotes[q], quotes[q], hashes, tail);
                if (check_html_quoted_heading(input, heading, 2 + continued, (q + 1) * (2 + continued))) return 1;
                sprintf(input, "%s1. first  \n%s%s Inside & more%s", quotes[q], quotes[q], hashes, tail);
                if (check_html_quoted_heading(input, heading, 2 + continued, (q + 1) * (2 + continued))) return 1;
                sprintf(input, "%s8. first\n%s   %s Inside & more%s", quotes[q], quotes[q], hashes, tail);
                if (check_html_quoted_heading(input, heading, 2 + continued, (q + 1) * (2 + continued))) return 1;
                for (l = 0; l < sizeof(lists) / sizeof(lists[0]); l++) {
                    sprintf(input, "%s%s%s Inside & more%s", lists[l], quotes[q], hashes, tail);
                    if (check_html_quoted_heading(input, heading, 2 + continued, (q + 1) * (1 + continued))) return 1;
                }
            }
        }
    }
    return 0;
}

static int check_html_heading_links(const char *input, const char *start, const char *end,
                                    size_t links, size_t markers, const char *middle, int styled)
{
    static const size_t fragments[] = {0, 1, 2, 7};
    mdf_options opts;
    capture cap;
    size_t f;

    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (opts.boring = 0; opts.boring <= 1; opts.boring++) {
        for (f = 0; f < sizeof(fragments) / sizeof(fragments[0]); f++) {
            mdf_status st;
            int failed;

            st = fragments[f] ? incremental_capture_format(MDF_FORMAT_HTML, &opts, input, fragments[f], &cap) :
                 render_capture(MDF_FORMAT_HTML, &opts, input, strlen(input), &cap);
            failed = expect(st == MDF_OK && !cap.failed && cap.out &&
                            count_text(cap.out, "class=\"mdf-heading\"") == 1 &&
                            count_text(cap.out, "&gt;") == markers &&
                            count_text(cap.out, "<a href=") == links &&
                            count_text(cap.out, "</a>") == links &&
                            count_text(cap.out, "<span ") == count_text(cap.out, "</span>") &&
                            strstr(cap.out, start) && strstr(cap.out, end) &&
                            (!middle || strstr(cap.out, middle)) &&
                            (!styled || (opts.boring && strstr(cap.out, ">foo bold bar</span></a>")) ||
                             (strstr(cap.out, ">foo </span><span ") &&
                              strstr(cap.out, ">bold </span><span "))), input);
            capture_free(&cap);
            if (failed) return failed;
        }
    }
    return 0;
}

static int test_html_table_links(void)
{
    static const char markdown[] =
        "| [a **bold** label](url) | Right |\n"
        "| --- | --- |\n"
        "| [a **b**](u)[**c**](u) | [d *e* f](v) after |\n";
    static const mdf_table_buffer_mode modes[] = {MDF_TABLE_BUFFER_FULL, MDF_TABLE_BUFFER_ROW};
    static const size_t fragments[] = {1, 2, 7, sizeof(markdown) - 1};
    mdf_options opts;
    capture cap;
    capture whole;
    size_t i;
    size_t j;
    int boring;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        opts.table_buffer_mode = modes[i];
        for (boring = 0; boring <= 1; boring++) {
            opts.boring = boring;
            fails += expect(render_capture(MDF_FORMAT_HTML, &opts, markdown, 4096, &whole) == MDF_OK &&
                            !whole.failed, "HTML table links render from source");
            for (j = 0; j < sizeof(fragments) / sizeof(fragments[0]); j++) {
                fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                                    "|op|meaning|\n|---|---|\n>|greater\n>> | shift", fragments[j], &cap) == MDF_OK &&
                                !cap.failed && count_text(cap.out, "</table>") == 1 &&
                                count_text(cap.out, "</td>") == 4 && strstr(cap.out, ">&gt;</td>") &&
                                strstr(cap.out, ">&gt;&gt;</td>"), "standalone operators occupy the first cell");
                capture_free(&cap);
                fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                                    "|op|meaning|\n|---|---|\n>          | greater\n| = | equal |\n"
                                    ">          | raw | ***text*** |\n>          | raw | **code** |\n", fragments[j], &cap) == MDF_OK &&
                                !cap.failed && count_text(cap.out, "</table>") == 1 &&
                                count_text(cap.out, "</td>") == 4 && strstr(cap.out, "&gt;</td>") &&
                                strstr(cap.out, "equal</td>") && strstr(cap.out, "***text***") && strstr(cap.out, "**code**"),
                                "row shape preserves aligned operators and leaves quoted code outside the table");
                capture_free(&cap);
                fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                                    "| expr | value |\n| test | x<y", fragments[j], &cap) == MDF_OK &&
                                !cap.failed && strstr(cap.out, "x&lt;y</td>"),
                                "an unterminated comparison in the final cell has no synthetic closer");
                capture_free(&cap);
                fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, markdown, fragments[j], &cap) == MDF_OK &&
                                !cap.failed, "HTML table links render");
                fails += expect(count_text(cap.out, "<a href=\"url\">") == 1 &&
                                count_text(cap.out, "<a href=\"u\">") == 2 &&
                                count_text(cap.out, "<a href=\"v\">") == 1 &&
                                count_text(cap.out, "</a>") == 4, "one anchor per table link across style changes");
                fails += expect_contains(cap.out, ">b</span></a><a href=\"u\">", "equal destinations keep separate labels");
                fails += expect_capture_writes_equal(&cap, &whole, "HTML table link writes agree across feed sizes");
                capture_free(&cap);
            }
            capture_free(&whole);
            fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                                "1. a\n   > | h |\n   > |---|\n   > | b |", 1, &cap) == MDF_OK &&
                            !cap.failed && count_text(cap.out, "&gt;") == 1 &&
                            strstr(cap.out, ">   </span><span") && strstr(cap.out, ">b</td>"),
                            "quoted table keeps the outer hanging indent and the final row at EOF");
            capture_free(&cap);
            fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                                "1. item\n\t> > | h |\n\t> > |---|\n\t> > | b |", 1, &cap) == MDF_OK &&
                            !cap.failed && count_text(cap.out, "&gt;") == 2 &&
                            count_text(cap.out, "</th>") == 1 && count_text(cap.out, "</td>") == 1 &&
                            strstr(cap.out, ">b</td>"),
                            "nested quote markers stay outside the table cells");
            capture_free(&cap);
            fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                                "> 1. item\n>    > text\n>    > | h |\n>    > |---|\n>    > | b |\n"
                                "> | A |\n> |---|\n> | B |", 1, &cap) == MDF_OK &&
                            !cap.failed && count_text(cap.out, "</table>") == 2 &&
                            count_text(cap.out, "</th>") == 2 && count_text(cap.out, "</td>") == 2 &&
                            count_text(cap.out, "&gt;") == 6 && strstr(cap.out, ">   </span><span"),
                            "a table dedent retains list padding on the first table only");
            capture_free(&cap);
            fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                                "> | a |\n| b |\n|---|\n| c |\n\noutside", 1, &cap) == MDF_OK &&
                            !cap.failed && count_text(cap.out, "</table>") == 1 &&
                            count_text(cap.out, "&gt;") == 1 && strstr(cap.out, ">outside</span>"),
                            "the unquoted table ends the quote before later prose");
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_html_heading_links(void)
{
    static const char *const quotes[] = {"", "> ", "> > "};
    static const struct {
        const char *body;
        const char *start;
        const char *end;
        size_t links;
        const char *middle;
        int styled;
    } cases[] = {
        {"[foo](url)", "<a href=\"url\">", ">foo</span></a>", 1, NULL, 0},
        {"[foo](url) after", "<a href=\"url\">", ">foo</span></a> after", 1, NULL, 0},
        {"[foo **bold** bar](url) after", "<a href=\"url\">", "bar</span></a> after", 1, NULL, 1},
        {"[foo **bold** bar](url)[again](url)", "<a href=\"url\">", ">again</span></a>", 2, "bar</span></a><a href=\"url\">", 1},
        {"[one](url)[two](url)", "<a href=\"url\">", ">two</span></a>", 2, ">one</span></a><a href=\"url\">", 0},
        {"[a](x) [>](url) world", "<a href=\"x\">", ">&gt;</span></a> world", 2,
         ">a</span></a> <a href=\"url\">", 0},
        {"[a](x) [>more](url) world", "<a href=\"x\">", ">&gt;more</span></a> world", 2,
         ">a</span></a> <a href=\"url\">", 0},
        {"Before [café & tea](docs?a=1&b=2) *italics* [界](next)",
         "Before <a href=\"docs?a=1&amp;b=2\">", ">界</span></a>", 2,
         ">café &amp; tea</span></a> italics <a href=\"next\">", 0}
    };
    char input[192];
    char start[96];
    char end[80];
    int level;
    int continued;
    size_t i;
    size_t q;

    for (q = 0; q < sizeof(quotes) / sizeof(quotes[0]); q++) {
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            for (level = 1; level <= 6; level++) {
                const char *hashes;

                hashes = &"######"[6 - level];
                sprintf(start, ">%s %s", hashes, cases[i].start);
                sprintf(end, "%s</span>%s", cases[i].end, q ? "</span></span>" : "");
                for (continued = 0; continued <= 1; continued++) {
                    sprintf(input, "%ssentence\n%s%s %s%s%s%s", quotes[q], quotes[q], hashes, cases[i].body,
                            continued ? "\n" : "", continued ? quotes[q] : "", continued ? "Text" : "");
                    if (check_html_heading_links(input, start, end, cases[i].links,
                                                 q * (2 + continued) + count_text(cases[i].body, ">"),
                                                 cases[i].middle, cases[i].styled)) return 1;
                }
            }
        }
    }
    return 0;
}

static int test_html_prefixed_line_endings(void)
{
    static const struct {
        const char *input;
        const char *end;
    } cases[] = {
        {"```sh\n# comment\n```", "# comment</span>"},
        {"```sh\n  ## comment\n```", "## comment</span>"},
        {"\\# escaped", "# escaped</span>"},
        {"```text\n> # comment\n```", "# comment</span></span></span>\n</main>"},
        {"```\n> > ### comment\n```\n", "### comment</span></span></span>\n</main>"},
        {"```text\n> # comment", "# comment</span></span></span>\n</main>"},
        {"> quoted", "quoted</span></span></span>\n</main>"},
        {"> *https://abc*。 next", "font-style:italic;\">https://abc</span><span style="},
        {"- [ ] task\n", "task</span></span></span>\n</main>"},
        {"- first\n\n  second", "second</span></span></span>\n</main>"},
        {"> [docs](x)", "docs</span></span></span></a>\n</main>"},
        {"> [a](x)[b](x)", ">a</span></a><a href=\"x\">"},
        {"> [> one](url)[two](url)", ">&gt; one</span></a><a href=\"url\">"},
        {"> > [> one](x)[two](y)\n", ">&gt; one</span></a><a href=\"y\">"},
        {"> [- one](x) after", ">- one</span></a>"},
        {"> [1. one](x) after", ">1. one</span></a>"},
        {"[> one](x)[two](x)", ">&gt; one</span></a><a href=\"x\">"},
        {"[# hello](url)", "># hello</span></a>"},
        {"[#](url) hello", ">#</span></a>"},
        {"[###### topic](url)\n", ">###### topic</span></a>"},
        {"[##](url)[# label](url)", ">##</span></a><a href=\"url\">"},
        {"> [# topic](url) after", "># topic</span></a>"},
        {"- [a](x)[b](x)", ">a</span></a><a href=\"x\">"},
        {"> > [a](x)[b](x)", ">a</span></a><a href=\"x\">"},
        {"1. [a](x)[b](y)", ">a</span></a><a href=\"y\">"},
        {"> [foo **bold** bar](x) after", "bar</span></a>"},
        {"- [foo **bold** bar](x)[b](x)", "bar</span></a><a href=\"x\">"},
        {"> [docs](x)\n\nnext", "docs</span></span></span></a>\n\n"}
    };
    static const size_t fragments[] = {1, 2, 7};
    mdf_options opts;
    capture cap;
    size_t i;
    size_t f;
    int failed;

    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (opts.boring = 0; opts.boring <= 1; opts.boring++) {
            for (f = 0; f <= sizeof(fragments) / sizeof(fragments[0]); f++) {
                mdf_status st;

                st = f == 0 ? render_capture(MDF_FORMAT_HTML, &opts, cases[i].input, strlen(cases[i].input), &cap) :
                     incremental_capture_format(MDF_FORMAT_HTML, &opts, cases[i].input, fragments[f - 1], &cap);
                failed = expect(st == MDF_OK && !cap.failed && cap.out &&
                                count_text(cap.out, "<span ") == count_text(cap.out, "</span>") &&
                                count_text(cap.out, "<a href=") == count_text(cases[i].input, "](") &&
                                count_text(cap.out, "</a>") == count_text(cases[i].input, "](") &&
                                !strstr(cap.out, "class=\"mdf-heading\"") && strstr(cap.out, cases[i].end),
                                cases[i].input);
                capture_free(&cap);
                if (failed) return 1;
            }
        }
    }
    return 0;
}

static int test_html_inline_boundaries(void)
{
    static const char recovery[] = "foo**_bar_**baz\n\n"
                                 "**_A_**&[B](url)\n\n"
                                 "A&am[C](other)\n\n"
                                 "__See *foo_β* now__ end\n\n"
                                 "*Note—**use \"*this*\" option**. End*\n\n"
                                 "Try ***see \"**$10**\" today*** now\n\n"
                                 "_Price (_$10_) today_ end\n\n"
                                 "**\\_**abc tail\n\n"
                                 "**Use *open(* to start** here\n\n"
                                 "> _one **two _x_ y**\n> **three** four_ done\n\n"
                                 "**`abc` and `def`** plain\n\n"
                                 "*`xyz`* plain\n\n"
                                 "**Use the ` character** then continue\n\n"
                                 "**f**(_ name: Int) after\n\n";
    static const char input[] = "> Quote\n# Heading\nBody\n\nRequired:* this field\n\n"
                                 "__See *foo_bar* now__ next\n\n"
                                 "**Note:****bold** end\n\n"
                                 "*first:****second*** next\n\n"
                                 "__Note:__important__, please__\n\n"
                                 "**Cost:**€10.00\n\n*Done!*🎉 next\n\n"
                                 "*see `x`**bold** and more* next\n\n"
                                 "*foo _`bar` baz*\n\n"
                                 "**See (**`[a](link)`**) now** end\n\n"
                                 "*see `unclosed\n\nordinary `code` next\n\n"
                                 "**See (**Note:** read this) carefully** now\n\n"
                                 "*a **b\302\240***c*** d** e* f\n\n"
                                 "*a **2 *\302\2403** e* f\n\n"
                                 "> foo *bar\n# title\nbody\n\n"
                                 "> prior **strong\n> ### Inside\n> Text\n\n"
                                 "> start *first\n#tag* end\n";
    static const size_t fragments[] = {1, 2, 3, 7, sizeof(input) - 1};
    mdf_options opts;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (i = 0; i < sizeof(fragments) / sizeof(fragments[0]); i++) {
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, "> 7. first\n  outside\n> 1. new\n",
                                                   fragments[i], &cap) == MDF_OK, "quoted list interruption renders");
        fails += expect(count_text(cap.out, "class=\"mdf-line\"") == 2 &&
                        strstr(cap.out, ">outside</span>") && strstr(cap.out, ">1.</span>") &&
                        !strstr(cap.out, ">8.</span>"), "outside prose separates independent quoted lists");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, "- **Note:**foo\n\n  - nested",
                                                   fragments[i], &cap) == MDF_OK, "HTML list paragraphs render");
        fails += expect(count_text(cap.out, "class=\"mdf-line\"") == 2 &&
                        strstr(cap.out, ">foo</span></span></span>\n\n") && strstr(cap.out, ">nested</span>"),
                        "the child list starts outside the preceding inline paragraph");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, "> **a `b\n> def** end",
                                                   fragments[i], &cap) == MDF_OK, "quoted unmatched code renders");
        fails += expect_contains(cap.out, "font-weight:700;\">a `b def</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> end</span>",
                                 "unmatched code preserves the enclosing style until its closer");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, ">     foo\n> >\n> end\n",
                                                   fragments[i], &cap) == MDF_OK, "quoted code and nested blank render");
        fails += expect(count_text(cap.out, "&gt;") == 4 && count_text(cap.out, "class=\"mdf-line\"") == 3 &&
                        strstr(cap.out, ">foo</span></span></span>\n\n") && strstr(cap.out, ">end</span>"),
                        "quote depth follows the explicit markers on each line");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, "__Use _*.c_, please__",
                                                   fragments[i], &cap) == MDF_OK, "leading wildcard renders");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">*.c</span>"
                                 "<span style=\"color:rgb(229,229,229);font-weight:700;\">, please</span>",
                                 "unmatched child marker preserves its enclosing styles");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, "*Use **_private*** next",
                                                   fragments[i], &cap) == MDF_OK, "literal identifier renders in HTML");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">_private</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> next</span>",
                                 "literal underscore keeps both enclosing styles through their closers");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, "“*See—**two words**!*” next",
                                                   fragments[i], &cap) == MDF_OK, "nested emphasis inside quotes renders");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">two words</span>",
                                 "an opening quote leaves nested strong emphasis available");
        fails += expect_contains(cap.out, "<span style=\"color:rgb(220,220,220);\">” next</span>",
                                 "the closing quote and the following word are outside emphasis");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, "Hello\302\240*see—**two** words* next",
                                                   fragments[i], &cap) == MDF_OK, "emphasis after NBSP renders");
        fails += expect_contains(cap.out, "Hello\302\240</span>", "the browser receives the nonbreaking space");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">two</span>"
                                 "<span style=\"color:rgb(59,156,255);font-style:italic;\"> words</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> next</span>",
                                 "the nonbreaking space permits nested emphasis without leaking its style");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                        "*Cost:**2*2** end*\n\n_See **Status:*OK* today** here_\n\n__outer ***inner** rest* end__",
                        fragments[i], &cap) == MDF_OK,
                        "nested operators and punctuation render");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">2*2</span>",
                                 "multiplication stays inside nested strong emphasis");
        fails += expect_contains(cap.out, "font-weight:700;\">OK</span>",
                                 "a colon before the third opener preserves the enclosing styles");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">inner rest</span>"
                                 "<span style=\"color:rgb(229,229,229);font-weight:700;\"> end</span>",
                                 "nested triple closes in parts before resuming the parent style");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, "    code\n>\n> b",
                                                   fragments[i], &cap) == MDF_OK, "quoted blank after code renders");
        fails += expect_contains(cap.out, ">code</span>\n\n<span style=\"color:rgb(127,127,127);\">&gt;</span>\n"
                                 "<span class=\"mdf-line\">", "code ends before both lines of the quote");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, "> a\n\n>     code\n>     more",
                                                   fragments[i], &cap) == MDF_OK, "HTML resumed quoted code renders");
        fails += expect(count_text(cap.out, "&gt;") == 3 && count_text(cap.out, "class=\"mdf-prefix\"") == 3 &&
                        strstr(cap.out, ">code</span>") && strstr(cap.out, ">more</span>"),
                        "each quoted code line has one structural marker");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                        "_src/*.test_js files_ next\n\n__2*3_total is six__ next\n\n"
                        "**release *v2*3** normal\n\n"
                        "Name: ____ ID: ***** Code: ________\n\n"
                        "*Files **images (*test.go)** here* end\n\n"
                        "*Files **logs_*.txt** here* end\n\n*Files **images (*.png)** here* end\n\n"
                        "*Outer __See *foo__bar* now__ end* plain\n\n"
                        "**_foo___bar_** next\n\n__*2*3=6*__ next\n\n__*src/*.c*__ next\n\n"
                        "*See **files src/*.c** today* plain\n\n**See *docs/*.** next\n\n> a\n> \n>\n> b\n>\n\n> c",
                        fragments[i], &cap) == MDF_OK, "nested literal markers render");
        fails += expect_contains(cap.out, "font-style:italic;\">src/*.test_js files</span>",
                                 "file glob remains literal inside italics");
        fails += expect_contains(cap.out, "font-weight:700;\">2*3_total is six</span>",
                                 "multiplication sign remains literal inside strong text");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">v2</span>"
                                 "<span style=\"color:rgb(229,229,229);font-weight:700;\">3</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> normal</span>",
                                 "a version closes its own style before a numeric suffix");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">foo___bar</span>",
                                 "identifier remains in both styles across a long underscore run");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">logs_*.txt</span>",
                                 "filename markers retain their source order inside both styles");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">images (*.png)</span>",
                                 "parenthesized wildcard preserves both styles");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">images (*test.go)</span>"
                                 "<span style=\"color:rgb(59,156,255);font-style:italic;\"> here</span>",
                                 "unpaired wildcard leaves the enclosing closers intact");
        fails += expect_contains(cap.out, "Name: ____ ID: ***** Code: ________",
                                 "HTML keeps form fields literal without a style transition");
        fails += expect_contains(cap.out, "foo__bar</span>", "HTML keeps every underscore inside nested styles");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">2*3=6</span>",
                                 "operator remains in both styles");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">src/*.c</span>",
                                 "file glob remains in both styles");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">files src/*.c</span>"
                                 "<span style=\"color:rgb(59,156,255);font-style:italic;\"> today</span>",
                                 "file glob in a later word preserves both enclosing styles");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">docs/</span>"
                                 "<span style=\"color:rgb(229,229,229);font-weight:700;\">.</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> next</span>",
                                 "a directory can close before a sentence period");
        fails += expect(count_text(cap.out, "&gt;") == 5, "only consecutive quoted lines retain blank markers");
        capture_free(&cap);
        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, input, fragments[i], &cap) == MDF_OK,
                        "HTML quote and inline transitions render");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">second</span>",
                                 "adjacent triple emphasis sets both styles");
        fails += expect_contains(cap.out, "font-weight:700;\">Cost:</span>"
                                 "<span style=\"color:rgb(220,220,220);\">€10.00</span>",
                                 "currency symbol follows closed strong text");
        fails += expect_contains(cap.out, "font-style:italic;\">Done!</span>"
                                 "<span style=\"color:rgb(220,220,220);\">🎉 next</span>",
                                 "emoji follows closed italic text");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">bold</span>"
                                 "<span style=\"color:rgb(59,156,255);font-style:italic;\"> and more</span>",
                                 "strong after code returns to enclosing emphasis");
        fails += expect_contains(cap.out, ">bar</span><span style=\"color:rgb(220,220,220);\"> baz</span>",
                                 "committed code prevents later reinsertion of unmatched markers");
        fails += expect_contains(cap.out, ">important</span><span style=\"color:rgb(229,229,229);font-weight:700;\">, please</span>",
                                 "strong underscores resume after nested content");
        fails += expect_contains(cap.out, "color:rgb(205,0,205);\">[a](link)</span>",
                                 "nested code keeps link syntax literal");
        fails += expect_not_contains(cap.out, "href=\"link\"", "nested code cannot open an anchor");
        fails += expect_contains(cap.out, ">see `unclosed</span>\n\n<span style=\"color:rgb(220,220,220);\">ordinary </span>",
                                 "unclosed inline code cannot resume emphasis in the next block");
        fails += expect_contains(cap.out, "font-weight:700;\">) now</span>", "strong resumes after nested code");
        fails += expect_contains(cap.out, "Quote</span></span></span>\n<span class=\"mdf-heading\"",
                                 "HTML quote ends before heading");
        fails += expect_contains(cap.out, "font-style:italic;\">bar</span></span></span>\n<span class=\"mdf-heading\"",
                                 "HTML interrupted emphasis finishes inside the quote");
        fails += expect_contains(cap.out, "># title</span>\n\n", "HTML heading starts without quoted text");
        fails += expect_contains(cap.out, "font-weight:700;\">strong</span></span></span>\n<span class=\"mdf-line\"",
                                 "HTML quoted heading starts a new line after strong emphasis");
        fails += expect_contains(cap.out, ">### Inside</span></span></span>\n", "HTML quoted heading stays separate");
        fails += expect_contains(cap.out, "font-style:italic;\">first #tag</span>",
                                 "HTML non-heading continuation stays in the span");
        fails += expect_contains(cap.out, ">Required:* this field</span>", "HTML rejected marker stays plain");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">foo_bar</span>",
                                 "HTML nested identifier keeps both styles");
        fails += expect_contains(cap.out, "font-weight:700;\"> now</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> next</span>",
                                 "HTML enclosing style resumes and closes");
        fails += expect_contains(cap.out, "font-weight:700;\">Note:bold</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> end</span>",
                                 "HTML adjacent strong spans end before plain text");
        fails += expect_contains(cap.out, "font-weight:700;\">See (</span>"
                                 "<span style=\"color:rgb(220,220,220);\">Note:</span>"
                                 "<span style=\"color:rgb(229,229,229);font-weight:700;\"> read this) carefully</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> now</span>",
                                 "HTML nested strong suspends and restores the enclosing style");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">b\302\240c d</span>"
                                 "<span style=\"color:rgb(59,156,255);font-style:italic;\"> e</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> f</span>",
                                 "HTML resumes both enclosing styles after a nonbreaking space");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">2 *\302\2403</span>"
                                 "<span style=\"color:rgb(59,156,255);font-style:italic;\"> e</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> f</span>",
                                 "HTML keeps the multiplication marker in the enclosing style");
        capture_free(&cap);

        fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, recovery, fragments[i], &cap) == MDF_OK,
                        "HTML delimiter recovery renders");
        fails += expect_contains(cap.out, "font-style:italic;\">Price (</span>"
                                 "<span style=\"color:rgb(220,220,220);\">$10</span>"
                                 "<span style=\"color:rgb(59,156,255);font-style:italic;\">) today</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> end</span>",
                                 "nested price resumes and closes the surrounding style");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">bar</span>"
                                 "<span style=\"color:rgb(220,220,220);\">baz</span>",
                                 "HTML nested emphasis starts after an emitted prefix");
        fails += expect_contains(cap.out, ">&amp;</span><a href=\"url\">", "HTML ampersand precedes the anchor");
        fails += expect_contains(cap.out, ">A&amp;am</span><a href=\"other\">", "HTML partial entity precedes the anchor");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">use &#34;</span>"
                                 "<span style=\"color:rgb(229,229,229);font-weight:700;\">this</span>"
                                 "<span style=\"color:rgb(205,0,205);font-weight:700;font-style:italic;\">&#34; option</span>"
                                 "<span style=\"color:rgb(59,156,255);font-style:italic;\">. End</span>",
                                 "straight quotes surround a nested span and both enclosing styles resume");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">see &#34;$10&#34; today</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> now</span>",
                                 "quoted price preserves triple emphasis until the closer");
        fails += expect_contains(cap.out, "font-weight:700;\">_</span>"
                                 "<span style=\"color:rgb(220,220,220);\">abc tail</span>",
                                 "escaped marker is strong and its suffix is plain");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\"> y three</span>",
                                 "nested strong emphasis restarts after a quoted line break");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">open(</span>"
                                 "<span style=\"color:rgb(229,229,229);font-weight:700;\"> to start</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> here</span>",
                                 "nested closer after a bracket restores the enclosing style");
        fails += expect_contains(cap.out, "color:rgb(205,0,205);font-weight:700;\">abc</span>",
                                 "code opens in strong emphasis even without preceding styled text");
        fails += expect_contains(cap.out, "color:rgb(205,0,205);font-weight:700;\">def</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> plain</span>",
                                 "the second code span has the same strong style and closes cleanly");
        fails += expect_contains(cap.out, "color:rgb(205,0,205);font-style:italic;\">xyz</span>",
                                 "code inherits italic emphasis");
        fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">foo_β</span>"
                                 "<span style=\"color:rgb(229,229,229);font-weight:700;\"> now</span>",
                                 "HTML Unicode identifier keeps the enclosing style");
        fails += expect_contains(cap.out, "font-weight:700;\">Use the ` character</span>"
                                 "<span style=\"color:rgb(220,220,220);\"> then continue</span>",
                                 "an unmatched backtick does not hide a strong closer");
        fails += expect_contains(cap.out, "font-weight:700;\">f</span>"
                                 "<span style=\"color:rgb(220,220,220);\">(_ name: Int) after</span>",
                                 "a literal parameter marker starts no style");
        capture_free(&cap);
    }
    return fails;
}

static int test_html_blockquote_nested_emphasis_contract(void)
{
    static const char markdown[] =
        "> _**TL;DR:** AI has the **production executive**._\n";
    mdf_options opts;
    capture cap;
    mdf_status st;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    st = render_capture(MDF_FORMAT_HTML, &opts, "- one\n  > two\n> - fresh\n> - second", 1, &cap);
    fails += expect(st == MDF_OK && cap.out && count_text(cap.out, "class=\"mdf-content\"") == 4 &&
                    strstr(cap.out, ">two</span>") && strstr(cap.out, ">fresh</span>"),
                    "dedenting the quote starts a new HTML list line");
    capture_free(&cap);
    st = render_capture(MDF_FORMAT_HTML, &opts, "> variable_\n> _italic_ end\n\n> name__\n__strong__ end", 1, &cap);
    fails += expect(st == MDF_OK && !cap.failed, "HTML quote markers restart after a soft break");
    fails += expect_contains(cap.out, "font-style:italic;\">italic</span>", "explicit continuation restarts italics");
    fails += expect_contains(cap.out, "font-weight:700;\">strong</span>", "lazy continuation restarts bold");
    capture_free(&cap);
    st = render_capture(MDF_FORMAT_HTML, &opts, "> > a **bold  \n> > more** end\n", 1, &cap);
    fails += expect(st == MDF_OK && !cap.failed, "HTML nested quote hard break renders");
    fails += expect_contains(cap.out, "class=\"mdf-content\"><span style=\"color:rgb(229,229,229);font-weight:700;\">more</span>",
                             "strong style resumes inside the quoted content after its prefix");
    capture_free(&cap);
    st = render_capture(MDF_FORMAT_HTML, &opts, "> *foo\n- *first*\n- second\n", 1, &cap);
    fails += expect(st == MDF_OK && !cap.failed, "HTML list interrupts a quote");
    fails += expect_contains(cap.out, "font-style:italic;\">first</span>", "list starts its own italic span");
    fails += expect_contains(cap.out, "color:rgb(220,220,220);\">second</span>", "next item uses plain style");
    capture_free(&cap);
    st = render_capture(MDF_FORMAT_HTML, &opts, markdown, 3, &cap);
    fails += expect(st == MDF_OK && cap.failed == 0, "html quoted nested emphasis render succeeds");
    fails += expect_contains(cap.out, "class=\"mdf-content\"", "html quoted line has content wrapper");
    fails += expect_not_contains(cap.out, "**TL;DR:**", "html quoted nested leading strong is parsed");
    fails += expect_not_contains(cap.out, "**production executive**", "html quoted nested mid-line strong is parsed");
    fails += expect_contains(cap.out,
                             "font-weight:700;font-style:italic;\">TL;DR:",
                             "html quoted leading strong keeps bold italic style");
    fails += expect_contains(cap.out,
                             "font-weight:700;font-style:italic;\">production executive",
                             "html quoted mid-line strong keeps bold italic style");
    capture_free(&cap);
    st = render_capture(MDF_FORMAT_HTML, &opts, "**Use ``a```b`` here**\n\n- ``a```b``\n", 1, &cap);
    fails += expect(st == MDF_OK && cap.out && count_text(cap.out, ">a```b</span>") == 2,
                    "HTML code preserves longer runs inside emphasis and at list line endings");
    capture_free(&cap);
    st = render_capture(MDF_FORMAT_HTML, &opts, "*Use:**bold** here*\n\n**See _https://example.com_.** Done\n\n"
                        "***2 * 3 = 6***\n\n*Use:***both*** now*\n\n**Note:***important*** text**\n\n"
                        "_Note:_important_, please_\n\n*foo.*`code` end\n\n*foo.*<https://bar> end\n\n"
                        "*a **b _c_ d**, e* f\n\n*a **b ***c*** d** e* f\n\n"
                        "__See _src/*.c_, next__ Done\n\n*2 * 3 = 6* plain\n\n"
                        "***abc**(def)* plain\n\n***abc*(ghi)** plain\n\n"
                        "***see (**$10**) last*** end\n\n***see (**<https://a.com>**) last*** end\n", 1, &cap);
    fails += expect(st == MDF_OK && !cap.failed, "HTML adjacent nested styles render");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">bold</span>", "HTML inner strong");
    fails += expect_contains(cap.out, "font-style:italic;\"> here</span>", "HTML outer emphasis resumes");
    fails += expect_contains(cap.out, "font-style:italic;\">https://example.com</span>", "HTML inner URL closes");
    fails += expect_contains(cap.out, "font-weight:700;\">.</span>", "HTML punctuation belongs to outer style");
    fails += expect_contains(cap.out, "\"> Done</span>", "HTML outer style closes before Done");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">2 * 3 = 6</span>", "HTML literal operator");
    fails += expect_contains(cap.out, "color:rgb(59,156,255);font-style:italic;\">2 * 3 = 6</span>",
                             "HTML operator keeps italics");
    fails += expect_contains(cap.out, "font-style:italic;\">(def)</span>", "HTML pair closes bold before parentheses");
    fails += expect_contains(cap.out, "font-weight:700;\">(ghi)</span>", "HTML single marker closes italics");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">see ($10) last</span>",
                             "HTML retains the outer style around currency");
    fails += expect_contains(cap.out, "href=\"https://a.com\"", "HTML keeps the nested autolink active");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">) last</span>",
                             "HTML restores the outer style after the autolink");
    fails += expect_not_contains(cap.out, "last***", "HTML consumes both outer closing runs");
    fails += expect(count_text(cap.out, "color:rgb(220,220,220);\"> plain</span>") == 3,
                    "HTML restores plain text after each complete span");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">both</span>", "HTML nested triple");
    fails += expect_contains(cap.out, "font-style:italic;\"> now</span>", "HTML resumes italic after triple");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">important</span>", "HTML triple inside strong");
    fails += expect_contains(cap.out, "font-weight:700;\"> text</span>", "HTML resumes strong after triple");
    fails += expect_contains(cap.out, "font-style:italic;\">, please</span>", "HTML resumes outer underscore style");
    fails += expect_contains(cap.out, "font-style:italic;\">foo.</span><span style=\"color:rgb(205,0,205);\">code</span>",
                             "HTML adjacent code starts outside emphasis");
    fails += expect_contains(cap.out, "font-style:italic;\">foo.</span><a href=\"https://bar\">",
                             "HTML adjacent autolink starts outside emphasis");
    fails += expect_not_contains(cap.out, "*end", "HTML adjacent syntax leaves no stray marker");
    fails += expect_contains(cap.out, "font-weight:700;\">c</span>", "HTML inner emphasis keeps enclosing strong");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\"> d</span>", "HTML resumes enclosing strong");
    fails += expect_contains(cap.out, "font-style:italic;\">, e</span>", "HTML resumes outer emphasis after strong");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">b c d</span>",
                             "HTML triple opener after whitespace preserves strong emphasis");
    fails += expect_contains(cap.out, "font-style:italic;\"> e</span>", "HTML resumes italics after nested triple");
    fails += expect_contains(cap.out, "color:rgb(220,220,220);\"> f</span>", "HTML closes all three styles");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">src/*.c</span>",
                             "HTML keeps the wildcard inside the filename style");
    fails += expect_contains(cap.out, "font-weight:700;\">, next</span><span style=\"color:rgb(220,220,220);\"> Done</span>",
                             "HTML closes italics at the filename and bold before Done");
    capture_free(&cap);
    st = render_capture(MDF_FORMAT_HTML, &opts, "*one**two words* next\n\n"
                        "*[link](url)**bold** and more* next\n\n"
                        "_see https://x/a*b*c\302\240**strong** rest_ next\n", 1, &cap);
    fails += expect(st == MDF_OK && !cap.failed, "HTML streamed emphasis boundaries render");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">two words</span>"
                             "<span style=\"color:rgb(220,220,220);\"> next</span>", "HTML single closer ends streamed styles");
    fails += expect_contains(cap.out, "</a><span style=\"color:rgb(205,0,205);font-weight:700;font-style:italic;\">bold</span>",
                             "HTML nested bold follows the closed link");
    fails += expect_contains(cap.out, "font-style:italic;\"> and more</span>", "HTML resumes italics after linked text");
    fails += expect_contains(cap.out, "see https://x/a*b*c\302\240</span>", "HTML leaves URL stars literal");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">strong</span>", "HTML resumes syntax after NBSP");
    capture_free(&cap);
    st = render_capture(MDF_FORMAT_HTML, &opts, "*[x](url)**text* after\n\n"
                        "See _first word__. Plain\n\n"
                        "*one**[two](url)* next\n\n"
                        "*first one***two** next\n\n"
                        "_first\302\240__(beta)__ end_ next\n\n"
                        "*[word](url).**bold** rest* more\n\n"
                        "**Note:***important* text\n\n__snake_case__ now plain\n\n__hello _world___ next\n", 1, &cap);
    fails += expect(st == MDF_OK && !cap.failed, "HTML adjacent emphasis renders");
    fails += expect_contains(cap.out, "font-style:italic;\">first word</span>"
                             "<span style=\"color:rgb(220,220,220);\">_. Plain</span>",
                             "HTML keeps surplus markers outside the closed span");
    fails += expect_contains(cap.out, "font-style:italic;\">one</span><a href=\"url\">"
                             "<span style=\"color:rgb(59,156,255);font-weight:700;font-style:italic;"
                             "text-decoration:underline;\">two</span></a><span style=\"color:rgb(220,220,220);\"> next</span>",
                             "HTML adjacent italics include the link and end before the next word");
    fails += expect_contains(cap.out, "</a><span style=\"color:rgb(59,156,255);font-style:italic;\">text</span>",
                             "HTML adjacent emphasis after link is italic");
    fails += expect_contains(cap.out, "font-style:italic;\">first one</span>"
                             "<span style=\"color:rgb(229,229,229);font-weight:700;\">two</span>"
                             "<span style=\"color:rgb(220,220,220);\"> next</span>",
                             "HTML adjacent strong follows multiword italics");
    fails += expect_contains(cap.out, "font-style:italic;\">first\302\240</span>"
                             "<span style=\"color:rgb(205,0,205);font-weight:700;font-style:italic;\">(beta)</span>"
                             "<span style=\"color:rgb(59,156,255);font-style:italic;\"> end</span>"
                             "<span style=\"color:rgb(220,220,220);\"> next</span>",
                             "HTML nested strong after NBSP resumes and closes italics");
    fails += expect_contains(cap.out, "font-style:italic;\">.</span>"
                             "<span style=\"color:rgb(205,0,205);font-weight:700;font-style:italic;\">bold</span>"
                             "<span style=\"color:rgb(59,156,255);font-style:italic;\"> rest</span>"
                             "<span style=\"color:rgb(220,220,220);\"> more</span>",
                             "HTML nested strong after link punctuation resumes and closes italics");
    fails += expect_contains(cap.out, "font-weight:700;\">Note:</span>"
                             "<span style=\"color:rgb(59,156,255);font-style:italic;\">important</span>"
                             "<span style=\"color:rgb(220,220,220);\"> text</span>", "HTML triple run splits adjacent styles");
    fails += expect_contains(cap.out, "font-weight:700;\">snake_case</span>", "HTML keeps the identifier intact");
    fails += expect_contains(cap.out, "font-weight:700;font-style:italic;\">world</span>", "HTML nested underscore after space");
    capture_free(&cap);
    fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts,
                        "- a\n  - b\n    > q\n  > \n  > r\n\nend", 1, &cap) == MDF_OK &&
                    !cap.failed && count_text(cap.out, "&gt;") == 3 && strstr(cap.out, ">r</span>") &&
                    !strstr(strstr(cap.out, ">r</span>"), "&gt;"),
                    "an explicit blank quote belongs to the dedented item exactly once");
    capture_free(&cap);
    return fails;
}

static int test_runtime_geometry_stream_contract(void)
{
    static const char first[] = "alpha\n\n";
    static const char second[] = "beta gamma\n\n";
    static const char third[] = "delta\n\n";
    static const char fourth[] = "end\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t writes_before;
    size_t traces_before;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 12;
    opts.boring = 1;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    fails += expect(st == MDF_OK && inst != NULL, "runtime geometry creates renderer");
    if (inst != NULL) {
        st = inst->set_sink(inst, &sink);
        if (st == MDF_OK) st = inst->feed(inst, first, strlen(first));
        writes_before = cap.write_count;
        traces_before = cap.trace_count;
        if (st == MDF_OK) st = inst->set_geometry(inst, 12, 2, 2);
        fails += expect(st == MDF_OK && cap.write_count == writes_before &&
                        cap.trace_count == traces_before,
                        "runtime geometry changes both margins without output or replay");
        if (st == MDF_OK) st = inst->set_geometry(inst, 12, 2, 2);
        fails += expect(st == MDF_OK && cap.write_count == writes_before &&
                        cap.trace_count == traces_before,
                        "unchanged geometry preserves pending decisions and output count");
        if (st == MDF_OK) st = inst->feed(inst, second, strlen(second));
        fails += expect(st == MDF_OK && cap.out != NULL &&
                        strstr(cap.out, "  beta\n  gamma") != NULL,
                        "active document wraps under new content width and left margin");
        if (st == MDF_OK) st = mdf_set_geometry(inst, 4, 2, 1);
        fails += expect(st == MDF_ERROR_INVALID,
                        "invalid geometry is rejected atomically");
        if (st == MDF_ERROR_INVALID) st = mdf_set_geometry(inst, 12, -1, 0);
        fails += expect(st == MDF_ERROR_INVALID, "negative left margin is rejected");
        if (st == MDF_ERROR_INVALID) st = mdf_set_geometry(inst, 12, 0, -1);
        fails += expect(st == MDF_ERROR_INVALID, "negative right margin is rejected");
        if (st == MDF_ERROR_INVALID) st = mdf_set_width(inst, 14);
        if (st == MDF_OK) st = inst->feed(inst, third, strlen(third));
        fails += expect(st == MDF_OK && cap.out != NULL &&
                        strstr(cap.out, "  delta") != NULL,
                        "width-only setter keeps live margins after a geometry change");
        if (st == MDF_OK) st = mdf_set_geometry(inst, 14, 0, 0);
        if (st == MDF_OK) st = inst->feed(inst, fourth, strlen(fourth));
        if (st == MDF_OK) st = inst->finish_document(inst);
        fails += expect(st == MDF_OK && cap.out != NULL &&
                        strstr(cap.out, "alpha") == cap.out &&
                        strstr(cap.out, "end") != NULL,
                        "runtime geometry preserves the document and emitted prefix");
        fails += expect_trace_matches_writes(&cap,
                                             "runtime geometry sink writes match traces");
        inst->destroy(inst);
    }
    capture_free(&cap);
    return fails;
}

static int test_attached_geometry_contract(void)
{
    static const struct {
        const char *before;
        const char *after;
        int width;
        int right;
    } cases[] = {
        {"a*b*cde", "XYZ ", 80, 1},
        {"a*b*cde", "XYZ ", 8, 2},
        {"a*b*cde&am", "p;XYZ ", 80, 1},
        {"a*b*cde\\", "*XYZ ", 80, 1},
        {"a*b*cde*", "x*YZ ", 80, 1},
        {"https://x*y*/abcdefghijk", "", 8, 2},
        {"https://x*y*/abc", "defghijk ", 8, 2},
        {"https://x*y*/abc", "defghijk ", 80, 1},
        {"https://x*y*/abc&am", "p;defgh ", 8, 2},
        {"https://x/?q=*abc*&z=", "*.txt next ", 80, 1},
        {"https://x*y*/?q=", "*_*.txt next ", 80, 1},
        {"https://x*y*/abc", "defghijk ", 8, 0}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    mdf_sink base_sink;
    mdf *base;
    const char *p;
    size_t i;
    int variant;
    int fails;

    fails = 0;
    for (variant = 0; variant < 4; variant++) {
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            memset(&cap, 0, sizeof(cap));
            mdf_options_init(&opts);
            opts.width = 80;
            opts.ansi_mode = (variant & 1) ? MDF_ANSI_ON : MDF_ANSI_OFF;
            opts.osc8 = 0;
            opts.write_trace.userdata = &cap;
            opts.write_trace.emit = capture_trace;
            sink.userdata = &cap;
            sink.write = capture_write;
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
            memset(&baseline, 0, sizeof(baseline));
            base_sink = sink;
            base_sink.userdata = &baseline;
            opts.write_trace.userdata = &baseline;
            opts.width = cases[i].width;
            opts.margin_right = cases[i].right;
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &base) != MDF_OK) {
                inst->destroy(inst);
                return fails + 1;
            }
            if (variant & 2) {
                fails += expect(mdf_set_word_buffer(inst, 4, 0) == MDF_OK &&
                                mdf_set_word_buffer(base, 4, 0) == MDF_OK, "force file-backed resize");
            }
            fails += feed_bytewise(base, &base_sink, &baseline, cases[i].before);
            fails += feed_bytewise(inst, &sink, &cap, cases[i].before);
            fails += expect(cap.write_count == (cases[i].before[0] == 'a' ? 1u : 0u),
                            "only a resolved style can emit before resize");
            fails += expect_trace_matches_writes(&cap, cases[i].before);
            fails += expect(mdf_set_geometry(inst, cases[i].width, 0, cases[i].right) == MDF_OK &&
                            cap.write_count == baseline.write_count && cap.trace_count == baseline.trace_count,
                            "geometry setter emits nothing");
            for (p = cases[i].after; *p; p++) {
                fails += feed_checked_byte(base, &base_sink, &baseline, p);
                fails += feed_checked_byte(inst, &sink, &cap, p);
                fails += expect_capture_writes_equal(&cap, &baseline, cases[i].before);
            }
            if (*cases[i].after)
                fails += expect(cap.write_count > 0, "space commits pending text after resize");
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "resized attached word finishes");
            fails += expect_trace_matches_writes(&cap, cases[i].before);
            inst->destroy(inst);
            fails += expect(mdf_finish_document(base, &base_sink) == MDF_OK, "control finishes");
            fails += expect_trace_matches_writes(&baseline, cases[i].before);
            fails += expect_capture_writes_equal(&cap, &baseline, cases[i].before);
            base->destroy(base);
            capture_free(&cap);
            capture_free(&baseline);
        }
    }
    return fails;
}

static int test_inline_layout_decisions(void)
{
    static const struct {
        const char *before;
        const char *deciding;
        const char *rest;
        int width, left, right, styled;
        const char *writes[12];
        size_t initial, resolved, total;
    } cases[] = {
        {"WWW.x\342\200\203abcdefghijklmnopqrst", " ", "", 10, 1, 0, 0,
         {" ", "WWW.x\342\200\203abc", "\n", " ", "defghijkl", "\n", " ", "mnopqrst", "\n"}, 0, 8, 9},
        {"www.x\342\200\203*abcdefghijkl\342\200\203https://a.com*", " ", "", 10, 1, 0, 0,
         {" ", "www.x\342\200\203abc", "\n", " ", "defghijkl", "\n", " ", "\342\200\203https://a.com", "\n"}, 0, 8, 9},
        {"*WWW.x*\342\200\203abcdefghijk", " ", "", 10, 1, 0, 1,
         {" ", "\033[3m\033[34mWWW.x\033[0m\342\200\203abc", "\n", " ", "defghijk", "\n"}, 0, 5, 6},
        {"*WWW.x\342\200\203abcdefghijk*", " ", "", 10, 1, 0, 1,
         {" ", "\033[3m\033[34mWWW.x\342\200\203abc", "\033[0m", "\n", " ",
          "\033[3m\033[34mdefghijk\033[0m", "\n"}, 0, 6, 7},
        {"WWW.x\342\200\203*abcdefghijk*", " ", "", 10, 1, 0, 1,
         {" ", "WWW.x\342\200\203\033[3m\033[34mabc", "\033[0m", "\n", " ",
          "\033[3m\033[34mdefghijk", "\033[0m", "\n"}, 0, 6, 8},
        {"*abcdefghi\342\200\203https://a.com*", " ", "", 8, 2, 0, 1,
         {"  ", "\033[3m\033[34mabcdef", "\033[0m", "\n", "  ",
          "\033[3m\033[34mghi\342\200\203https://a.com\033[0m", "\n"}, 0, 6, 7},
        {"abcdefghi\302\240*https://a.com*", " ", "", 8, 2, 0, 1,
         {"  ", "abcdef", "\n", "  ", "ghi\302\240\033[3m\033[34mhttps://a.com", "\033[0m", "\n"}, 0, 5, 7},
        {"*AA `界界`", "*", "", 8, 0, 1, 0, {"AA", " ", "界界", "\n"}, 1, 3, 4},
        {"*AA `abcd`", "*", "", 8, 0, 1, 0, {"AA", " ", "abcd", "\n"}, 1, 3, 4},
        {"*AA `界界`", "*", "", 7, 0, 1, 0, {"AA", "\n", "界界", "\n"}, 1, 3, 4},
        {"AA `éabc`", " ", "ok", 9, 1, 1, 0, {" ", "AA", " ", "éabc", "\n", " ", "ok", "\n"}, 2, 4, 8},
        {"`code`", " ", "next", 16, 0, 0, 0,
         {"code", " ", "next", "\n"}, 0, 1, 4},
        {"`code`", "\t", "next", 16, 0, 0, 0,
         {"code", "\tnext", "\n"}, 0, 1, 3},
        {"`code`", "\n", "next", 16, 0, 0, 0,
         {"code", " ", "next", "\n"}, 0, 1, 4},
        {"`code`", ".", " next", 16, 0, 0, 0,
         {"code", ".", " ", "next", "\n"}, 0, 2, 5},
        {"**See (**``[a](link)``", "*", "*) now** end", 80, 0, 0, 1,
         {"\033[1m\033[1;37mSee", " ", "(", "\033[0m\033[35m[a](link)",
          "\033[0m\033[1m\033[1;37m)", " ", "now", "\033[0m ", "end", "\n"}, 3, 4, 10},
        {"([hello](a)", ")", "", 8, 2, 1, 1,
         {"  ", "(\033[4m\033[1;34mhell", "\033[0m", "\n",
          "  ", "\033[4m\033[1;34mo", "\033[0m", "\n", "  ", "(\033[90ma\033[0m))", "\n"}, 8, 10, 11},
        {"([a界́bc](a)", ")", "", 7, 2, 1, 1,
         {"  ", "(\033[4m\033[1;34ma界́", "\033[0m", "\n",
          "  ", "\033[4m\033[1;34mbc", "\033[0m", "\n", "  ", "(\033[90ma\033[0m))", "\n"}, 8, 10, 11},
        {"([hello](a)", " ", "b)", 8, 2, 1, 0,
         {"  ", "(hell", "\n", "  ", "o", "\n", "  ", "(a)", "\n", "  ", "b)", "\n"}, 6, 8, 12},
        {"- [x]", " ", "a", 10, 2, 1, 0,
         {"  ", "-", " ", "[x]", " ", "a", "\n"}, 0, 4, 7},
        {"-  [x]", " ", "a", 10, 2, 1, 0,
         {"  ", "-", " ", "[x]", " ", "a", "\n"}, 0, 4, 7},
        {"- [x] <https://a.com", ">", " next", 8, 2, 1, 0,
         {"  ", "-", " ", "[x]", "\n", "  ", "a.com", "\n", "  ", "next", "\n"}, 4, 7, 11},
        {"- [X] *text*", " ", "end", 6, 0, 1, 0,
         {"-", " ", "[X]", "\n", "text", "\n", "end", "\n"}, 3, 5, 8},
        {"- [x]", " ", "a", 10, 2, 1, 1,
         {"  ", "\033[36m-", "\033[0m", " ", "[x]", " ", "a", "\n"}, 0, 5, 8},
        {"- [ ]", " ", "a", 10, 2, 1, 0,
         {"  ", "-", " ", "[", " ", "]", " ", "a", "\n"}, 0, 6, 9},
        {"- [X]", " ", "a b", 10, 2, 1, 0,
         {"  ", "-", " ", "[X]", " ", "a", "\n", "  ", "      ", "b", "\n"}, 0, 4, 11},
        {"abc **_hello_", "*", "*", 8, 0, 0, 0,
         {"abc", "\n", "hello", "\n"}, 1, 3, 4},
        {"*Use:*", "*", "bold** here*", 80, 0, 0, 0,
         {"Use:", "bold", " ", "here", "\n"}, 0, 1, 5},
        {"*Use:*", "*", "*both*** now*", 80, 0, 0, 0,
         {"Use:", "both", " ", "now", "\n"}, 0, 1, 5},
        {"**Note:**", "*", "important*** text**", 80, 0, 0, 0,
         {"Note:", "important", " ", "text", "\n"}, 0, 1, 5},
        {"**Note:**", "*", "*bold** end", 80, 0, 0, 0,
         {"Note:", "bold", " ", "end", "\n"}, 0, 1, 5},
        {"**See (**", "N", "ote:** carefully)** end", 80, 0, 0, 0,
         {"See", " ", "(", "Note:", " ", "carefully)", " ", "end", "\n"}, 1, 3, 9},
        {"**[call](url)**", "s", ".", 80, 0, 0, 0,
         {"call", " ", "(url)", "s.", "\n"}, 2, 3, 5},
        {"**[call](url)**", ".", " Next", 80, 0, 0, 0,
         {"call", " ", "(url)", ".", " ", "Next", "\n"}, 2, 4, 7},
        {"See _word__", ".", " Plain after.", 80, 0, 0, 0,
         {"See", " ", "word", "_.", " ", "Plain", " ", "after.", "\n"}, 3, 3, 9},
        {"See _word__\342\200", "\235", " Plain", 80, 0, 0, 0,
         {"See", " ", "word", "_”", " ", "Plain", "\n"}, 3, 3, 7},
        {"*foo bar**\347\225", "\214", "** test*", 80, 0, 0, 0,
         {"foo", " ", "bar", "界", " ", "test", "\n"}, 1, 3, 7},
        {"__See Note:__", "_", "important___ text__", 80, 0, 0, 0,
         {"See", " ", "Note:", "important", " ", "text", "\n"}, 1, 3, 7},
        {"Visit www.example.com/abcdef[details](y", ")", " next", 24, 0, 2, 0,
         {"Visit", "\n", "www.example.com/abcdef", "\n", "details", " ", "(y)", " ", "next", "\n"}, 1, 6, 10},
        {"Visit www.example.com/abcdef[**details**](y", ")", " next", 24, 0, 2, 1,
         {"Visit", "\n", "www.example.com/abcdef", "\n", "\033[4m\033[1;34m\033[1m\033[1;37mdetails",
          "\033[0m ", "(\033[90my\033[0m)", " ", "next", "\n"}, 1, 6, 10},
        {"www.example.com/abc[界](y", ")", " next", 22, 0, 2, 0,
         {"www.example.com/abc", "\n", "界", " ", "(y)", " ", "next", "\n"}, 0, 4, 8},
        {"www.example.com/abc[界](y", ")", " next", 23, 0, 2, 0,
         {"www.example.com/abc", "界", "\n", "(y)", " ", "next", "\n"}, 0, 3, 7},
        {"*See Use:**", "*", "both*** now*", 80, 0, 0, 0,
         {"See", " ", "Use:", "both", " ", "now", "\n"}, 1, 3, 7},
        {"_Note:__", "_", "both___ now_", 80, 0, 0, 0,
         {"Note:", "both", " ", "now", "\n"}, 1, 1, 5},
        {"***2 *", " ", "3 = 6***", 80, 0, 0, 0,
         {"2", " ", "*", " ", "3", " ", "=", " ", "6", "\n"}, 1, 3, 10},
        {"*a **b\302\240*", "*", "*c*** d** e* f", 80, 0, 0, 0,
         {"a", " ", "b\302\240", "c", " ", "d", " ", "e", " ", "f", "\n"}, 1, 3, 11},
        {"*a **b\302\240_\347\225", "\214", "_ d** e* f", 80, 0, 0, 0,
         {"a", " ", "b\302\240", "界", " ", "d", " ", "e", " ", "f", "\n"}, 1, 3, 11},
        {"*a **2 *\302", "\240", "3** e* f", 80, 0, 0, 0,
         {"a", " ", "2", " ", "*\302\2403", " ", "e", " ", "f", "\n"}, 3, 3, 10},
        {"*a **2\302\240*\302", "\240", "3** e* f", 80, 0, 0, 0,
         {"a", " ", "2\302\240*\302\2403", " ", "e", " ", "f", "\n"}, 1, 1, 8},
        {"***2 **", " ", "3***", 80, 0, 0, 0,
         {"2", " ", "**", " ", "3", "\n"}, 1, 3, 6},
        {"***2 ***", " ", "3***", 80, 0, 0, 0,
         {"2", " ", "***", " ", "3", "\n"}, 1, 3, 6},
        {"___a _", " ", "b___", 80, 0, 0, 0,
         {"a", " ", "_", " ", "b", "\n"}, 1, 3, 6},
        {"Note _Use:_", "_", "bold__ here_", 80, 0, 0, 0,
         {"Note", " ", "Use:", "bold", " ", "here", "\n"}, 1, 3, 7},
        {"*foo bar**", "b", "az** test*", 80, 0, 0, 0,
         {"foo", " ", "bar", "baz", " ", "test", "\n"}, 1, 3, 7},
        {"**See _https://example.com_.**", " ", "Done", 80, 0, 0, 0,
         {"See", " ", "https://example.com.", " ", "Done", "\n"}, 1, 3, 6},
        {"*a **b _https://x_.**", " ", "e* f", 80, 0, 0, 0,
         {"a", " ", "b", " ", "https://x.", " ", "e", " ", "f", "\n"}, 3, 5, 10},
        {"*a **b _https://x_.**", " ", "e* f", 80, 0, 0, 1,
         {"\033[3m\033[34ma", " ", "\033[0m\033[1m\033[3m\033[1;35mb", " ", "\033[0m\033[1m\033[1;37mhttps://x",
          "\033[0m\033[1m\033[3m\033[1;35m.", "\033[0m\033[3m\033[34m ", "e", "\033[0m ", "f", "\n"}, 3, 6, 11},
        {"**See _https://x_.**extra_**", " ", "Done", 80, 0, 0, 0,
         {"See", " ", "https://x_.**extra", " ", "Done", "\n"}, 1, 3, 6},
        {"***https://x/a(*foo*)***", " ", "next", 80, 0, 0, 0,
         {"https://x/a(*foo*)", " ", "next", "\n"}, 0, 1, 4},
        {"***https://x/a(*foo*)***", " ", "next", 80, 0, 0, 1,
         {"\033[1m\033[3m\033[1;35mhttps://x/a(*foo*)\033[0m", " ", "next", "\n"}, 0, 1, 4},
        {"abc **_hell_", "*", "*", 8, 0, 0, 0,
         {"abc", " ", "hell", "\n"}, 1, 3, 4},
        {"abc **_hello_", "*", "*", 8, 0, 0, 1,
         {"abc", "\033[0m", "\n", "\033[1m\033[3m\033[1;35mhello", "\033[0m", "\n"}, 1, 4, 6},
        {"abc **_hell_", "*", "*", 8, 0, 0, 1,
         {"abc", " ", "\033[0m\033[1m\033[3m\033[1;35mhell", "\033[0m", "\n"}, 1, 3, 5},
        {"**_https://x_**&nbsp", ";", "abc hi", 10, 0, 0, 0,
         {"https://x", " abc", " ", "hi", "\n"}, 0, 1, 5},
        {"**_https://x_**&nbsp", ";", "abcdefghijklmnop hi", 10, 0, 0, 0,
         {"https://x", " abcdefghijklmnop", " ", "hi", "\n"}, 0, 1, 5},
        {"***https://x*&nbsp", ";", "abc** hi", 10, 0, 0, 0,
         {"https://x", " abc", " ", "hi", "\n"}, 0, 1, 5},
        {"**_https://x_**\302", "\240", "abc hi", 10, 0, 0, 0,
         {"https://x", "\302\240abc", " ", "hi", "\n"}, 0, 1, 5},
        {"**_https://x_**&nbsp", ";", "abc hi", 10, 0, 0, 1,
         {"\033[0m\033[1m\033[3m\033[1;35mhttps://x", "\033[0m abc", " ", "hi", "\n"}, 0, 1, 5},
        {"***https://x**&nbsp", ";", "abc* hi", 10, 0, 0, 1,
         {"\033[1m\033[3m\033[1;35mhttps://x", "\033[0m\033[3m\033[34m abc", "\033[0m ", "hi", "\n"}, 0, 1, 5}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        opts.width = cases[i].width;
        opts.margin_left = cases[i].left;
        opts.margin_right = cases[i].right;
        opts.ansi_mode = cases[i].styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += feed_bytewise(inst, &sink, &cap, cases[i].before);
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].initial, cases[i].before);
        fails += feed_checked_byte(inst, &sink, &cap, cases[i].deciding);
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].resolved, cases[i].before);
        fails += expect_trace_matches_writes(&cap, cases[i].before);
        fails += feed_bytewise(inst, &sink, &cap, cases[i].rest);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, cases[i].before);
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].total, cases[i].before);
        fails += expect_trace_matches_writes(&cap, cases[i].before);
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_nested_opener_prefix(void)
{
    static const struct {
        const char *markers;
        size_t limit;
        const char *writes[3];
        size_t count;
    } cases[] = {
        {"****", 4, {"abcd", "\n"}, 2},
        {"****", 5, {"abcd", "*", "\n"}, 3},
        {"****", 6, {"abcd", "*x", "\n"}, 3},
        {"*****", 80, {"abcd", "**x", "\n"}, 3}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += expect(mdf_set_word_buffer(inst, cases[i].limit, 1) == MDF_OK, "limit attached word");
        fails += feed_bytewise(inst, &sink, &cap, "abcd");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].markers);
        fails += expect(!cap.write_count && !cap.trace_count, "marker run alone can still be literal");
        fails += feed_checked_byte(inst, &sink, &cap, "x");
        fails += expect_write_sequence(&cap, cases[i].writes, 1, "nested content decides plain prefix");
        fails += expect_trace_matches_writes(&cap, "plain prefix trace agrees at the deciding byte");
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish unmatched nested markers");
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count, "markers follow charged prefix");
        fails += expect_trace_matches_writes(&cap, "nested recovery preserves sink and trace order");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_attached_nested_boundaries(void)
{
    static const struct {
        const char *first;
        const char *rest;
        size_t limit;
        int styled;
        const char *writes[8];
        size_t first_count;
        size_t count;
    } cases[] = {
        {"See&nbsp;**_https://x/a_**", "end", 15, 0, {"See https://x/a", " ", "end", "\n"}, 1, 4},
        {"**_http://x_**.", "end", 8, 1, {"\033[0m\033[1m\033[3m\033[1;35mhttp://x", "\033[0m ", "end", "\n"}, 1, 4},
        {"**_http://x_**.", "end", 9, 1, {"\033[0m\033[1m\033[3m\033[1;35mhttp://x", "\033[0m.", " ", "end", "\n"}, 2, 5},
        {"label=*foo", "**ok** abc* end", 6, 0, {"label=", " ", "ok", " ", "abc", " ", "end", "\n"}, 1, 8},
        {"label=*foo", "**ok** abc* end", 5, 0, {"label", " ", "ok", " ", "abc", " ", "end", "\n"}, 1, 8},
        {"label=*foo", "**ok** abc* end", 7, 0, {"label=f", " ", "ok", " ", "abc", " ", "end", "\n"}, 1, 8},
        {"label=*foo", "**ok** abc* end", 6, 1,
         {"label=", " ", "\033[0m\033[1m\033[3m\033[1;35mok", "\033[0m\033[3m\033[34m ", "abc", "\033[0m ", "end", "\n"}, 1, 8}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.osc8 = 0;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        opts.ansi_mode = cases[i].styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += expect(mdf_set_word_buffer(inst, cases[i].limit, 1) == MDF_OK, cases[i].first);
        fails += feed_bytewise(inst, &sink, &cap, cases[i].first);
        fails += expect(!cap.write_count && !cap.trace_count, "attached word awaits its boundary");
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].first_count, cases[i].first);
        fails += expect_trace_matches_writes(&cap, cases[i].first);
        fails += feed_bytewise(inst, &sink, &cap, cases[i].rest);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, cases[i].rest);
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count, cases[i].rest);
        fails += expect_trace_matches_writes(&cap, cases[i].rest);
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_truncated_emphasis_contract(void)
{
    static const struct {
        const char *source;
        size_t limit;
    } wide[] = {
        {"*a é*xy z", 1}, {"*a 界*xy z", 2}, {"**a 界**xy z", 2}, {"_a 界_xy z", 2}, {"*a 😄*xy z", 3}
    };
    static const struct {
        const char *source;
        const char *retained;
        size_t resize_at;
    } cases[] = {
        {"abc*de*fgh*ij there* ok", "abc*de*fgh *there* ok", 0},
        {"abc*de*fg*hijkl there* ok", "abc*de*fg*h there* ok", 12},
        {"*abc*def*ghi there* ok", "*abc*def*gh there* ok", 0},
        {"abc*de*fg*hi there* ok", "abc*de*fg*h there* ok", 0},
        {"abc*de*fg***hi there*** ok", "abc*de*fg***h there*** ok", 0},
        {"abc*de*fg**hi there** ok", "abc*de*fg**h there** ok", 0},
        {"abc*de*fg*hi\\* there* ok", "abc*de*fg*h there* ok", 0},
        {"abc*de*fg*hi* there ok", "abc*de*fg*h* there ok", 0},
        {"abc*de*fg**hi** there ok", "abc*de*fg**h** there ok", 0},
        {"abc*de*fg*hi*extra there ok", "abc*de*fg*h* there ok", 0}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    size_t i;
    const char *p;
    int styled;
    int fails;

    fails = 0;
    for (styled = 0; styled <= 1; styled++) {
        mdf_options_init(&opts);
        opts.width = 80;
        opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        opts.osc8 = 0;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        for (i = 0; i < sizeof(wide) / sizeof(wide[0]); i++) {
            char *plain;

            memset(&cap, 0, sizeof(cap));
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
            fails += expect(mdf_set_word_buffer(inst, wide[i].limit, 1) == MDF_OK, wide[i].source);
            fails += feed_bytewise(inst, &sink, &cap, wide[i].source);
            if (!styled) fails += expect_output_equals(&cap, "a", wide[i].source);
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, wide[i].source);
            fails += expect_trace_matches_writes(&cap, wide[i].source);
            plain = strip_ansi(cap.out);
            fails += expect(plain && !strcmp(plain, "a z\n"), wide[i].source);
            free(plain);
            inst->destroy(inst);
            capture_free(&cap);
        }
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            memset(&cap, 0, sizeof(cap));
            opts.write_trace.userdata = &cap;
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
            fails += expect(mdf_set_word_buffer(inst, 8, 1) == MDF_OK, "bound attached word");
            for (p = cases[i].source; *p != ' '; p++) {
                if (cases[i].resize_at && (size_t)(p - cases[i].source) == cases[i].resize_at)
                    fails += expect(mdf_set_geometry(inst, 80, 0, 1) == MDF_OK, "resize a truncated word");
                fails += feed_checked_byte(inst, &sink, &cap, p);
            }
            fails += expect(cap.write_count == (strstr(cases[i].source, "extra") ? 2u : 1u),
                            "only the closed attached styles have emitted");
            fails += expect_trace_matches_writes(&cap, cases[i].source);
            fails += feed_checked_byte(inst, &sink, &cap, p++);
            if (!styled) fails += expect_output_equals(&cap, "abcdefgh", cases[i].source);
            fails += expect_trace_matches_writes(&cap, cases[i].source);
            fails += feed_bytewise(inst, &sink, &cap, p);
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "truncated emphasis finishes");
            fails += expect_trace_matches_writes(&cap, cases[i].source);
            inst->destroy(inst);
            fails += expect(incremental_capture(&opts, cases[i].retained, 1, &baseline) == MDF_OK, cases[i].retained);
            fails += expect_trace_matches_writes(&baseline, cases[i].retained);
            fails += expect_capture_writes_equal(&cap, &baseline, cases[i].source);
            if (!styled) fails += expect_output_equals(&cap, "abcdefgh there ok\n", cases[i].source);
            capture_free(&cap);
            capture_free(&baseline);
        }
    }
    return fails;
}

static int test_runtime_geometry_pending_contract(void)
{
    static const char *const pending[] = {
        "`abcdefghij`", "<https://example.com/abcdefghij>"
    };
    static const char suffix[] = " tail\n";
    size_t i;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(pending) / sizeof(pending[0]); i++) {
        mdf_options opts;
        mdf_sink sink;
        mdf *inst;
        capture cap;
        capture baseline;
        char full[128];
        mdf_status st;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        memset(&baseline, 0, sizeof(baseline));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.width = 80;
        opts.boring = 1;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        if (st == MDF_OK) st = inst->set_sink(inst, &sink);
        if (st == MDF_OK) st = inst->feed(inst, pending[i], strlen(pending[i]));
        fails += expect(st == MDF_OK && cap.write_count == 0 && cap.trace_count == 0,
                        "runtime geometry retains inline decision before its boundary");
        if (st == MDF_OK) st = mdf_set_geometry(inst, 12, 2, 2);
        fails += expect(st == MDF_OK && cap.write_count == 0 && cap.trace_count == 0,
                        "pending geometry change does not emit or trace");
        if (st == MDF_OK) st = inst->feed(inst, suffix, strlen(suffix));
        if (st == MDF_OK) st = inst->finish_document(inst);
        fails += expect(st == MDF_OK && cap.failed == 0,
                        "pending decision emits under new geometry");
        fails += expect_trace_matches_writes(&cap,
                                             "pending geometry sink writes match traces");
        if (inst != NULL) inst->destroy(inst);
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.width = 12;
        opts.margin_left = 2;
        opts.margin_right = 2;
        opts.boring = 1;
        strcpy(full, pending[i]);
        strcat(full, suffix);
        st = render_capture(MDF_FORMAT_ANSI, &opts, full, strlen(full), &baseline);
        fails += expect(st == MDF_OK && cap.out != NULL && baseline.out != NULL &&
                        strcmp(cap.out, baseline.out) == 0,
                        "pending inline code and link match new-geometry baseline");
        capture_free(&baseline);
        capture_free(&cap);
    }
    return fails;
}

static int test_runtime_geometry_midline_contract(void)
{
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t writes_before;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 20;
    opts.boring = 1;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) st = inst->set_sink(inst, &sink);
    if (st == MDF_OK) st = inst->feed(inst, "alpha ", 6);
    writes_before = cap.write_count;
    if (st == MDF_OK) st = inst->set_geometry(inst, 20, 2, 2);
    fails += expect(st == MDF_OK && cap.write_count == writes_before,
                    "midline margin change does not insert a prefix immediately");
    if (st == MDF_OK) st = inst->feed(inst, "beta\n\nnext\n", 11);
    if (st == MDF_OK) st = inst->finish_document(inst);
    fails += expect(st == MDF_OK && cap.out != NULL &&
                    strcmp(cap.out, "alpha beta\n\n  next\n") == 0,
                    "new left margin starts on next line, not inside committed text");
    fails += expect_trace_matches_writes(&cap,
                                         "midline geometry sink writes match traces");
    if (inst != NULL) inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_runtime_geometry_zero_margin_after_newline_contract(void)
{
    static const char first[] = "alpha\n\nbeta ";
    static const char rest[] = "tail\n\nnext\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t committed_len;
    size_t committed_writes;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 20;
    opts.boring = 1;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) st = inst->set_sink(inst, &sink);
    if (st == MDF_OK) st = inst->feed(inst, first, strlen(first));
    fails += expect(st == MDF_OK && cap.out != NULL &&
                    strcmp(cap.out, "alpha\n\nbeta") == 0,
                    "zero-margin line emits before a geometry change");
    committed_len = cap.out_len;
    committed_writes = cap.write_count;
    if (st == MDF_OK) st = inst->set_geometry(inst, 20, 2, 0);
    fails += expect(st == MDF_OK && cap.out_len == committed_len &&
                    cap.write_count == committed_writes,
                    "zero-to-positive margin change does not emit");
    if (st == MDF_OK) st = inst->feed(inst, rest, strlen(rest));
    if (st == MDF_OK) st = inst->finish_document(inst);
    fails += expect(st == MDF_OK && cap.out != NULL &&
                    strcmp(cap.out, "alpha\n\nbeta tail\n\n  next\n") == 0,
                    "new margin starts on a future line after earlier newlines");
    fails += expect_trace_matches_writes(&cap,
                                         "zero-to-positive margin sink writes match traces");
    if (inst != NULL) inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_runtime_geometry_margin_transition_matrix(void)
{
    struct margin_case {
        const char *first;
        const char *rest;
        const char *expected;
        int initial_left;
        int new_left;
    };
    static const struct margin_case cases[] = {
        {"", "alpha\n", "  alpha\n", 0, 2},
        {"alpha\n\n", "beta\n", "alpha\n\n  beta\n", 0, 2},
        {"alpha ", "beta\n\nnext\n", "alpha beta\n\n  next\n", 0, 2},
        {"alpha\n\nbeta ", "tail\n\nnext\n", "alpha\n\nbeta tail\n\n  next\n", 0, 2},
        {"alpha\n\nbeta ``a``", "`b`` tail\n\nnext\n",
         "alpha\n\nbeta a```b tail\n\n  next\n", 0, 2},
        {"alpha\n\nbeta `code`", " tail\n\nnext\n",
         "alpha\n\nbeta code tail\n\n  next\n", 0, 2},
        {"alpha\n\nbeta <https://example.com>", " tail\n\nnext\n",
         "alpha\n\nbeta https://example.com tail\n\n  next\n", 0, 2},
        {"alpha\n\nbeta [site](https://example.com)", " tail\n\nnext\n",
         "alpha\n\nbeta site (https://example.com) tail\n\n  next\n", 0, 2},
        {"alpha\n\nbeta ", "tail\n\nnext\n", "  alpha\n\n  beta tail\n\nnext\n", 2, 0}
    };
    size_t i;
    size_t chunk_mode;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      for (chunk_mode = 0; chunk_mode < 2; chunk_mode++) {
        mdf_options opts;
        mdf_sink sink;
        mdf *inst;
        capture cap;
        mdf_status st;
        size_t writes_before;
        size_t traces_before;
        size_t j;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.width = 80;
        opts.margin_left = cases[i].initial_left;
        opts.boring = 1;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        if (st == MDF_OK) st = inst->set_sink(inst, &sink);
        if (st == MDF_OK && chunk_mode == 0 && cases[i].first[0] != '\0') {
            st = inst->feed(inst, cases[i].first, strlen(cases[i].first));
        } else if (st == MDF_OK) {
            for (j = 0; j < strlen(cases[i].first) && st == MDF_OK; j++) {
                st = inst->feed(inst, cases[i].first + j, 1);
            }
        }
        writes_before = cap.write_count;
        traces_before = cap.trace_count;
        if (st == MDF_OK) st = inst->set_geometry(inst, 80, cases[i].new_left, 0);
        if (st != MDF_OK || cap.write_count != writes_before ||
            cap.trace_count != traces_before) {
            fprintf(stderr, "margin case %lu chunk %lu setter status %d\n",
                    (unsigned long)i, (unsigned long)chunk_mode, (int)st);
        }
        fails += expect(st == MDF_OK && cap.write_count == writes_before &&
                        cap.trace_count == traces_before,
                        "margin transition never emits or traces from its setter");
        if (st == MDF_OK && chunk_mode == 0) {
            st = inst->feed(inst, cases[i].rest, strlen(cases[i].rest));
        } else if (st == MDF_OK) {
            for (j = 0; j < strlen(cases[i].rest) && st == MDF_OK; j++) {
                st = inst->feed(inst, cases[i].rest + j, 1);
            }
        }
        if (st == MDF_OK) st = inst->finish_document(inst);
        if (st != MDF_OK || cap.out == NULL ||
            strcmp(cap.out, cases[i].expected) != 0) {
            fprintf(stderr, "margin case %lu chunk %lu output: %s\n",
                    (unsigned long)i, (unsigned long)chunk_mode,
                    cap.out == NULL ? "(null)" : cap.out);
        }
        fails += expect(st == MDF_OK && cap.out != NULL &&
                        strcmp(cap.out, cases[i].expected) == 0,
                        "margin transition preserves committed lines and updates future lines");
        fails += expect_trace_matches_writes(&cap,
                                             "margin transition sink writes match traces");
        if (inst != NULL) inst->destroy(inst);
        capture_free(&cap);
      }
    }
    return fails;
}

static int test_runtime_geometry_repeated_midline_updates(void)
{
    static const char *const first[] = {
        "alpha\n\nbeta ",
        "alpha\n\nbeta `code`",
        "alpha\n\nbeta <https://example.com>",
        "alpha\n\nbeta [site](https://example.com)"
    };
    static const char *const rest[] = {
        "tail\n\nnext\n", " tail\n\nnext\n", " tail\n\nnext\n",
        " tail\n\nnext\n"
    };
    static const char *const expected[] = {
        "alpha\n\nbeta tail\n\n   next\n",
        "alpha\n\nbeta code tail\n\n   next\n",
        "alpha\n\nbeta https://example.com tail\n\n   next\n",
        "alpha\n\nbeta site (https://example.com) tail\n\n   next\n"
    };
    size_t i;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(first) / sizeof(first[0]); i++) {
        mdf_options opts;
        mdf_sink sink;
        mdf *inst;
        capture cap;
        mdf_status st;
        size_t writes_before;
        size_t traces_before;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.width = 80;
        opts.boring = 1;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        if (st == MDF_OK) st = inst->set_sink(inst, &sink);
        if (st == MDF_OK) st = inst->feed(inst, first[i], strlen(first[i]));
        writes_before = cap.write_count;
        traces_before = cap.trace_count;
        if (st == MDF_OK) {
            mdf_status invalid;

            invalid = inst->set_geometry(inst, 4, 2, 1);
            fails += expect(invalid == MDF_ERROR_INVALID &&
                            cap.write_count == writes_before &&
                            cap.trace_count == traces_before,
                            "invalid midline geometry leaves output unchanged");
        }
        if (st == MDF_OK) st = inst->set_geometry(inst, 25, 2, 1);
        if (st == MDF_OK) st = inst->set_width(inst, 30);
        if (st == MDF_OK) st = inst->set_geometry(inst, 40, 0, 0);
        if (st == MDF_OK) st = inst->set_geometry(inst, 40, 3, 2);
        if (st == MDF_OK) st = inst->flush(inst);
        fails += expect(st == MDF_OK && cap.write_count == writes_before &&
                        cap.trace_count == traces_before,
                        "repeated geometry and width updates leave committed output untouched");
        if (st == MDF_OK) st = inst->feed(inst, rest[i], strlen(rest[i]));
        if (st == MDF_OK) st = inst->finish_document(inst);
        if (st != MDF_OK || cap.out == NULL || strcmp(cap.out, expected[i]) != 0) {
            fprintf(stderr, "repeated margin case %lu output: %s\n",
                    (unsigned long)i, cap.out == NULL ? "(null)" : cap.out);
        }
        fails += expect(st == MDF_OK && cap.out != NULL &&
                        strcmp(cap.out, expected[i]) == 0,
                        "latest margin applies on next line after repeated updates");
        if (st == MDF_OK) st = inst->begin_document(inst);
        if (st == MDF_OK) st = inst->feed(inst, "fresh\n", 6);
        if (st == MDF_OK) st = inst->finish_document(inst);
        fails += expect(st == MDF_OK && cap.out != NULL &&
                        strstr(cap.out, "\n   fresh\n") != NULL,
                        "new document clears prior-line margin suppression");
        fails += expect_trace_matches_writes(&cap,
                                             "repeated geometry sink writes match traces");
        if (inst != NULL) inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_runtime_geometry_midline_pending_contract(void)
{
    static const char *const pending[] = {"a `b`", "a <https://example.com>"};
    static const char *const expected_prefix[] = {"a b tail", "a https://example.com tail"};
    size_t i;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(pending) / sizeof(pending[0]); i++) {
        mdf_options opts;
        mdf_sink sink;
        mdf *inst;
        capture cap;
        mdf_status st;
        size_t writes_before;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.width = 80;
        opts.boring = 1;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        if (st == MDF_OK) st = inst->set_sink(inst, &sink);
        if (st == MDF_OK) st = inst->feed(inst, pending[i], strlen(pending[i]));
        writes_before = cap.write_count;
        if (st == MDF_OK) st = inst->set_geometry(inst, 80, 2, 2);
        fails += expect(st == MDF_OK && cap.write_count == writes_before,
                        "midline pending geometry change does not emit");
        if (st == MDF_OK) st = inst->feed(inst, " tail\n\nnext\n", 12);
        if (st == MDF_OK) st = inst->finish_document(inst);
        fails += expect(st == MDF_OK && cap.out != NULL &&
                        strstr(cap.out, expected_prefix[i]) == cap.out &&
                        strstr(cap.out, "\n  next\n") != NULL,
                        "pending code/link keeps committed separator and applies next-line margin");
        fails += expect_trace_matches_writes(&cap,
                                             "midline pending geometry sink writes match traces");
        if (inst != NULL) inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_runtime_geometry_quoted_list_contract(void)
{
    static const char first[] = "- item\n  > alpha ";
    static const char rest[] = "beta gamma delta epsilon zeta eta theta iota\n";
    static const int old_margins[] = {0, 4};
    static const int new_margins[] = {4, 0};
    static const char *const committed[] = {"- item\n  > alpha", "    - item\n      > alpha"};
    static const char *const remaining[] = {
        " beta gamma delta\n      > epsilon zeta eta theta\n      > iota\n",
        " beta gamma delta\n  > epsilon zeta eta theta\n  > iota\n"
    };
    size_t i;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(old_margins) / sizeof(old_margins[0]); i++) {
        mdf_options opts;
        mdf_sink sink;
        mdf *inst;
        capture cap;
        mdf_status st;
        size_t committed_len;
        size_t committed_writes;

        inst = NULL;
        memset(&cap, 0, sizeof(cap));
        mdf_options_init(&opts);
        opts.ansi_mode = MDF_ANSI_ON;
        opts.width = 30;
        opts.margin_left = old_margins[i];
        opts.boring = 1;
        opts.write_trace.userdata = &cap;
        opts.write_trace.emit = capture_trace;
        sink.userdata = &cap;
        sink.write = capture_write;
        st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
        if (st == MDF_OK) st = inst->set_sink(inst, &sink);
        if (st == MDF_OK) st = inst->feed(inst, first, strlen(first));
        committed_len = cap.out_len;
        committed_writes = cap.write_count;
        fails += expect(st == MDF_OK && cap.out && !strcmp(cap.out, committed[i]),
                        "quote starts beneath the item at the original left margin");
        if (st == MDF_OK) st = inst->set_geometry(inst, 30, new_margins[i], 0);
        fails += expect(st == MDF_OK && cap.out_len == committed_len &&
                        cap.write_count == committed_writes,
                        "quoted-list geometry change preserves committed output");
        if (st == MDF_OK) st = inst->feed(inst, rest, strlen(rest));
        if (st == MDF_OK) st = inst->finish_document(inst);
        fails += expect(st == MDF_OK && cap.out != NULL &&
                        !strcmp(cap.out + committed_len, remaining[i]),
                        "quoted-list continuation uses the new left margin");
        fails += expect_trace_matches_writes(&cap,
                                             "quoted-list geometry sink writes match traces");
        if (inst != NULL) inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

/* The second source marker still occupies three columns, but 10.
 * needs four. At exactly four available columns omit that indent and
 * give the entire width to the cells. With five columns keep it. */
static int check_list_table_padding(int quoted, int margin, int width, int m)
{
    static const char *const start[] = {
        "9. x\n1. y\n   | aaa |\n   |---|\n   | bbb |\n",
        "> 9. x\n> 1. y\n>    | aaa |\n>    |---|\n>    | bbb |\n"
    };
    static const char *const last[] = {"   | ccc |\n", ">    | ccc |\n"};
    static const mdf_table_buffer_mode modes[] = {MDF_TABLE_BUFFER_FULL, MDF_TABLE_BUFFER_ROW};
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t committed;
    int extra;
    int resized;
    char expected[96];
    char prefix[8];
    int fails;

    fails = 0;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    extra = 2 * (margin + quoted);
    opts.width = width + extra;
    opts.margin_left = opts.margin_right = margin;
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.table_wire_mode = MDF_TABLE_WIRE_SPACE;
    opts.table_buffer_mode = modes[m];
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
    fails += feed_bytewise(inst, &sink, &cap, start[quoted]);
    committed = cap.out_len;
    fails += expect(cap.out && (strchr(cap.out, 'b') != NULL) == (modes[m] == MDF_TABLE_BUFFER_ROW),
                    "row mode alone emits the first body row at its newline");
    resized = width <= 4 ? 7 : 4;
    fails += expect(mdf_set_geometry(inst, resized + extra, margin, margin) == MDF_OK &&
                    cap.out_len == committed, "resize does not emit a table prefix");
    fails += feed_bytewise(inst, &sink, &cap, last[quoted]);
    fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "numbered list table finishes");
    sprintf(prefix, "%s%s", margin ? " " : "", quoted ? "> " : "");
    sprintf(expected, "\n%s%sccc\n", prefix, resized > 4 ? "    " : "");
    fails += expect_contains(cap.out, expected, "resized row uses the current hanging indent");
    if (modes[m] == MDF_TABLE_BUFFER_FULL || width <= 4 || width == 7) {
        sprintf(expected, "\n%s%sbbb\n", prefix,
                (modes[m] == MDF_TABLE_BUFFER_ROW ? width : resized) > 4 ? "    " : "");
    } else if (width == 5) {
        sprintf(expected, "\n%s    b\n%s    b\n%s    b\n", prefix, prefix, prefix);
    } else {
        sprintf(expected, "\n%s    bb\n%s    b \n", prefix, prefix);
    }
    fails += expect_contains(cap.out, expected, "first row uses its emission width");
    fails += expect_trace_matches_writes(&cap, "numbered list table trace matches sink");
    inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_list_table_padding(void)
{
    int quoted;
    int margin;
    int width;
    int m;

    for (quoted = 0; quoted <= 1; quoted++)
        for (margin = 0; margin <= 1; margin++)
            for (width = 3; width <= 7; width++)
                for (m = 0; m < 2; m++)
                    if (check_list_table_padding(quoted, margin, width, m)) return 1;
    return 0;
}

static int test_quoted_table_resize(void)
{
    static const char first[] = "> 1. a\n>    > | h |\n>    > |---|\n>    > | b |\n";
    static const int widths[] = {7, 40};
    static const char *prefix[] = {"> > ", ">    > "};
    static const mdf_table_buffer_mode modes[] = {MDF_TABLE_BUFFER_FULL, MDF_TABLE_BUFFER_ROW};
    size_t i;
    size_t m;
    int fails;

    fails = 0;
    for (m = 0; m < 2; m++) {
        for (i = 0; i < 2; i++) {
            mdf_options opts;
            mdf_sink sink;
            mdf *inst;
            capture cap;
            size_t committed;
            char expected[96];

            memset(&cap, 0, sizeof(cap));
            mdf_options_init(&opts);
            opts.width = widths[i];
            opts.ansi_mode = MDF_ANSI_OFF;
            opts.table_wire_mode = MDF_TABLE_WIRE_ASCII;
            opts.table_buffer_mode = modes[m];
            opts.write_trace.userdata = &cap;
            opts.write_trace.emit = capture_trace;
            sink.userdata = &cap;
            sink.write = capture_write;
            if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
            fails += feed_bytewise(inst, &sink, &cap, first);
            committed = cap.out_len;
            fails += expect(cap.out && (strstr(cap.out, "| b |") != NULL) == (modes[m] == MDF_TABLE_BUFFER_ROW),
                            "only row mode commits the first quoted row before resize");
            fails += expect(mdf_set_geometry(inst, widths[1 - i], 0, 0) == MDF_OK && cap.out_len == committed,
                            "changing geometry leaves the quoted table sink untouched");
            fails += feed_bytewise(inst, &sink, &cap, ">    > | c |\n");
            fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "quoted table finishes after resize");
            sprintf(expected, "%s| c |\n%s+---+\n", prefix[1 - i], prefix[1 - i]);
            fails += expect(cap.out && strstr(cap.out + committed, expected), "new row and border use current geometry");
            sprintf(expected, "%s| b |\n", prefix[modes[m] == MDF_TABLE_BUFFER_ROW ? i : 1 - i]);
            fails += expect(cap.out && strstr(cap.out, expected), "first row uses its emission geometry");
            fails += expect_trace_matches_writes(&cap, "resized quoted table writes match traces");
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_runtime_geometry_row_table_contract(void)
{
    static const char first[] =
        "| Name | Value |\n| --- | --- |\n| AlphaLongWord | 1234567890 |\n";
    static const char second[] = "| BravoLongWord | 67890 |\n";
    static const char third[] = "| Delta | 12345 |\n\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t committed_len;
    size_t committed_writes;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 16;
    opts.boring = 1;
    opts.table_buffer_mode = MDF_TABLE_BUFFER_ROW;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) st = inst->set_sink(inst, &sink);
    if (st == MDF_OK) st = inst->feed(inst, first, strlen(first));
    fails += expect(st == MDF_OK && cap.write_count > 0,
                    "row table emits header and first row before geometry change");
    committed_len = cap.out_len;
    committed_writes = cap.write_count;
    if (st == MDF_OK) st = inst->set_geometry(inst, 40, 2, 2);
    fails += expect(st == MDF_OK && cap.out_len == committed_len &&
                    cap.write_count == committed_writes,
                    "row-table geometry setter does not replay committed rows");
    if (st == MDF_OK) st = inst->feed(inst, second, strlen(second));
    fails += expect(st == MDF_OK && cap.out != NULL &&
                    strstr(cap.out + committed_len, "BravoLongWord") != NULL,
                    "row table recovers natural column width after widening");
    if (cap.out != NULL && committed_len < cap.out_len) {
        fails += expect_line_margins(cap.out + committed_len, 2, 38,
                                     "later row-table output honors new geometry");
    }
    committed_len = cap.out_len;
    if (st == MDF_OK) st = inst->set_geometry(inst, 16, 0, 0);
    if (st == MDF_OK) st = inst->feed(inst, third, strlen(third));
    if (st == MDF_OK) st = inst->finish_document(inst);
    fails += expect(st == MDF_OK && cap.out != NULL &&
                    cap.out_len > committed_len,
                    "row table narrows subsequent rows without restarting the table");
    if (cap.out != NULL && committed_len < cap.out_len) {
        fails += expect_line_margins(cap.out + committed_len, 0, 16,
                                     "narrowed row-table output uses latest geometry");
    }
    fails += expect_trace_matches_writes(&cap,
                                         "row-table geometry sink writes match traces");
    if (inst != NULL) inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_runtime_geometry_row_table_word_width_contract(void)
{
    static const char first[] =
        "| abcdefghij | one two six ten |\n| --- | --- |\n"
        "| abcdefghij | one two six ten |\n";
    static const char second[] = "| abcdefghij | one two six ten |\n\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t committed_len;
    size_t committed_writes;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 20;
    opts.boring = 1;
    opts.table_buffer_mode = MDF_TABLE_BUFFER_ROW;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) st = inst->set_sink(inst, &sink);
    if (st == MDF_OK) st = inst->feed(inst, first, strlen(first));
    fails += expect(st == MDF_OK && cap.write_count > 0 && cap.out != NULL &&
                    strstr(cap.out, "│ abcdefghij │") != NULL,
                    "row table emits whole words before widening");
    committed_len = cap.out_len;
    committed_writes = cap.write_count;
    if (st == MDF_OK) st = inst->set_geometry(inst, 21, 0, 0);
    fails += expect(st == MDF_OK && cap.out_len == committed_len &&
                    cap.write_count == committed_writes,
                    "row-table widening does not replay committed rows");
    if (st == MDF_OK) st = inst->feed(inst, second, strlen(second));
    if (st == MDF_OK) st = inst->finish_document(inst);
    fails += expect(st == MDF_OK && cap.out != NULL &&
                    strstr(cap.out + committed_len, "│ abcdefghij │ one ") != NULL &&
                    strstr(cap.out + committed_len, "│ abcdefg │") == NULL,
                    "row-table widening preserves preferred whole-word widths");
    fails += expect_trace_matches_writes(&cap,
                                         "row-table word-width sink writes match traces");
    if (inst != NULL) inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_runtime_geometry_row_table_wide_glyph_contract(void)
{
    static const char first[] =
        "| 界 | abcdef |\n| --- | --- |\n| 界 | abcdef |\n";
    static const char second[] = "| 界 | abcdef |\n\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t committed_len;
    size_t committed_writes;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 30;
    opts.boring = 1;
    opts.table_buffer_mode = MDF_TABLE_BUFFER_ROW;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) st = inst->set_sink(inst, &sink);
    if (st == MDF_OK) st = inst->feed(inst, first, strlen(first));
    fails += expect(st == MDF_OK && cap.write_count > 0,
                    "wide-glyph row table emits its first row before resize");
    committed_len = cap.out_len;
    committed_writes = cap.write_count;
    if (st == MDF_OK) st = inst->set_geometry(inst, 10, 0, 0);
    fails += expect(st == MDF_OK && cap.out_len == committed_len &&
                    cap.write_count == committed_writes,
                    "wide-glyph row-table resize leaves committed output untouched");
    if (st == MDF_OK) st = inst->feed(inst, second, strlen(second));
    if (st == MDF_OK) st = inst->finish_document(inst);
    fails += expect(st == MDF_OK && cap.out != NULL &&
                    strstr(cap.out + committed_len, "│ 界 │ a │") != NULL &&
                    strstr(cap.out + committed_len, "└────┴───┘") != NULL,
                    "resized row and border respect the wide glyph minimum");
    fails += expect_trace_matches_writes(&cap,
                                         "wide-glyph row-table sink writes match traces");
    if (inst != NULL) inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_runtime_geometry_full_table_contract(void)
{
    static const char first[] =
        "| Name | Value |\n| --- | --- |\n| AlphaLongWord | 1234567890 |\n";
    static const char second[] = "| BravoLongWord | 67890 |\n\n";
    static const char complete[] =
        "| Name | Value |\n| --- | --- |\n| AlphaLongWord | 1234567890 |\n"
        "| BravoLongWord | 67890 |\n\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    capture baseline;
    mdf_status st;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    memset(&baseline, 0, sizeof(baseline));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 80;
    opts.boring = 1;
    opts.table_buffer_mode = MDF_TABLE_BUFFER_FULL;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) st = inst->set_sink(inst, &sink);
    if (st == MDF_OK) st = inst->feed(inst, first, strlen(first));
    fails += expect(st == MDF_OK && cap.write_count == 0 && cap.trace_count == 0,
                    "full table remains undecided before its boundary");
    if (st == MDF_OK) st = inst->set_geometry(inst, 22, 2, 2);
    fails += expect(st == MDF_OK && cap.write_count == 0 && cap.trace_count == 0,
                    "full-table geometry change does not emit or replay");
    if (st == MDF_OK) st = inst->feed(inst, second, strlen(second));
    if (st == MDF_OK) st = inst->finish_document(inst);
    fails += expect(st == MDF_OK && cap.out != NULL,
                    "full table emits under its latest geometry");
    if (cap.out != NULL) {
        fails += expect_line_margins(cap.out, 2, 20,
                                     "full-table output honors changed width and margins");
    }
    fails += expect_trace_matches_writes(&cap,
                                         "full-table geometry sink writes match traces");
    if (inst != NULL) inst->destroy(inst);

    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 22;
    opts.margin_left = 2;
    opts.margin_right = 2;
    opts.boring = 1;
    opts.table_buffer_mode = MDF_TABLE_BUFFER_FULL;
    st = render_capture(MDF_FORMAT_ANSI, &opts, complete, strlen(complete), &baseline);
    fails += expect(st == MDF_OK && cap.out != NULL && baseline.out != NULL &&
                    strcmp(cap.out, baseline.out) == 0,
                    "undecided full table matches a render begun at the new geometry");
    capture_free(&baseline);
    capture_free(&cap);
    return fails;
}

static int test_runtime_geometry_headerless_row_table_contract(void)
{
    static const char first[] =
        "| AlphaLongWord | 1234567890 |\n| BravoLongWord | 67890 |\n";
    static const char second[] = "| LaterLongWord | 42 |\n\n";
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t committed_len;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 12;
    opts.boring = 1;
    opts.table_buffer_mode = MDF_TABLE_BUFFER_ROW;
    opts.table_wire_mode = MDF_TABLE_WIRE_SPACE;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) st = inst->set_sink(inst, &sink);
    if (st == MDF_OK) st = inst->feed(inst, first, strlen(first));
    fails += expect(st == MDF_OK && cap.write_count > 0,
                    "headerless row table emits its first two rows before resize");
    committed_len = cap.out_len;
    if (st == MDF_OK) st = inst->set_geometry(inst, 40, 2, 2);
    fails += expect(st == MDF_OK && cap.out_len == committed_len,
                    "headerless row-table geometry leaves emitted rows untouched");
    if (st == MDF_OK) st = inst->feed(inst, second, strlen(second));
    if (st == MDF_OK) st = inst->finish_document(inst);
    fails += expect(st == MDF_OK && cap.out != NULL &&
                    strstr(cap.out + committed_len, "LaterLongWord") != NULL,
                    "headerless space-wire row table recovers natural width");
    if (cap.out != NULL && committed_len < cap.out_len) {
        fails += expect_line_margins(cap.out + committed_len, 2, 38,
                                     "headerless row-table output honors latest geometry");
    }
    fails += expect_trace_matches_writes(&cap,
                                         "headerless row-table geometry sink writes match traces");
    if (inst != NULL) inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_runtime_geometry_next_document_contract(void)
{
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    mdf_status st;
    size_t committed_len;
    int fails;

    fails = 0;
    inst = NULL;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    opts.width = 12;
    opts.boring = 1;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &inst);
    if (st == MDF_OK) st = inst->set_sink(inst, &sink);
    if (st == MDF_OK) st = inst->feed(inst, "alpha\n", 6);
    if (st == MDF_OK) st = inst->finish_document(inst);
    committed_len = cap.out_len;
    if (st == MDF_OK) st = inst->set_geometry(inst, 12, 2, 2);
    fails += expect(st == MDF_OK && cap.out_len == committed_len,
                    "geometry may change after EOF without replaying the finished document");
    if (st == MDF_OK) st = inst->begin_document(inst);
    if (st == MDF_OK) st = inst->feed(inst, "beta\n", 5);
    if (st == MDF_OK) st = inst->finish_document(inst);
    fails += expect(st == MDF_OK && cap.out != NULL &&
                    strcmp(cap.out, "alpha\n  beta\n") == 0,
                    "next document starts with the updated geometry");
    fails += expect_trace_matches_writes(&cap,
                                         "next-document geometry sink writes match traces");
    if (inst != NULL) inst->destroy(inst);
    capture_free(&cap);
    return fails;
}

static int test_escaped_markdown_contract(void)
{
    static const char *const inputs[] = {
        "\\*\\*bold\\*\\*\n",
        "\\&amp; \\<x\\> \\\\ end\n",
        "prefix \\[x\\]\\(y\\) \\`code\\` \\_em\\_\n",
        "\\\\*em*\n",
        "*a \\*b\\* c*\n",
        "\\",
        "\\q\n",
        "\\\\\n",
        "\\# heading\n\\> quote\n\\-\\-\\-\n",
        "_*(_\\*__ ]\n",
        "**\\[x\\](y)**\n",
        "**\\<https://example.com\\>**\n",
        "(\\*)",
        "http:/\\*",
        "(\\",
        "http:/\\",
        "(\\q)",
        "http:/\\q",
        "**a*\\! b**",
        "**a*\\? b**",
        "**a*\\* b**",
        "**a*\\q b**"
    };
    static const char *const outputs[] = {
        "**bold**\n",
        "&amp; <x> \\ end\n",
        "prefix [x](y) `code` _em_\n",
        "\\em\n",
        "a *b* c\n",
        "\\\n",
        "\\q\n",
        "\\\n",
        "# heading > quote ---\n",
        "*(*]\n",
        "[x](y)\n",
        "<https://example.com>\n",
        "(*)\n",
        "http:/*\n",
        "(\\\n",
        "http:/\\\n",
        "(\\q)\n",
        "http:/\\q\n",
        "a! b\n",
        "a? b\n",
        "a* b\n",
        "a\\q b\n"
    };
    mdf_options opts;
    mdf *renderer;
    mdf_token token;
    mdf_sink sink;
    mdf_status st;
    capture cap;
    size_t i;
    size_t offset;
    size_t count;
    size_t length;
    size_t fragment;
    const char *expected;
    char *plain;
    int method;
    int path;
    int styled;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
        /* Whole and byte-fragmented source, feed and token input, in both
         * ANSI modes. Validate visible text and the exact real write trace. */
        for (method = 0; method < 12; method++) {
            path = method % 6;
            styled = method >= 6;
            mdf_options_init(&opts);
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            opts.boring = 1;
            fragment = method % 2 == 0 ? 4096 : 1;
            if (path < 2) {
                st = render_capture(MDF_FORMAT_ANSI, &opts, inputs[i], fragment, &cap);
            } else if (path < 4) {
                st = incremental_capture(&opts, inputs[i], fragment, &cap);
            } else {
                memset(&cap, 0, sizeof(cap));
                opts.write_trace.userdata = &cap;
                opts.write_trace.emit = capture_trace;
                sink.userdata = &cap;
                sink.write = capture_write;
                renderer = NULL;
                st = mdf_create(MDF_FORMAT_ANSI, &opts, &renderer);
                if (st == MDF_OK) st = renderer->set_sink(renderer, &sink);
                length = strlen(inputs[i]);
                memset(&token, 0, sizeof(token));
                token.type = MDF_TOKEN_TEXT;
                for (offset = 0; st == MDF_OK && offset < length; offset += count) {
                    count = length - offset;
                    if (count > fragment) count = fragment;
                    token.text = inputs[i] + offset;
                    token.len = count;
                    st = renderer->write_token(renderer, &token);
                }
                if (st == MDF_OK) st = renderer->finish(renderer);
                if (renderer != NULL) renderer->destroy(renderer);
            }
            expected = i == 8 && path >= 4 ? "# heading\n> quote\n---\n" : outputs[i];
            plain = cap.out == NULL ? NULL : strip_ansi(cap.out);
            if (st != MDF_OK || plain == NULL || strcmp(plain, expected) != 0)
                fprintf(stderr, "escape case=%lu method=%d output=%s\n", (unsigned long)i,
                        method, cap.out == NULL ? "(none)" : cap.out);
            fails += expect(st == MDF_OK && plain != NULL && strcmp(plain, expected) == 0,
                            "escaped Markdown renders literally across parser and token fragments");
            fails += expect_trace_matches_writes(&cap, "escaped text sink writes match traces");
            free(plain);
            capture_free(&cap);
        }
    }
    return fails;
}

static mdf_status literal_quote_capture(mdf_options *opts, const char *input, int method,
                                         size_t fragment, capture *cap)
{
    mdf *renderer;
    mdf_sink sink;
    mdf_token token;
    mdf_status st;
    char *escaped;
    const char *text;
    size_t length;
    size_t offset;
    size_t count;

    renderer = NULL;
    escaped = NULL;
    memset(cap, 0, sizeof(*cap));
    opts->write_trace.userdata = cap;
    opts->write_trace.emit = capture_trace;
    sink.userdata = cap;
    sink.write = capture_write;
    st = mdf_create(MDF_FORMAT_ANSI, opts, &renderer);
    if (st == MDF_OK) st = renderer->set_sink(renderer, &sink);
    if (st == MDF_OK && method == 0) st = renderer->escape_markdown(renderer, input, &escaped);
    memset(&token, 0, sizeof(token));
    token.type = MDF_TOKEN_BLOCKQUOTE_START;
    if (st == MDF_OK) st = renderer->write_token(renderer, &token);
    text = escaped == NULL ? input : escaped;
    length = strlen(text);
    for (offset = 0; st == MDF_OK && offset < length; offset += count) {
        count = length - offset;
        if (count > fragment) count = fragment;
        if (method == 1) st = renderer->write_literal(renderer, text + offset, count);
        else if (method == 2) st = mdf_write_literal(renderer, text + offset, count, &sink);
        else {
            token.type = method == 0 ? MDF_TOKEN_TEXT : MDF_TOKEN_LITERAL_TEXT;
            token.text = text + offset;
            token.len = count;
            st = renderer->write_token(renderer, &token);
        }
    }
    token.type = MDF_TOKEN_BLOCKQUOTE_END;
    token.text = NULL;
    token.len = 0;
    if (st == MDF_OK) st = renderer->write_token(renderer, &token);
    if (st == MDF_OK) st = renderer->finish(renderer);
    if (renderer != NULL) {
        if (escaped != NULL) renderer->string_free(renderer, escaped);
        renderer->destroy(renderer);
    }
    return st;
}

static int test_literal_escape_api_contract(void)
{
    static const char input[] = "**bold** _em_ `code` [x](url) &amp; <b> \302\265\347\225\214 \\";
    static const int widths[] = {12, 80};
    mdf_options opts;
    mdf *renderer;
    mdf_sink sink;
    mdf_token token;
    capture baseline;
    capture cap;
    mdf_status st;
    char *escaped;
    size_t before;
    size_t w;
    int mode;
    int method;
    int margin;
    int fails;

    fails = 0;
    for (mode = 0; mode < 2; mode++) {
        for (w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
            for (margin = 0; margin < 2; margin++) {
                mdf_options_init(&opts);
                opts.ansi_mode = mode == 0 ? MDF_ANSI_OFF : MDF_ANSI_ON;
                opts.theme_name = mode == 0 ? "default" : "one-dark";
                opts.width = widths[w];
                opts.margin_left = margin * 2;
                opts.margin_right = margin * 2;
                st = literal_quote_capture(&opts, input, 0, 4096, &baseline);
                fails += expect(st == MDF_OK, "escaped Markdown quote baseline renders");
                fails += expect_trace_matches_writes(&baseline, "escaped quote sink writes match traces");
                for (method = 1; method <= 3; method++) {
                    st = literal_quote_capture(&opts, input, method, 1, &cap);
                    fails += expect(st == MDF_OK && cap.out != NULL && baseline.out != NULL &&
                                    strcmp(cap.out, baseline.out) == 0,
                                    "literal methods preserve quote layout, themes, Unicode and punctuation");
                    fails += expect_trace_matches_writes(&cap, "literal quote writes match traces");
                    fails += expect_capture_writes_equal(&cap, &baseline,
                                                         "literal and escaped word decisions have identical writes");
                    capture_free(&cap);
                }
                capture_free(&baseline);
            }
        }
    }
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    renderer = NULL;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &renderer);
    if (st != MDF_OK) return fails + 1;
    fails += expect(renderer->set_sink(renderer, &sink) == MDF_OK, "literal fixture binds its sink");
    fails += expect(renderer->write_literal(renderer, "**bo", 4) == MDF_OK && cap.write_count == 0,
                    "literal fragments retain an undecided word");
    before = cap.write_count;
    escaped = NULL;
    fails += expect(renderer->escape_markdown(renderer, "**bold**", &escaped) == MDF_OK &&
                    escaped != NULL && strcmp(escaped, "\\*\\*bold\\*\\*") == 0,
                    "escape helper escapes each Markdown delimiter");
    fails += expect(cap.write_count == before, "escape helper does not emit or flush pending text");
    renderer->string_free(renderer, escaped);
    fails += expect(renderer->write_literal(renderer, NULL, 0) == MDF_OK && cap.write_count == before,
                    "empty literal writes are no-ops");
    fails += expect(renderer->write_literal(renderer, NULL, 1) == MDF_ERROR_INVALID &&
                    cap.write_count == before, "missing literal bytes fail before emission");
    fails += expect(renderer->write_literal(renderer, "ld** tail", 9) == MDF_OK &&
                    cap.out != NULL && strcmp(cap.out, "**bold**") == 0,
                    "literal output emits a decided word and retains the next tail");
    fails += expect(renderer->finish(renderer) == MDF_OK,
                    "literal finish emits the pending word through normal EOF layout");
    fails += expect_output_equals(&cap, "**bold** tail\n", "literal output retains syntax characters");
    fails += expect_trace_matches_writes(&cap, "literal progressive decisions match sink writes");
    capture_free(&cap);
    memset(&cap, 0, sizeof(cap));
    memset(&token, 0, sizeof(token));
    token.type = MDF_TOKEN_TEXT;
    token.text = "`pending";
    token.len = 8;
    fails += expect(renderer->write_token(renderer, &token) == MDF_OK, "literal guard fixture opens inline syntax");
    before = cap.write_count;
    fails += expect(renderer->write_literal(renderer, "x", 1) == MDF_ERROR_INVALID &&
                    cap.write_count == before, "literal mode cannot force an unresolved Markdown decision");
    fails += expect(renderer->reset(renderer) == MDF_OK &&
                    renderer->write_literal(renderer, "next ", 5) == MDF_OK && renderer->finish(renderer) == MDF_OK,
                    "literal input works after reset");
    renderer->destroy(renderer);
    capture_free(&cap);
    return fails;
}

static int test_task_item_fences(void)
{
    static const char *const inputs[] = {
        "- [x] ```text\n      **literal**\n      ```\n\n---\n# Next\n",
        "- [ ] ~~~text\n      **literal**\n      ~~~\n\n---\n# Next\n",
        "-  [x] ```text\n       **literal**\n       ```\n\n---\n# Next\n",
        "> - [x] ```text\n>       **literal**\n>       ```\n\n---\n# Next\n"
    };
    mdf_options opts;
    capture cap;
    size_t i;
    size_t chunk;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.width = 80;
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    fails += check_line_boundary(&opts, "- [x] ```c\n      one\n      two\n      ```\n", "- [x] one\n      two\n");
    fails += check_line_boundary(&opts, "-  [x] ```c\n       one\n       two\n       ```\n", "- [x] one\n      two\n");
    fails += check_line_boundary(&opts, "-  [x] ```inline``` next\n", "- [x] inline next\n");
    fails += check_line_boundary(&opts, "- [x] ```mdf-bar-chart\n      ```\n", "- [x] chart: no data\n");
    for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
        for (chunk = 1; chunk <= 64; chunk *= 64) {
            fails += expect(render_capture(MDF_FORMAT_HTML_DECK, &opts, inputs[i], chunk, &cap) == MDF_OK,
                            "a task fence renders through either source chunk size");
            fails += expect_contains(cap.out, "**literal**", "task fence keeps Markdown inside code literal");
            fails += expect_contains(cap.out, "data-slide=\"2\"", "task fence closes before the next slide");
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_inline_context_across_writes(void)
{
    static const struct {
        const char *input;
        const char *html;
        const char *ansi;
    } cases[] = {
        {"Go https://foo.com/?x=one&y=_two/a*b*c _next_\n", "https://foo.com/?x=one&amp;y=_two/a*b*c", NULL},
        {"Go:https://x/a*b*c\n", ">Go:https://x/a*b*c</span>", NULL},
        {"**Go:https://x/a*b*c** end\n", "font-weight:700;\">Go:https://x/a*b*c</span>", "Go:https://x/a*b*c end\n"},
        {"a**__ab cd__**\n", "cd_</span>", "a_ab cd_\n"},
        {"a**__[ab](x)__**\n", "</a><span style=\"color:rgb(205,0,205);font-weight:700;font-style:italic;\">_</span>",
         "a_ab (x)_\n"},
        {"a\\*b-__**ab cd**__\n", "font-weight:700;\">*</span>", "a*b-*ab cd*\n"},
        {"Answer:*2*3=6* next\n", "font-style:italic;\">2*3=6</span>", "Answer:2*3=6 next\n"},
        {"**_Use pre*fix* here_** end\n", "font-weight:700;\">fix</span>"
         "<span style=\"color:rgb(205,0,205);font-weight:700;font-style:italic;\"> here</span>", "Use prefix here end\n"},
        {"**outer _Use pre*fix* here_ more** end\n", "font-weight:700;\">fix</span>"
         "<span style=\"color:rgb(205,0,205);font-weight:700;font-style:italic;\"> here</span>",
         "outer Use prefix here more end\n"},
        {"“**_[hi](x)_**”\n", "</a><span style=\"color:rgb(220,220,220);\">”</span>", "“hi (x)”\n"},
        {"“**_`hi`_**”\n", ">hi</span><span style=\"color:rgb(220,220,220);\">”</span>", "“hi”\n"},
        {"x **_[hi](x)_** tail\n", "</a><span style=\"color:rgb(220,220,220);\"> tail</span>", "x hi (x) tail\n"},
        {"“**_<https://x>_**”\n", "</a><span style=\"color:rgb(220,220,220);\">”</span>", "“https://x”\n"},
        {"“**_[hi]_**”\n", "font-style:italic;\">[hi]</span><span style=\"color:rgb(220,220,220);\">”</span>", "“[hi]”\n"},
        {"“**_<hi>_**”\n", "font-style:italic;\">&lt;hi&gt;</span><span style=\"color:rgb(220,220,220);\">”</span>", "“<hi>”\n"}
    };
    mdf_options opts;
    capture cap;
    size_t i;
    size_t chunk;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (cases[i].ansi) fails += check_line_boundary(&opts, cases[i].input, cases[i].ansi);
        for (chunk = 1; chunk <= 64; chunk *= 64) {
            fails += expect(render_capture(MDF_FORMAT_HTML, &opts, cases[i].input, chunk, &cap) == MDF_OK,
                            "inline context renders through either source chunk size");
            fails += expect_contains(cap.out, cases[i].html, cases[i].input);
            if (!i) fails += expect_contains(cap.out, "font-style:italic;\">next</span>", "HTML source styles text after address");
            capture_free(&cap);
            fails += expect(incremental_capture_format(MDF_FORMAT_HTML, &opts, cases[i].input, chunk, &cap) == MDF_OK,
                            "inline context renders through either feed chunk size");
            fails += expect_contains(cap.out, cases[i].html, cases[i].input);
            if (!i) fails += expect_contains(cap.out, "font-style:italic;\">next</span>", "HTML feed styles text after address");
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_plain_intraword_underscore_contract(void)
{
    static const char *const inputs[] = {
        "$I_{k,j}(F)$ tail\n", "foo_bar_baz tail\n", "foo__bar__baz tail\n",
        "abc____def tail\n", "end_ next__\n", "end_ _next_ __bold__\n",
        "\\__foo_\n"
    };
    static const char *const expected[] = {
        "$I_{k,j}(F)$ tail\n", "foo_bar_baz tail\n", "foo__bar__baz tail\n",
        "abc____def tail\n", "end_ next__\n", "end_ next bold\n", "_foo\n"
    };
    mdf_options opts;
    mdf *renderer;
    mdf_sink sink;
    mdf_token token;
    capture whole;
    capture current;
    mdf_status st;
    char *visible;
    size_t i;
    size_t offset;
    size_t length;
    size_t count;
    size_t chunk;
    int format;
    int styled;
    int method;
    int fails;

    fails = 0;
    for (format = MDF_FORMAT_ANSI; format <= MDF_FORMAT_HTML; format++) {
        for (styled = 0; styled < 2; styled++) {
            mdf_options_init(&opts);
            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
            opts.width = 80;
            opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
            for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
                st = render_capture((mdf_format)format, &opts, inputs[i], 4096, &whole);
                fails += expect(st == MDF_OK && whole.out != NULL, "intraword underscores render successfully");
                for (method = 0; method < 8; method++) {
                    chunk = method % 2 ? 1u : 4096u;
                    if (method < 2) {
                        st = render_capture((mdf_format)format, &opts, inputs[i], chunk, &current);
                    } else if (method < 4) {
                        st = incremental_capture_format((mdf_format)format, &opts, inputs[i], chunk, &current);
                    } else {
                        memset(&current, 0, sizeof(current));
                        opts.write_trace.userdata = &current;
                        opts.write_trace.emit = capture_trace;
                        sink.userdata = &current;
                        sink.write = capture_write;
                        renderer = NULL;
                        st = mdf_create((mdf_format)format, &opts, &renderer);
                        if (st == MDF_OK) st = renderer->set_sink(renderer, &sink);
                        if (st == MDF_OK) st = renderer->set_word_buffer(renderer, 7, 0);
                        length = strlen(inputs[i]) - 1;
                        memset(&token, 0, sizeof(token));
                        token.type = MDF_TOKEN_TEXT;
                        for (offset = 0; st == MDF_OK && offset < length; offset += count) {
                            count = length - offset;
                            if (count > chunk) count = chunk;
                            token.text = inputs[i] + offset;
                            token.len = count;
                            st = renderer->write_token(renderer, &token);
                        }
                        token.type = MDF_TOKEN_NEWLINE;
                        token.text = NULL;
                        token.len = 0;
                        if (st == MDF_OK && method < 6) st = renderer->write_token(renderer, &token);
                        if (st == MDF_OK) st = renderer->finish(renderer);
                        if (renderer != NULL) renderer->destroy(renderer);
                    }
                    fails += expect(st == MDF_OK && current.out != NULL, "underscore source/feed/token input succeeds");
                    if (format == MDF_FORMAT_ANSI) {
                        visible = current.out == NULL ? NULL : strip_ansi(current.out);
                        if (visible == NULL || strcmp(visible, expected[i]) != 0)
                            fprintf(stderr, "underscore case=%lu method=%d styled=%d got=%s\n",
                                    (unsigned long)i, method, styled, visible == NULL ? "(none)" : visible);
                        fails += expect(visible != NULL && strcmp(visible, expected[i]) == 0,
                                        "plain intraword underscore runs remain literal without disabling emphasis or escapes");
                        free(visible);
                        fails += expect_trace_matches_writes(&current, "intraword underscore sink writes match traces");
                        if (method < 4)
                            fails += expect_capture_writes_equal(&current, &whole, "underscore chunks retain exact decision emissions");
                    } else if (i < 5) {
                        fails += expect(whole.out != NULL && current.out != NULL && strcmp(current.out, whole.out) == 0,
                                        "HTML intraword underscore bytes survive source/feed/token fragments");
                        fails += expect(current.out != NULL && strstr(current.out, i == 0 ? "$I_{k,j}(F)$" :
                            i == 1 ? "foo_bar_baz" : i == 2 ? "foo__bar__baz" : i == 3 ? "abc____def" : "end_") != NULL,
                                        "HTML preserves literal underscore content");
                    }
                    capture_free(&current);
                }
                capture_free(&whole);
            }
        }
    }
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    memset(&current, 0, sizeof(current));
    opts.write_trace.userdata = &current;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &current;
    sink.write = capture_write;
    renderer = NULL;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &renderer);
    memset(&token, 0, sizeof(token));
    token.type = MDF_TOKEN_TEXT;
    token.text = "discard_";
    token.len = 8;
    if (st == MDF_OK) st = renderer->set_sink(renderer, &sink);
    if (st == MDF_OK) st = renderer->write_token(renderer, &token);
    if (st == MDF_OK) st = renderer->reset(renderer);
    token.text = "_next_";
    token.len = 6;
    if (st == MDF_OK) st = renderer->write_token(renderer, &token);
    if (st == MDF_OK) st = renderer->finish(renderer);
    if (st != MDF_OK || current.out == NULL || strcmp(current.out, "next\n") != 0)
        fprintf(stderr, "underscore reset status=%d output=%s\n", (int)st, current.out == NULL ? "(none)" : current.out);
    fails += expect(st == MDF_OK && current.out != NULL && strcmp(current.out, "next\n") == 0,
                    "reset discards literal underscore-run state before a new emphasis span");
    fails += expect_trace_matches_writes(&current, "reset underscore trace matches real writes");
    if (renderer != NULL) renderer->destroy(renderer);
    capture_free(&current);
    return fails;
}

static int test_literal_nbsp_stream_contract(void)
{
    static const int widths[] = {4, 80};
    static const char *const inputs[] = {
        "xx a\302\240b zz\n", "xx **a\302\240b** zz\n", "xx a b zz\n"
    };
    static const char *const narrow[] = {
        "xx\na\302\240b\nzz\n", "xx\na\302\240b\nzz\n", "xx a\nb zz\n"
    };
    static const char *const wide[] = {
        "xx a\302\240b zz\n", "xx a\302\240b zz\n", "xx a b zz\n"
    };
    mdf_options opts;
    capture whole;
    capture split;
    capture fed;
    mdf_status st;
    char *visible;
    size_t i;
    size_t j;
    size_t joined;
    size_t w;
    int mode;
    int width;
    int format;
    int fails;

    fails = 0;
    for (format = MDF_FORMAT_ANSI; format <= MDF_FORMAT_HTML; format++) {
        for (mode = 0; mode < 4; mode++) {
            for (w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
                width = widths[w];
                mdf_options_init(&opts);
                opts.width = width;
                opts.boring = mode % 2;
                opts.ansi_mode = mode < 2 ? MDF_ANSI_ON : MDF_ANSI_OFF;
                opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
                for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
                    st = render_capture((mdf_format)format, &opts, inputs[i], 4096, &whole);
                    fails += expect(st == MDF_OK && whole.out != NULL, "NBSP whole-source render succeeds");
                    st = render_capture((mdf_format)format, &opts, inputs[i], 1, &split);
                    fails += expect(st == MDF_OK && split.out != NULL, "NBSP source render splits UTF-8 bytes safely");
                    st = incremental_capture_format((mdf_format)format, &opts, inputs[i], 1, &fed);
                    fails += expect(st == MDF_OK && fed.out != NULL, "NBSP incremental render splits UTF-8 bytes safely");
                    fails += expect(whole.out != NULL && split.out != NULL && fed.out != NULL &&
                                    strcmp(whole.out, split.out) == 0 && strcmp(whole.out, fed.out) == 0,
                                    "NBSP source and incremental fragments preserve exact output bytes");
                    if (format == MDF_FORMAT_ANSI) {
                        visible = whole.out == NULL ? NULL : strip_ansi(whole.out);
                        fails += expect(visible != NULL && strcmp(visible, width == 4 ? narrow[i] : wide[i]) == 0,
                                        "NBSP keeps fitting words together; ordinary spaces remain wrap boundaries");
                        free(visible);
                        fails += expect_trace_matches_writes(&whole, "NBSP whole-source sink writes match traces");
                        fails += expect_trace_matches_writes(&split, "NBSP fragmented sink writes match traces");
                        fails += expect_trace_matches_writes(&fed, "NBSP incremental sink writes match traces");
                        fails += expect_capture_writes_equal(&split, &whole, "NBSP source chunks preserve decision emissions");
                        fails += expect_capture_writes_equal(&fed, &whole, "NBSP feeds preserve decision emissions");
                        joined = 0;
                        for (j = 0; j < whole.write_count; j++)
                            if (strstr(whole.writes[j].data, "a\302\240b") != NULL) joined++;
                        fails += expect(joined == (i < 2 ? 1u : 0u), "NBSP-connected word uses one decided emission");
                    } else {
                        fails += expect(whole.out != NULL &&
                                        ((i < 2 && strstr(whole.out, "a\302\240b") != NULL) ||
                                         (i == 2 && strstr(whole.out, "a b") != NULL && strstr(whole.out, "\302\240") == NULL)),
                                        "HTML retains NBSP for browser layout without replacing ordinary spaces");
                    }
                    capture_free(&whole);
                    capture_free(&split);
                    capture_free(&fed);
                }
            }
        }
    }
    return fails;
}

static int test_inline_code_ellipsis_width(void)
{
    static const char *const code[] = {"ab…", "ab界…", "ab界…", "ab界界…", "ab界界界"};
    const char *input = "**a `ab界界界`**。 end";
    mdf_options opts;
    int styled;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.margin_left = 1;
    opts.margin_right = 1;
    for (styled = 0; styled <= 1; styled++) {
        opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
        /* All three code spans occupy exactly four columns. */
        for (opts.width = 8; opts.width <= 10; opts.width++) {
            if (check_line_boundary(&opts, "*AA `界界`*", opts.width < 9 ? " AA\n 界界\n" : " AA 界界\n") ||
                check_line_boundary(&opts, "*AA `abcd`*", opts.width < 9 ? " AA\n abcd\n" : " AA abcd\n") ||
                check_line_boundary(&opts, "*AA `éabc`*", opts.width < 9 ? " AA\n éabc\n" : " AA éabc\n")) return 1;
        }
        for (opts.width = 6; opts.width <= 10; opts.width++) {
            capture whole;
            capture fed;
            char expected[64];
            char *visible;

            sprintf(expected, " a\n %s\n 。%send\n", code[opts.width - 6], opts.width < 8 ? "\n " : " ");
            fails += expect(render_capture(MDF_FORMAT_ANSI, &opts, input, 4096, &whole) == MDF_OK, input);
            fails += expect(incremental_capture(&opts, input, 1, &fed) == MDF_OK, input);
            visible = whole.out ? strip_ansi(whole.out) : NULL;
            fails += expect(visible && !strcmp(visible, expected), expected);
            free(visible);
            fails += expect_capture_writes_equal(&fed, &whole, input);
            fails += expect_trace_matches_writes(&whole, input);
            fails += expect_trace_matches_writes(&fed, input);
            capture_free(&whole);
            capture_free(&fed);
        }
    }
    return fails;
}

static int test_unicode_width_stream_contract(void)
{
    static const char *const inputs[] = {
        "abc d\n", "aµb c\n", "a˿b c\n", "àbc d\n",
        "aͯbc d\n", "aͰb c\n", "a界 b\n"
    };
    static const char *const outputs[] = {
        "abc\nd\n", "aµb\nc\n", "a˿b\nc\n", "àbc\nd\n",
        "aͯbc\nd\n", "aͰb\nc\n", "a界\nb\n"
    };
    mdf_options opts;
    capture whole;
    capture split;
    mdf_status st;
    size_t i;
    int mode;
    int fails;

    fails = 0;
    for (mode = 0; mode < 2; mode++) {
        mdf_options_init(&opts);
        opts.width = 3;
        opts.boring = 1;
        opts.ansi_mode = mode == 0 ? MDF_ANSI_ON : MDF_ANSI_OFF;
        for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
            st = render_capture(MDF_FORMAT_ANSI, &opts, inputs[i], 4096, &whole);
            fails += expect(st == MDF_OK && whole.out != NULL && strcmp(whole.out, outputs[i]) == 0,
                            "ASCII, Latin, combining-boundary and wide glyphs wrap by display width");
            fails += expect_trace_matches_writes(&whole, "Unicode width sink writes match traces");
            st = render_capture(MDF_FORMAT_ANSI, &opts, inputs[i], 1, &split);
            fails += expect(st == MDF_OK && split.out != NULL && strcmp(split.out, outputs[i]) == 0,
                            "fragmented Unicode width preserves visible output");
            fails += expect_trace_matches_writes(&split, "fragmented Unicode width sink writes match traces");
            fails += expect_capture_writes_equal(&split, &whole, "Unicode width preserves each decision across chunks");
            capture_free(&whole);
            capture_free(&split);
        }
    }
    return fails;
}

static int test_escape_allocator_contract(void)
{
    static const char punctuation[] = "!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~";
    failing_allocator allocator;
    mdf_options opts;
    mdf *r;
    char *escaped;
    char *rendered;
    size_t live;
    size_t i;
    mdf_status st;
    int fails;

    fails = 0;
    memset(&allocator, 0, sizeof(allocator));
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.allocator.userdata = &allocator;
    opts.allocator.alloc = failing_alloc;
    opts.allocator.free = failing_free;
    r = NULL;
    st = mdf_create(MDF_FORMAT_ANSI, &opts, &r);
    if (st != MDF_OK) return 1;
    live = allocator.live;
    allocator.fail_at = allocator.calls + 1;
    escaped = (char *)1;
    fails += expect(mdf_escape_markdown(r, punctuation, &escaped) == MDF_ERROR_NOMEM &&
                    escaped == NULL && allocator.live == live,
                    "escape result allocation failure clears output and preserves caller ownership");
    allocator.fail_at = 0;
    rendered = NULL;
    st = r->escape_markdown(r, punctuation, &escaped);
    fails += expect(st == MDF_OK && strlen(escaped) == 2 * strlen(punctuation),
                    "escape helper handles every ASCII punctuation character");
    if (st == MDF_OK) {
        for (i = 0; i < strlen(punctuation); i++)
            fails += expect(escaped[2 * i] == '\\' && escaped[2 * i + 1] == punctuation[i],
                            "escape helper retains each punctuation byte after its escape");
        st = r->render_cstr(r, escaped, &rendered);
        fails += expect(st == MDF_OK && strncmp(rendered, punctuation, strlen(punctuation)) == 0 &&
                        strcmp(rendered + strlen(punctuation), "\n") == 0,
                        "escaped ASCII punctuation renders as its original ordinary text");
    }
    r->string_free(r, escaped);
    r->string_free(r, rendered);
    r->destroy(r);
    fails += expect(allocator.live == 0, "escape results use the configured string allocator and release cleanly");
    return fails;
}

static int test_literal_html_contract(void)
{
    static const char text[] = "**bold** <b> &amp; `code` [x](https://example.com)";
    mdf_options opts;
    mdf *r;
    mdf_sink sink;
    capture cap;
    char *escaped;
    char *html;
    mdf_status st;
    size_t i;
    int fails;

    fails = 0;
    memset(&cap, 0, sizeof(cap));
    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    sink.userdata = &cap;
    sink.write = capture_write;
    r = NULL;
    escaped = NULL;
    html = NULL;
    st = mdf_create(MDF_FORMAT_HTML, &opts, &r);
    if (st == MDF_OK) st = mdf_set_html_title(r, "Literal");
    if (st == MDF_OK) st = r->set_sink(r, &sink);
    for (i = 0; st == MDF_OK && i < sizeof(text) - 1; i++) st = r->write_literal(r, text + i, 1);
    if (st == MDF_OK) st = r->finish(r);
    fails += expect(st == MDF_OK, "HTML supports fragmented literal input");
    fails += expect_contains(cap.out, "**bold**", "HTML retains literal emphasis markers");
    fails += expect_contains(cap.out, "&lt;b&gt;", "HTML encodes literal angle brackets");
    fails += expect_contains(cap.out, "&amp;amp;", "HTML does not interpret a literal entity");
    fails += expect_not_contains(cap.out, "href=\"https://example.com\"", "literal link syntax never becomes an HTML hyperlink");
    if (st == MDF_OK) st = r->escape_markdown(r, text, &escaped);
    if (st == MDF_OK) st = r->render_cstr(r, escaped, &html);
    fails += expect(st == MDF_OK && html != NULL, "escaped Markdown also renders in HTML");
    fails += expect_contains(html, "**bold**", "HTML source parsing honors escaped emphasis");
    fails += expect_contains(html, "&amp;amp;", "HTML source parsing honors an escaped entity marker");
    if (r != NULL) {
        r->string_free(r, escaped);
        r->string_free(r, html);
        r->destroy(r);
    }
    capture_free(&cap);
    return fails;
}

static int test_emphasis_escape_newline_contract(void)
{
    static const char *const delimiters[] = {"*", "**", "***"};
    static const char *const tails[] = {"world", "*world", "_world", "\\world"};
    mdf_options opts;
    mdf *r;
    mdf_sink sink;
    mdf_token token;
    mdf_status st;
    capture cap;
    capture reference;
    char text[128];
    size_t d;
    size_t t;
    size_t offset;
    size_t length;
    size_t count;
    int mode;
    int method;
    int part;
    int fails;

    fails = 0;
    for (mode = 0; mode < 3; mode++) {
        for (d = 0; d < sizeof(delimiters) / sizeof(delimiters[0]); d++) {
            for (t = 0; t < sizeof(tails) / sizeof(tails[0]); t++) {
                memset(&reference, 0, sizeof(reference));
                for (method = 0; method < 3; method++) {
                    memset(&cap, 0, sizeof(cap));
                    mdf_options_init(&opts);
                    opts.ansi_mode = mode == 0 ? MDF_ANSI_OFF : MDF_ANSI_ON;
                    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
                    if (mode < 2) {
                        opts.write_trace.userdata = &cap;
                        opts.write_trace.emit = capture_trace;
                    }
                    sink.userdata = &cap;
                    sink.write = capture_write;
                    r = NULL;
                    st = mdf_create(mode == 2 ? MDF_FORMAT_HTML : MDF_FORMAT_ANSI, &opts, &r);
                    if (st == MDF_OK && mode == 2) st = mdf_set_html_title(r, "Escapes");
                    if (st == MDF_OK) st = r->set_sink(r, &sink);
                    memset(&token, 0, sizeof(token));
                    for (part = 0; st == MDF_OK && part < (method == 0 ? 1 : 2); part++) {
                        if (method == 0)
                            sprintf(text, "%shello\\\\ %s%s", delimiters[d], tails[t], delimiters[d]);
                        else if (part == 0) sprintf(text, "%shello\\", delimiters[d]);
                        else sprintf(text, "%s%s", tails[t], delimiters[d]);
                        length = strlen(text);
                        token.type = MDF_TOKEN_TEXT;
                        for (offset = 0; st == MDF_OK && offset < length; offset += count) {
                            count = method == 2 ? 1 : length;
                            token.text = text + offset;
                            token.len = count;
                            st = r->write_token(r, &token);
                        }
                        if (st == MDF_OK && method != 0 && part == 0) {
                            token.type = MDF_TOKEN_NEWLINE;
                            token.text = NULL;
                            token.len = 0;
                            st = r->write_token(r, &token);
                        }
                    }
                    if (st == MDF_OK) st = r->finish(r);
                    fails += expect(st == MDF_OK && cap.out != NULL, "emphasis newline rendering succeeds");
                    if (mode < 2)
                        fails += expect_trace_matches_writes(&cap, "emphasis newline sink writes match traces");
                    if (mode == 0 && d == 0 && t == 0)
                        fails += expect(cap.out != NULL && strcmp(cap.out, "hello\\ world\n") == 0,
                                        "the retained backslash precedes the newline's space");
                    if (method == 0) reference = cap;
                    else {
                        if (cap.out == NULL || reference.out == NULL || strcmp(cap.out, reference.out) != 0)
                            fprintf(stderr, "emphasis newline mismatch mode=%d delimiter=%lu tail=%lu method=%d\n",
                                    mode, (unsigned long)d, (unsigned long)t, method);
                        fails += expect(cap.out != NULL && reference.out != NULL &&
                                        strcmp(cap.out, reference.out) == 0,
                                        "a NEWLINE token resolves escapes while retaining emphasis and punctuation semantics");
                        capture_free(&cap);
                    }
                    if (r != NULL) r->destroy(r);
                }
                capture_free(&reference);
            }
        }
    }
    return fails;
}

static int test_rejected_emphasis_syntax(void)
{
    static const struct {
        const char *prefix;
        const char *rest;
        const char *writes[6];
        size_t before_space;
        size_t count;
    } cases[] = {
        {":**[foo]é", "tail**", {":", "[foo]é", " ", "tail", "\n"}, 1, 5},
        {":**[foo]bar", "tail**", {":", "[foo]bar", " ", "tail", "\n"}, 1, 5},
        {"**[foo]", "tail**", {"[foo]", " ", "tail", "\n"}, 0, 4},
        {"**<foo", "tail**", {"<foo", " ", "tail", "\n"}, 0, 4},
        {"**_", "tail**", {"_", " ", "tail", "\n"}, 0, 4},
        {"**a_", "tail**", {"a_", " ", "tail", "\n"}, 0, 4},
        {"**Use _**", "here", {"Use", " ", "_", " ", "here", "\n"}, 1, 6},
        {"__Use *__", "here", {"Use", " ", "*", " ", "here", "\n"}, 1, 6},
        {"*hello world*-test*", "tail", {"hello", " ", "world-test*", " ", "tail", "\n"}, 1, 6},
        {"*hello world**", "tail", {"hello", " ", "world", " ", "tail", "\n"}, 1, 6}
    };
    mdf_options opts;
    mdf_sink sink;
    capture cap;
    mdf *inst;
    size_t i;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_OFF;
    opts.write_trace.userdata = &cap;
    opts.write_trace.emit = capture_trace;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&cap, 0, sizeof(cap));
        if (mdf_create(MDF_FORMAT_ANSI, &opts, &inst) != MDF_OK) return fails + 1;
        fails += feed_bytewise(inst, &sink, &cap, cases[i].prefix);
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].before_space, cases[i].prefix);
        fails += feed_checked_byte(inst, &sink, &cap, " ");
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count - 3, cases[i].prefix);
        fails += expect_trace_matches_writes(&cap, "rejected syntax emits at the first space");
        fails += feed_bytewise(inst, &sink, &cap, cases[i].rest);
        fails += expect(mdf_finish_document(inst, &sink) == MDF_OK, "finish enclosing emphasis");
        fails += expect_write_sequence(&cap, cases[i].writes, cases[i].count, cases[i].prefix);
        fails += expect_trace_matches_writes(&cap, "rejected syntax preserves the next decision");
        inst->destroy(inst);
        capture_free(&cap);
    }
    return fails;
}

static int test_inline_token_splits(void)
{
    static const struct {
        const char *input;
        const char *output;
    } cases[] = {
        {"**look _(*\"word\"*) this_ bar** end", "look (\"word\") this bar end\n"},
        {"**look _(*`word`*) this_ bar** end", "look (word) this bar end\n"},
        {"__look *(_“word”_) this* bar__ end", "look (“word”) this bar end\n"},
        {"**look _(*$10*) this_ bar** end", "look ($10) this bar end\n"},
        {"**Use the ` character** then continue", "Use the ` character then continue\n"},
        {"**Use ``a```b`` here**", "Use a```b here\n"},
        {"*Use `a``b` here*", "Use a``b here\n"},
        {"``a```b``", "a```b\n"},
        {"See ``a```", "See ``a```\n"},
        {"*Use ``incomplete` ticks* end", "Use ``incomplete` ticks end\n"},
        {"*a ``b* foo(`test", "a ``b foo(`test\n"},
        {"*a ``b* https://x/[a`bc`]d foo", "a ``b https://x/[a`bc`]d foo\n"},
        {"At ____Aland____ next", "At Aland next\n"},
        {"At ____Åland____ next", "At Åland next\n"},
        {"At ____世界____ next", "At 世界 next\n"},
        {"At ____🎉____ next", "At 🎉 next\n"},
        {"At ****Åland**** next", "At Åland next\n"},
        {"At _____Åland_____ next", "At Åland next\n"},
        {"foo**_bar_**baz", "foobarbaz\n"},
        {"“**_abc_ end**” tail", "“abc end” tail\n"},
        {"\"**_abc_ end**\" tail", "\"abc end\" tail\n"},
        {"«__*abc* end__» tail", "«abc end» tail\n"},
        {"foo**_abc_ end** tail", "fooabc end tail\n"},
        {"“**_snake_case_! end**” tail", "“snake_case! end” tail\n"},
        {"“**_abc more_ end**” tail", "“abc more end” tail\n"},
        {"“**_abc_ end**” tail", "“abc end” tail\n"},
        {"“**_abc_” end** rest", "“abc” end rest\n"},
        {"foo**_β_**baz", "fooβbaz\n"},
        {"foo**_snake_case_**baz", "foosnake_casebaz\n"},
        {"**_A_**&[B](url)", "A&B (url)\n"},
        {"A&am[B](url)", "A&amB (url)\n"},
        {"A&*B* and C&`D`", "A&B and C&D\n"},
        {"A&amp;[B](url)", "A&B (url)\n"},
        {"*a ``b* AT&T`test", "a ``b AT&T`test\n"},
        {"*a ``b* AT&T`", "a ``b AT&T`\n"},
        {"*a ``b* a\\`*bold*", "a ``b a`bold\n"},
        {"*a ```b* a\\``", "a ```b a``\n"},
        {"*one __two _café_π_ now__ then*", "one two café_π now then\n"},
        {"*one __two _café_x_ now__ then* done", "one two café_x now then done\n"},
        {"*one __two _café_名_ now__ then* done", "one two café_名 now then done\n"},
        {"*one __two _café_🎉 now__ then* done", "one two café🎉 now then done\n"},
        {"*one __two _café_” now__ then* done", "one two café” now then done\n"},
        {"**two _café_π_ now** then", "two café_π now then\n"},
        {"_Price (_$10_) today_ end", "Price ($10) today end\n"},
        {"_Price （_€10_） today_ end", "Price （€10） today end\n"},
        {"_Price “_£10_” today_ end", "Price “£10” today end\n"},
        {"_Price:_€10.00 now", "Price:€10.00 now\n"},
        {"_See (_<https://a.com>_) here_ end", "See (https://a.com) here end\n"},
        {"*See https://example.com*\\* plain", "See https://example.com* plain\n"},
        {"**See https://example.com**\\_ plain", "See https://example.com_ plain\n"},
        {"_2*3_*ok* end", "2*3ok end\n"},
        {"*Note—**use \"*this*\" option**. End*", "Note—use \"this\" option. End\n"},
        {"*Note—**use '*this*' option**. End*", "Note—use 'this' option. End\n"},
        {"*Note—**use “*this*” option**. End*", "Note—use “this” option. End\n"},
        {"*Cost:**2*2** end*", "Cost:2*2 end\n"},
        {"__outer ***inner** rest* end__", "outer inner rest end\n"},
        {"__outer ***inner* rest** end__", "outer inner rest end\n"},
        {"*outer ***inner** rest* end*", "outer inner rest end\n"},
        {"_See **Status:*OK* today** here_", "See Status:OK today here\n"},
        {"“*See—**two words**!*” next", "“See—two words!” next\n"},
        {"\"*See—**two words**!*\" next", "\"See—two words!\" next\n"},
        {"「*See—**two words**!*」 next", "「See—two words!」 next\n"},
        {"Hello\302\240*see—**two** words* next", "Hello\302\240see—two words next\n"},
        {"Hello\342\200\257*see—**two** words* next", "Hello\342\200\257see—two words next\n"},
        {"*foo **\"quoted\"**, here* end", "foo \"quoted\", here end\n"},
        {"Try ***see \"**$10**\" today*** now", "Try see \"$10\" today now\n"},
        {"Try ***see '**$10**' today*** now", "Try see '$10' today now\n"},
        {"Try ***see “**$10**” today*** now", "Try see “$10” today now\n"},
        {"**\\_**abc tail", "_abc tail\n"},
        {"__\\*__abc tail", "*abc tail\n"},
        {"**\\_Note:**important**, please**", "_Note:important, please\n"},
        {"**\\_abc\\_** now", "_abc_ now\n"},
        {"**\\_abc def** now", "_abc def now\n"},
        {"**_abc def_** now", "abc def now\n"},
        {"_2*3_**ok** end", "2*3ok end\n"},
        {"_2*3_*界* end", "2*3界 end\n"},
        {"_foo *bar_* baz_ end", "foo bar_ baz end\n"},
        {"__See *foo_* now__ end", "See foo_ now end\n"},
        {"_foo__bar end_ x", "foo__bar end x\n"},
        {"_foo__β end_ x", "foo__β end x\n"},
        {"_foo__β_ end", "foo__β end\n"},
        {"*see _**\"wow\"**_ here* next", "see \"wow\" here next\n"},
        {"*see _**'wow'**_ here* next", "see 'wow' here next\n"},
        {"*see _**`code`**_ here* next", "see code here next\n"},
        {"*see _**$10**_ here* next", "see $10 here next\n"},
        {"*see _**“wow”**_ here* next", "see “wow” here next\n"},
        {"(**_hi_ foo**)", "(hi foo)\n"},
        {"(__*hi* foo__)", "(hi foo)\n"},
        {"_foo__β__baz_ next", "foo__β__baz next\n"},
        {"_foo__界__β_ end", "foo__界__β end\n"},
        {"_see foo__β__baz_ next", "see foo__β__baz next\n"},
        {"_word__界__ hi_ end", "word界 hi end\n"},
        {"__See *foo_β* now__ end", "See foo_β now end\n"},
        {"__See *β_中* now__ end", "See β_中 now end\n"},
        {"__foo_β__ now", "foo_β now\n"},
        {"__中_β__ now", "中_β now\n"},
        {"__foo_。__ now", "foo_。 now\n"},
        {"__foo_.txt__ end", "foo_.txt end\n"},
        {"__β_。txt__ end", "β_。txt end\n"},
        {"__β_.txt__ end", "β_.txt end\n"},
        {"__file foo_/bar__ end", "file foo_/bar end\n"},
        {"__file foo_!__ end", "file foo_! end\n"},
        {"__foo_`ab`__ end", "foo_ab end\n"},
        {"__foo_\302\240bar__ now", "foo_\302\240bar now\n"},
        {"__See _“hi”___ end", "See “hi” end\n"},
        {"**f**(_ name: Int) after", "f(_ name: Int) after\n"},
        {"**f**(_\302\240name) after", "f(_\302\240name) after\n"},
        {"**f**(_β_) after", "f(β) after\n"},
        {"*hello world*-test*", "hello world-test*\n"},
        {"*hello world*-test* next", "hello world-test* next\n"},
        {"*hello world*-test** next", "hello world-test** next\n"},
        {"*hello world**", "hello world\n"},
        {"*hello world** next", "hello world next\n"},
        {"See *https://host/path*\\. end", "See https://host/path. end\n"},
        {"See **https://host/path**\\! end", "See https://host/path! end\n"},
        {"See _https://host/path_\\) end", "See https://host/path) end\n"},
        {"See *https://host/path*\\\" end", "See https://host/path\" end\n"},
        {"See *https://host/a*\\.txt* end", "See https://host/a*.txt end\n"},
        {"**Use *open(* to start** here", "Use open( to start here\n"},
        {"**Use _open（_ to start** here", "Use open（ to start here\n"},
        {"*Use **open(** to start* here", "Use open( to start here\n"},
        {"*Use __open(__ to start* here", "Use open( to start here\n"},
        {"**Use *open(*\302\240to start** here", "Use open(\302\240to start here\n"},
        {"**Use *open(***bold*** now* more** end", "Use open(bold now more end\n"},
        {"See _first word__. Plain", "See first word_. Plain\n"},
        {"See *first word**! Plain", "See first word*! Plain\n"},
        {"See _first word__” Plain", "See first word_” Plain\n"},
        {"*one**[two](url)* next", "onetwo (url) next\n"},
        {"*first one**[two](url)* next", "first onetwo (url) next\n"},
        {"_first one__[two](url)_ next", "first onetwo (url) next\n"},
        {"a**_foo bar_** next", "afoo bar next\n"},
        {"a**_ab_** next", "aab next\n"},
        {"a**__ab__** next", "a_ab_ next\n"},
        {":**[foo]é**", ":[foo]é\n"},
        {":**[foo]bar**", ":[foo]bar\n"},
        {"**[foo]**", "[foo]\n"},
        {"**[foo] there**", "[foo] there\n"},
        {"**_ required**", "_ required\n"},
        {"__* required__", "* required\n"},
        {"**a_ required**", "a_ required\n"},
        {"**[foo bar]尾**", "[foo bar]尾\n"},
        {"**<foo é**", "<foo é\n"},
        {"**a__ required**", "a__ required\n"},
        {"**a_**(bcdef)", "a_(bcdef)\n"},
        {"[a\\:b](https://example.com)", "a:b (https://example.com)\n"},
        {"**[a\\:b](https://example.com)**", "a:b (https://example.com)\n"},
        {"[a\\!b\\?c](https://example.com)", "a!b?c (https://example.com)\n"},
        {"**[a\\!b\\?c](https://example.com)**", "a!b?c (https://example.com)\n"},
        {"[a\\q](https://example.com)", "a\\q (https://example.com)\n"},
        {"[a\\", "[a\\\n"},
        {"**[a\\", "[a\\\n"},
        {"[escaped \\*stars\\*](https://example.com)", "escaped \\*stars\\* (https://example.com)\n"},
        {"**[escaped \\*stars\\*](https://example.com)**", "escaped \\*stars\\* (https://example.com)\n"},
        {"[a\\]b](https://example.com)", "a]b (https://example.com)\n"},
        {"**[a\\]b](https://example.com)**", "a]b (https://example.com)\n"},
        {"[a\\\\b](https://example.com)", "a\\b (https://example.com)\n"},
        {"**Use _** here", "Use _ here\n"},
        {"__Use *__ here", "Use * here\n"},
        {"***Use _***", "Use _\n"},
        {"**Use __**. Next", "Use __. Next\n"},
        {"**Use _**” now", "Use _” now\n"},
        {"**Use _**“wow”**_ end** now", "Use “wow” end now\n"},
        {"**Use _**\302\240here", "Use _\302\240here\n"},
        {"*a **b _** c* end", "a b _ c end\n"},
        {"*foo _**[abc](url)**_ tail* next", "foo abc (url) tail next\n"},
        {"*see (**[link](url)**) now*.", "see (link (url)) now.\n"},
        {"*see [link](url) now*.", "see link (url) now.\n"},
        {"*see [link](url). now*.", "see link (url). now.\n"},
        {"*see [link](url)hi*.", "see link (url)hi.\n"},
        {"*see [link](url) now*)", "see link (url) now)\n"},
        {"**[call](url)**. Next", "call (url). Next\n"},
        {"**Use _**[docs](url) next", "Use _docs (url) next\n"},
        {"__Use *__[docs](url) next", "Use *docs (url) next\n"},
        {"*Use _*[docs](url) next", "Use _docs (url) next\n"},
        {"**Use _**[docs] next", "Use _[docs] next\n"},
        {"**Use _**[docs", "Use _[docs\n"},
        {"*a **b _**[docs](url) c* end", "a b _docs (url) c end\n"},
        {"*2 * 3 = 6* rest", "2 * 3 = 6 rest\n"},
        {"_a _ b_ rest", "a _ b rest\n"},
        {"*one two * three* rest", "one two * three rest\n"},
        {"*a **b\302\240***c*** d** e* f", "a b\302\240c d e f\n"},
        {"_a __b\342\200\257___界___ d__ e_ f", "a b\342\200\257界 d e f\n"},
        {"*a **2 *\302\2403** e* f", "a 2 *\302\2403 e f\n"},
        {"_a __2 _\343\200\2003__ e_ f", "a 2 _\343\200\2003 e f\n"},
        {"*a **2\302\240*\302\2403** e* f", "a 2\302\240*\302\2403 e f\n"},
        {"*a **2 * 3** e* f", "a 2 * 3 e f\n"},
        {"*a **b ***界*** d** e* f", "a b 界 d e f\n"},
        {"*a **2 **\342\200\2113** e* f", "a 2 **\342\200\2113 e f\n"},
        {"*a **b\302\240_** c* end", "a b\302\240_ c end\n"},
        {"*a **b\302\240_界_ c** d* end", "a b\302\240界 c d end\n"},
        {"*a **b\302\240***😀*** d** e* f", "a b\302\240😀 d e f\n"},
        {"*a **2\302\240* 3** e* f", "a 2\302\240* 3 e f\n"},
        {"***abc**(def)* rest", "abc(def) rest\n"},
        {"***abc*(def)** rest", "abc(def) rest\n"},
        {"***abc**（def）* rest", "abc（def） rest\n"},
        {"***abc**{def}* rest", "abc{def} rest\n"},
        {"***abc**[def]* rest", "abc[def] rest\n"},
        {"*Match [a-z]*.txt files* after", "Match [a-z]*.txt files after\n"},
        {"**Match [a-z]*.txt files** after", "Match [a-z]*.txt files after\n"},
        {"***Match [a-z]*.txt files*** after", "Match [a-z]*.txt files after\n"},
        {"**Match src/*.txt files** after", "Match src/*.txt files after\n"},
        {"***See [abc]*... more** end", "See [abc]... more end\n"},
        {"*See [abc]*. next", "See [abc]. next\n"},
        {"**See [abc]**. next", "See [abc]. next\n"},
        {"_Calculate __a[0]*2___ next", "Calculate a[0]*2 next\n"},
        {"_a[0]*2+b[1]*3_ next", "a[0]*2+b[1]*3 next\n"},
        {"_2*3+`x`_ next", "2*3+x next\n"},
        {"_2*3+[x](url)_ next", "2*3+x (url) next\n"},
        {"_2*3+<https://a>_ next", "2*3+https://a next\n"},
        {"*a[0]*2* next", "a[0]*2 next\n"},
        {"***a[0]*2*** next", "a[0]*2 next\n"},
        {"**a[0]*2** next", "a[0]*2 next\n"},
        {"**a[i]*2** next", "a[i]*2 next\n"},
        {"**(2)*3** next", "(2)*3 next\n"},
        {"**2*3** next", "2*3 next\n"},
        {"**a[0]** next", "a[0] next\n"},
        {"*a[0]* next", "a[0] next\n"},
        {"**a[0]*bold* tail** next", "a[0]bold tail next\n"},
        {"***See (note:**), then here* end", "See (note:), then here end\n"},
        {"***See (note:*), then here** end", "See (note:), then here end\n"},
        {"___See \\[note:__], then here_ end", "See [note:], then here end\n"},
        {"___See {note:__}, then here_ end", "See {note:}, then here end\n"},
        {"***Use:**#42** today*** end", "Use:#42 today end\n"},
        {"***Path:**./bin** next*** end", "Path:./bin next end\n"},
        {"***例（注：**）次* end", "例（注：）次 end\n"},
        {"***“Note:**” then here* end", "“Note:” then here end\n"},
        {"***Use:**(yes)** now*** end", "Use:(yes) now end\n"},
        {"***Use:**$10** now*** end", "Use:$10 now end\n"},
        {"***€10,**€20** or €30*** END", "€10,€20 or €30 END\n"},
        {"***$10/*$20* now*** end", "$10/$20 now end\n"},
        {"___A，__¥20__ now___ end", "A，¥20 now end\n"},
        {"***A;**🎉** now*** end", "A;🎉 now end\n"},
        {"***A!**” b* end", "A!” b end\n"},
        {"***A!**) b* end", "A!) b end\n"},
        {"***Price:*€10* today*** end", "Price:€10 today end\n"},
        {"***Path:**/tmp** today*** end", "Path:/tmp today end\n"},
        {"***Use:**\"yes\"** now*** end", "Use:\"yes\" now end\n"},
        {"***Use:**'yes'** now*** end", "Use:'yes' now end\n"},
        {"***see (**$10**) last*** end", "see ($10) last end\n"},
        {"***see (*$10*) last*** end", "see ($10) last end\n"},
        {"***see （**$10**） last*** end", "see （$10） last end\n"},
        {"___see {__#42__} last___ end", "see {#42} last end\n"},
        {"***see (**<https://a.com>**) last*** end", "see (https://a.com) last end\n"},
        {"***see (*<https://a.com>*) last*** end", "see (https://a.com) last end\n"}
    };
    mdf_options opts;
    mdf *r;
    mdf_sink sink;
    mdf_token token;
    mdf_status st;
    capture cap;
    capture reference;
    char *plain;
    size_t i;
    size_t offset;
    size_t count;
    size_t length;
    size_t split;
    int styled;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (styled = 0; styled < 2; styled++) {
            memset(&reference, 0, sizeof(reference));
            length = strlen(cases[i].input);
            /* Whole TEXT, byte TEXT, and every two-token split, including
             * immediately after each backslash. These exercise inline modes
             * directly instead of relying on the source parser's token cuts. */
            for (split = 0; split <= length; split++) {
                memset(&cap, 0, sizeof(cap));
                mdf_options_init(&opts);
                opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
                opts.width = 80;
                opts.write_trace.userdata = &cap;
                opts.write_trace.emit = capture_trace;
                sink.userdata = &cap;
                sink.write = capture_write;
                r = NULL;
                st = mdf_create(MDF_FORMAT_ANSI, &opts, &r);
                if (st == MDF_OK) st = r->set_sink(r, &sink);
                memset(&token, 0, sizeof(token));
                token.type = MDF_TOKEN_TEXT;
                for (offset = 0; st == MDF_OK && offset < length; offset += count) {
                    count = split == 0 ? length : split == length ? 1 : offset == 0 ? split : length - offset;
                    token.text = cases[i].input + offset;
                    token.len = count;
                    st = r->write_token(r, &token);
                }
                if (st == MDF_OK) st = r->finish(r);
                fails += expect(st == MDF_OK && cap.out != NULL, "inline tokens render successfully");
                fails += expect_trace_matches_writes(&cap, "inline sink writes match traces");
                plain = cap.out == NULL ? NULL : strip_ansi(cap.out);
                if (plain == NULL || strcmp(plain, cases[i].output) != 0)
                    fprintf(stderr, "inline token case=%lu split=%lu styled=%d output=%s\n",
                            (unsigned long)i, (unsigned long)split, styled, plain == NULL ? "(none)" : plain);
                fails += expect(plain != NULL && strcmp(plain, cases[i].output) == 0,
                                "fragmentation preserves literal labels, escapes and emphasis");
                free(plain);
                if (split == 0) reference = cap;
                else {
                    fails += expect_capture_writes_equal(&cap, &reference, cases[i].input);
                    capture_free(&cap);
                }
                if (r != NULL) r->destroy(r);
            }
            capture_free(&reference);
        }
    }
    return fails;
}

/* Cross every non-ASCII delimiter space with both choices of marker
 * at all three levels. A space changes flanking but is still visible
 * inside the word, including on both sides of a literal operator. */
static int test_nested_emphasis_spaces(void)
{
    static const char *const spaces[] = {
        "\302\240", "\341\232\200", "\342\200\200", "\342\200\201",
        "\342\200\202", "\342\200\203", "\342\200\204", "\342\200\205",
        "\342\200\206", "\342\200\207", "\342\200\210", "\342\200\211",
        "\342\200\212", "\342\200\257", "\342\201\237", "\343\200\200"
    };
    mdf_options opts;
    size_t i;
    int styles;

    mdf_options_init(&opts);
    opts.width = 80;
    opts.ansi_mode = MDF_ANSI_OFF;
    for (i = 0; i < sizeof(spaces) / sizeof(spaces[0]); i++) {
        for (styles = 0; styles < 8; styles++) {
            const char *space = spaces[i];
            char outer = styles & 1 ? '*' : '_';
            const char *inner = styles & 2 ? "**" : "__";
            char marker = styles & 4 ? '*' : '_';
            const char *triple = marker == '*' ? "***" : "___";
            char body[5][32];
            char expected[5][40];
            char input[64];
            size_t j;

            sprintf(body[0], "b%s%sc%s d", space, triple, triple);
            sprintf(expected[0], "a b%sc d e f\n", space);
            sprintf(body[1], "2 %c%s3", marker, space);
            sprintf(expected[1], "a 2 %c%s3 e f\n", marker, space);
            sprintf(body[2], "2%s%c%s3", space, marker, space);
            sprintf(expected[2], "a 2%s%c%s3 e f\n", space, marker, space);
            sprintf(body[3], "b%s%c界%c d", space, marker, marker);
            sprintf(expected[3], "a b%s界 d e f\n", space);
            sprintf(body[4], "b%s%sstream-buffer-limit%s d", space, triple, triple);
            sprintf(expected[4], "a b%sstream-buffer-limit d e f\n", space);
            for (j = 0; j < sizeof(body) / sizeof(body[0]); j++) {
                capture cap;
                int fails;

                sprintf(input, "%ca %s%.*s%s e%c f", outer, inner, (int)sizeof(body[j]) - 1, body[j], inner, outer);
                fails = expect(incremental_capture(&opts, input, 1, &cap) == MDF_OK && !cap.failed, input);
                if (!fails) fails += expect_output_equals(&cap, expected[j], input);
                fails += expect_trace_matches_writes(&cap, input);
                capture_free(&cap);
                if (fails) return fails;
            }
        }
    }
    return 0;
}

static int test_nested_emphasis_word_limits(void)
{
    static const char *const inputs[] = {
        "**a *one two three* z**", "**a _one two three_ z**",
        "*a **one two three** z*", "*a __one two three__ z*",
        "*a _one two three* z", "*a \\_one two three* z",
        "*a _one two three", "*a _one two three "
    };
    static const char *const outputs[] = {
        "a one two three z\n", "a one two three z\n",
        "a one two three z\n", "a one two three z\n",
        "a one two three z\n", "a _one two three z\n",
        "a one two three\n", "a one two three\n"
    };
    static const char *const narrow_outputs[] = {
        "a one two\nthree z\n", "a one two\nthree z\n",
        "a one two\nthree z\n", "a one two\nthree z\n",
        "a one two\nthree z\n", "a _one two\nthree z\n",
        "a one two\nthree\n", "a one two\nthree\n"
    };
    static const size_t limits[] = {65536, 7, 7};
    mdf_options opts;
    mdf *r;
    mdf_sink sink;
    mdf_token token;
    mdf_status st;
    capture cap;
    capture reference[2];
    const char *expected;
    char *plain;
    size_t i;
    size_t l;
    size_t offset;
    size_t count;
    size_t length;
    size_t first_boundary;
    int styled;
    int method;
    int width;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
        for (width = 12; width <= 80; width += 68) {
            expected = width == 12 ? narrow_outputs[i] : outputs[i];
            for (styled = 0; styled < 2; styled++) {
                memset(reference, 0, sizeof(reference));
                for (l = 0; l < sizeof(limits) / sizeof(limits[0]); l++) {
                    for (method = 0; method < 4; method++) {
                        memset(&cap, 0, sizeof(cap));
                        mdf_options_init(&opts);
                        opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
                        opts.width = width;
                        opts.write_trace.userdata = &cap;
                        opts.write_trace.emit = capture_trace;
                        sink.userdata = &cap;
                        sink.write = capture_write;
                        r = NULL;
                        st = mdf_create(MDF_FORMAT_ANSI, &opts, &r);
                        if (st == MDF_OK) st = r->set_sink(r, &sink);
                        if (st == MDF_OK) st = r->set_word_buffer(r, limits[l], l == 2);
                        memset(&token, 0, sizeof(token));
                        token.type = MDF_TOKEN_TEXT;
                        length = strlen(inputs[i]);
                        first_boundary = (size_t)(strstr(inputs[i], "one ") - inputs[i]) + 3;
                        for (offset = 0; st == MDF_OK && offset < length; offset += count) {
                            count = method % 2 ? 1 : length;
                            token.text = inputs[i] + offset;
                            token.len = count;
                            st = method < 2 ? r->write_token(r, &token) : r->feed(r, token.text, count);
                            if (st == MDF_OK && method >= 2) st = r->flush(r);
                            /* The source parser retains trailing spaces until
                             * the next byte proves their ordinary-space role. */
                            if (method % 2 && offset == first_boundary + (method >= 2 ? 1u : 0u)) {
                                if (cap.out == NULL || strstr(cap.out, "one") == NULL)
                                    fprintf(stderr, "live nested case=%lu limit=%lu method=%d styled=%d output=%s\n",
                                            (unsigned long)i, (unsigned long)limits[l], method, styled,
                                            cap.out == NULL ? "(none)" : cap.out);
                                fails += expect(cap.out != NULL && strstr(cap.out, "one") != NULL,
                                                "a nested word reaches the sink before the nested span closes");
                                fails += expect_trace_matches_writes(&cap, "live nested word sink writes match traces");
                            }
                        }
                        if (st == MDF_OK) st = method < 2 ? r->finish(r) : r->finish_document(r);
                        fails += expect(st == MDF_OK && cap.out != NULL, "nested word-limit rendering succeeds");
                        fails += expect_trace_matches_writes(&cap, "nested word-limit sink writes match traces");
                        plain = cap.out == NULL ? NULL : strip_ansi(cap.out);
                        if (plain == NULL || strcmp(plain, expected) != 0)
                            fprintf(stderr, "nested words case=%lu limit=%lu disable=%d method=%d styled=%d output=%s\n",
                                    (unsigned long)i, (unsigned long)limits[l], l == 2, method, styled,
                                    plain == NULL ? "(none)" : plain);
                        fails += expect(plain != NULL && strcmp(plain, expected) == 0,
                                        "nested storage is bounded per word and escaped openers remain literal");
                        free(plain);
                        if (l == 0 && method % 2 == 0) reference[method / 2] = cap;
                        else {
                            if (cap.write_count != reference[method / 2].write_count)
                                fprintf(stderr, "nested count case=%lu limit=%lu method=%d styled=%d\n",
                                        (unsigned long)i, (unsigned long)limits[l], method, styled);
                            fails += expect_capture_writes_equal(&cap, &reference[method / 2],
                                                                 "nested word decisions survive storage policy and input fragments");
                            capture_free(&cap);
                        }
                        if (r != NULL) r->destroy(r);
                    }
                }
                capture_free(&reference[0]);
                capture_free(&reference[1]);
            }
        }
    }
    return fails;
}

static int test_spooled_emphasis_suffix_contract(void)
{
    static const size_t limits[] = {8192, 0, 7};
    mdf_options opts;
    mdf *r;
    mdf_sink sink;
    mdf_token token;
    mdf_status st;
    capture cap;
    capture reference;
    char *input;
    size_t length;
    size_t offset;
    size_t count;
    size_t l;
    int styled;
    int context;
    int large;
    int wide;
    int fragmented;
    int fails;

    input = (char *)malloc(4300);
    if (input == NULL) return 1;
    fails = 0;
    /* The style ends before the suffix, even if the suffix alone has
     * to move to a new line. No subsequent word can inherit the style. */
    mdf_options_init(&opts);
    opts.ansi_mode = MDF_ANSI_ON;
    for (opts.width = 3; opts.width <= 8; opts.width++) {
        static const char *const spans[] = {"*one hello*.", "**one hello**.", "_one hello_.", "__one hello__."};

        for (l = 0; l < sizeof(spans) / sizeof(spans[0]); l++) {
            char *dot;

            sprintf(input, "%s ok", spans[l]);
            for (fragmented = 0; fragmented <= 1; fragmented++) {
                st = incremental_capture(&opts, input, fragmented ? 1 : strlen(input), &cap);
                dot = cap.out ? strchr(cap.out, '.') : NULL;
                fails += expect(st == MDF_OK && dot && !strchr(dot, '\033') && strstr(dot, "ok\n") &&
                                (opts.width != 5 || strstr(cap.out, "\033[0m\n. ok\n")),
                                "wrapped punctuation and the following word are plain");
                fails += expect_trace_matches_writes(&cap, "wrapped emphasis reset matches sink writes");
                capture_free(&cap);
            }
        }
    }
    for (styled = 0; styled < 2; styled++) {
        if (contract_memory_checks && !styled) continue;
        for (context = 0; context < 3; context++) {
            for (large = 0; large < 2; large++) {
                if (contract_memory_checks && !large) continue;
                strcpy(input, "**a_**(");
                if (large) {
                    memset(input + 7, 'x', 4200);
                    strcpy(input + 4207, ")");
                } else strcpy(input + 7, "bcdef)");
                length = strlen(input);
                for (wide = 0; wide < 2; wide++) {
                    if (contract_memory_checks && !wide) continue;
                    for (fragmented = 0; fragmented < 2; fragmented++) {
                        if (contract_memory_checks && fragmented) continue;
                        memset(&reference, 0, sizeof(reference));
                        for (l = 0; l < sizeof(limits) / sizeof(limits[0]); l++) {
                            memset(&cap, 0, sizeof(cap));
                            mdf_options_init(&opts);
                            opts.ansi_mode = styled ? MDF_ANSI_ON : MDF_ANSI_OFF;
                            opts.width = wide ? 8192 : 80;
                            opts.write_trace.userdata = &cap;
                            opts.write_trace.emit = capture_trace;
                            sink.userdata = &cap;
                            sink.write = capture_write;
                            r = NULL;
                            st = mdf_create(MDF_FORMAT_ANSI, &opts, &r);
                            if (st == MDF_OK) st = r->set_sink(r, &sink);
                            if (st == MDF_OK) st = r->set_word_buffer(r, limits[l], 0);
                            memset(&token, 0, sizeof(token));
                            token.level = context == 2 ? 2 : 0;
                            if (st == MDF_OK && context > 0) {
                                token.type = context == 1 ? MDF_TOKEN_BLOCKQUOTE_START : MDF_TOKEN_HEADING_START;
                                st = r->write_token(r, &token);
                            }
                            token.type = MDF_TOKEN_TEXT;
                            for (offset = 0; st == MDF_OK && offset < length; offset += count) {
                                count = fragmented ? 1 : length;
                                token.text = input + offset;
                                token.len = count;
                                st = r->write_token(r, &token);
                            }
                            if (st == MDF_OK && context > 0) {
                                token.type = context == 1 ? MDF_TOKEN_BLOCKQUOTE_END : MDF_TOKEN_HEADING_END;
                                token.text = NULL;
                                token.len = 0;
                                st = r->write_token(r, &token);
                            }
                            if (st == MDF_OK) st = r->finish(r);
                            fails += expect(st == MDF_OK && cap.out != NULL, "styled suffix rendering succeeds");
                            fails += expect_trace_matches_writes(&cap, "styled suffix sink writes match traces");
                            if (styled && context == 0 && !large && !fragmented)
                                fails += expect_contains(cap.out, "\033[0m(bcdef)", "plain suffix does not reopen emphasis styles");
                            if (l == 0) reference = cap;
                            else {
                                if (cap.out == NULL || reference.out == NULL || strcmp(cap.out, reference.out) != 0)
                                    fprintf(stderr, "suffix mismatch styled=%d context=%d large=%d wide=%d fragmented=%d limit=%lu\n",
                                            styled, context, large, wide, fragmented, (unsigned long)limits[l]);
                                fails += expect(cap.out != NULL && reference.out != NULL && strcmp(cap.out, reference.out) == 0,
                                                "file-backed suffix style and wrapping match memory-backed rendering");
                                capture_free(&cap);
                            }
                            if (r != NULL) r->destroy(r);
                        }
                        capture_free(&reference);
                    }
                }
            }
        }
    }
    free(input);
    return fails;
}

static int test_token_escape_finish(mdf_format format)
{
    static const char *const inputs[] = {"\\", "abc\\", "(\\", "http:/\\", "(\\*)", "http:/\\*", "``a```b``"};
    static const char *const literal[] = {"\\", "abc\\", "(\\", "http:/\\", "(*)", "http:/*", "a```b"};
    mdf_options opts;
    mdf *r;
    mdf_sink sink;
    mdf_token token;
    mdf_status st;
    capture cap;
    capture reference;
    size_t i;
    size_t offset;
    size_t count;
    size_t length;
    int method;
    int fails;

    fails = 0;
    for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
        memset(&reference, 0, sizeof(reference));
        for (method = 0; method < 3; method++) {
            memset(&cap, 0, sizeof(cap));
            mdf_options_init(&opts);
            opts.ansi_mode = MDF_ANSI_ON;
            opts.boring = 1;
            opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
            if (format == MDF_FORMAT_ANSI) {
                opts.write_trace.userdata = &cap;
                opts.write_trace.emit = capture_trace;
            }
            sink.userdata = &cap;
            sink.write = capture_write;
            r = NULL;
            st = mdf_create(format, &opts, &r);
            if (st == MDF_OK && format == MDF_FORMAT_HTML) st = mdf_set_html_title(r, "Escapes");
            if (st == MDF_OK) st = r->set_sink(r, &sink);
            if (st == MDF_OK && method == 0) {
                st = r->write_literal(r, literal[i], strlen(literal[i]));
            } else {
                memset(&token, 0, sizeof(token));
                token.type = MDF_TOKEN_TEXT;
                length = strlen(inputs[i]);
                for (offset = 0; st == MDF_OK && offset < length; offset += count) {
                    count = method == 1 ? length : 1;
                    token.text = inputs[i] + offset;
                    token.len = count;
                    st = r->write_token(r, &token);
                }
            }
            if (st == MDF_OK) st = r->finish(r);
            fails += expect(st == MDF_OK && cap.out != NULL, "token escape finish succeeds");
            if (format == MDF_FORMAT_ANSI)
                fails += expect_trace_matches_writes(&cap, "escaped token sink writes match traces");
            if (method == 0) reference = cap;
            else {
                fails += expect(reference.out != NULL && cap.out != NULL &&
                                strcmp(reference.out, cap.out) == 0,
                                "whole and fragmented tokens retain pending escapes in source order");
                capture_free(&cap);
            }
            if (r != NULL) r->destroy(r);
        }
        capture_free(&reference);
    }
    return fails;
}

static int test_html_text_emission_limit(void)
{
    static const size_t fragments[] = {1, 512, 515, 1500};
    char storage[2048];
    char input[1501];
    mdf_options opts;
    capture current;
    capture reference;
    size_t i;
    int fails;

    memset(input, 'a', sizeof(input) - 1);
    input[sizeof(input) - 1] = '\0';
    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    opts.emission_buffer.data = storage;
    opts.emission_buffer.cap = sizeof(storage);
    opts.emission_buffer.fixed = 1;
    opts.emission_buffer.max_cap = 512;
    fails = 0;
    for (i = 0; i < sizeof(fragments) / sizeof(fragments[0]); i++) {
        mdf_status st;
        size_t j;

        st = incremental_capture_format(MDF_FORMAT_HTML, &opts, input, fragments[i], &current);
        fails += expect(st == MDF_OK && !current.failed, "HTML text respects the configured emission limit");
        fails += expect(current.out && strstr(current.out, input), "HTML emits every letter across bounded batches");
        for (j = 0; j < current.write_count; j++) {
            fails += expect(current.writes[j].len <= opts.emission_buffer.max_cap, "HTML write fits emission limit");
        }
        if (!i) reference = current;
        else {
            fails += expect(reference.out && current.out && reference.out_len == current.out_len &&
                            !memcmp(reference.out, current.out, current.out_len), "HTML emission limit is feed independent");
            capture_free(&current);
        }
    }
    capture_free(&reference);
    return fails;
}

static int check_html_text_fragments(const char *visible, size_t limit, int truncate)
{
    char input[64];
    static const size_t steps[] = {1, 2, 3, 4, 7, 64};
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture current;
    capture reference;
    size_t i;
    size_t off;
    size_t n;
    mdf_status st;
    int fails;

    if (strlen(visible) + 2 > sizeof(input)) return 1;
    sprintf(input, "%s\n", visible);
    fails = 0;
    memset(&reference, 0, sizeof(reference));
    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    sink.userdata = &current;
    sink.write = capture_write;
    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        memset(&current, 0, sizeof(current));
        inst = NULL;
        st = mdf_create(MDF_FORMAT_HTML, &opts, &inst);
        if (st == MDF_OK) st = mdf_set_html_title(inst, "Fragments");
        if (st == MDF_OK) st = mdf_set_word_buffer(inst, limit, truncate);
        for (off = 0; st == MDF_OK && off < strlen(input); off += n) {
            n = strlen(input) - off;
            if (n > steps[i]) n = steps[i];
            st = mdf_feed(inst, input + off, n, &sink);
        }
        if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
        fails += expect(st == MDF_OK && !current.failed && current.out != NULL, "HTML fragmented text renders");
        fails += expect_contains(current.out, visible, "HTML preserves decided text with a small word buffer");
        if (inst) inst->destroy(inst);
        if (!i) reference = current;
        else {
            if (truncate)
                fails += expect_capture_writes_equal(&current, &reference, "HTML truncation preserves bytewise writes");
            fails += expect(reference.out && current.out && reference.out_len == current.out_len &&
                            !memcmp(reference.out, current.out, current.out_len), "HTML output is independent of feed size");
            capture_free(&current);
        }
    }
    capture_free(&reference);
    return fails;
}

static int test_html_text_fragments(int truncate)
{
    size_t limit;
    int fails;

    fails = check_html_text_fragments("abcdefghijk next", 4, truncate);
    fails += check_html_text_fragments("Go:https://foo.com/?y=_two/a**b*c tail", 1, truncate);
    for (limit = 1; limit <= 4; limit++) {
        fails += check_html_text_fragments("ab😀test next éa界b😀c", limit, truncate);
        fails += check_html_text_fragments("foo(😀test) \\界x next", limit, truncate);
    }
    return fails;
}

static int test_html_attached_word_budget(void)
{
    static const struct {
        const char *input;
        const char *expected;
    } cases[] = {
        {"abc*def* xyz", ">abc</span><span style=\"color:rgb(59,156,255);font-style:italic;\">d</span>"},
        {"abc[def]ghi xyz", ">abc[ xyz</span>"},
        {"abc[def xyz", ">abc[ xyz</span>"},
        {"abc`def xyz", ">abc` xyz</span>"},
        {"abc<def>ghi xyz", ">abc&lt; xyz</span>"},
        {"abc[linked](url) xyz", "<a href=\"url\"><span style=\"color:rgb(59,156,255);font-weight:700;text-decoration:underline;\">linked</span></a>"}
    };
    mdf_options opts;
    mdf_sink sink;
    mdf *inst;
    capture cap;
    size_t i;
    size_t chunk;
    size_t offset;
    size_t length;
    mdf_status st;
    int fails;

    fails = 0;
    mdf_options_init(&opts);
    opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
    sink.userdata = &cap;
    sink.write = capture_write;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        length = strlen(cases[i].input);
        for (chunk = 1; chunk <= length; chunk *= length) {
            memset(&cap, 0, sizeof(cap));
            st = mdf_create(MDF_FORMAT_HTML, &opts, &inst);
            if (st != MDF_OK) return fails + 1;
            st = mdf_set_html_title(inst, "Attached word");
            if (st == MDF_OK) st = mdf_set_word_buffer(inst, 4, 1);
            for (offset = 0; st == MDF_OK && offset < length; offset += chunk)
                st = mdf_feed(inst, cases[i].input + offset, chunk, &sink);
            if (st == MDF_OK) st = mdf_finish_document(inst, &sink);
            fails += expect(st == MDF_OK, "HTML attached word renders with a four-byte budget");
            fails += expect_contains(cap.out, cases[i].expected, cases[i].input);
            fails += expect_contains(cap.out, " xyz</span>", "whitespace restores the budget for the next word");
            inst->destroy(inst);
            capture_free(&cap);
        }
    }
    return fails;
}

static int test_spooled_literal_html_contract(void)
{
    static const size_t limits[] = {65536, 4096, 7};
    mdf_options opts;
    mdf *r;
    mdf_sink sink;
    capture current;
    char *reference;
    char input[240];
    size_t i;
    size_t j;
    size_t reference_len;
    mdf_status st;
    int fails;

    fails = 0;
    reference = NULL;
    reference_len = 0;
    for (i = 0; i < sizeof(input); i += 4) memcpy(input + i, "Zz0_", 4);
    for (i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        memset(&current, 0, sizeof(current));
        mdf_options_init(&opts);
        opts.html_font_source = MDF_HTML_FONT_SOURCE_EXTERNAL;
        opts.emission_buffer.max_cap = 16384;
        sink.userdata = &current;
        sink.write = capture_write;
        r = NULL;
        st = mdf_create(MDF_FORMAT_HTML, &opts, &r);
        if (st == MDF_OK) st = mdf_set_html_title(r, "Literal");
        if (st == MDF_OK) st = r->set_sink(r, &sink);
        if (st == MDF_OK) st = r->set_word_buffer(r, limits[i], 0);
        for (j = 0; st == MDF_OK && j < (contract_memory_checks ? 20u : 50u); j++)
            st = r->write_literal(r, input, sizeof(input));
        if (st == MDF_OK) st = r->finish(r);
        fails += expect(st == MDF_OK && current.out != NULL, "long literal words replay through the HTML renderer");
        if (i == 0 && current.out != NULL) {
            reference = dup_bytes(current.out, current.out_len);
            reference_len = current.out_len;
        } else {
            fails += expect(current.out_len == reference_len && reference != NULL &&
                            memcmp(current.out, reference, reference_len) == 0,
                            "file-backed HTML literal output is identical to memory-backed output");
        }
        if (r != NULL) r->destroy(r);
        capture_free(&current);
    }
    free(reference);
    return fails;
}

int main(int argc, char **argv)
{
    int fails;

    if (argc == 2 && strcmp(argv[1], "--wrap-progress") == 0) return test_wrap_progress();
    if (argc == 2 && strcmp(argv[1], "--memory") == 0) {
        contract_memory_checks = 1;
    } else if (argc != 1) {
        fprintf(stderr, "usage: test_contracts [--memory|--wrap-progress]\n");
        return 2;
    }
    fails = test_ansi_decision_goldens(1);
    fails += test_ansi_decision_goldens(0);
    if (contract_memory_checks) {
        fails += test_stream_trace_contract();
        fails += test_mixed_markdown_stream_decisions();
        fails += test_list_stream_decisions();
        fails += test_line_boundaries();
        fails += test_list_punctuation_decisions();
        fails += test_attached_emphasis_separator();
        fails += test_truncated_word_decisions();
        fails += test_spooled_url_wrapping();
        fails += test_one_column_continuations();
        fails += test_combining_boundaries();
        fails += test_punctuation_display_columns();
        fails += test_punctuation_and_attached_wrapping();
        fails += test_adjacent_style_boundaries();
        fails += test_punctuation_before_styled_url();
        fails += test_attached_emphasis_left_margin();
        fails += test_interrupted_inline_decisions();
        fails += test_url_transition_decisions();
        fails += test_attached_url_decisions(0) + test_attached_url_decisions(1);
        fails += test_attached_urls_in_quotes();
        fails += test_attached_word_storage_decisions();
        fails += test_quoted_list_attached_emphasis();
        fails += test_nbsp_list_margins();
        fails += test_table_stream_decisions();
        fails += test_fenced_diagrams();
        fails += test_table_utf8_boundaries();
        fails += test_table_filter_after_fence();
        fails += test_task_item_fences();
        fails += test_inline_context_across_writes();
        fails += test_html_attached_word_budget();
        fails += test_long_fence_close();
        fails += test_fence_padding_retention_limit();
        fails += test_plain_intraword_underscore_contract();
        fails += test_literal_nbsp_stream_contract();
        fails += test_escaped_markdown_contract();
        fails += test_literal_escape_api_contract();
        fails += test_literal_html_contract();
        fails += test_emphasis_escape_newline_contract();
        fails += test_inline_token_splits();
        fails += test_nested_emphasis_word_limits();
        fails += test_spooled_emphasis_suffix_contract();
        fails += test_token_escape_finish(MDF_FORMAT_ANSI);
        fails += test_token_escape_finish(MDF_FORMAT_HTML);
        fails += test_html_text_fragments(0) + test_html_text_fragments(1);
        fails += test_html_text_emission_limit();
        fails += test_spooled_literal_html_contract();
        fails += test_escape_allocator_contract();
        fails += test_adaptive_table_contract();
        fails += test_osc8_link_allocation_contract();
        fails += test_osc8_split_link_buffer_contract();
        fails += test_osc8_manual_finish_failure_contract();
        fails += test_osc8_emission_capacity_contract();
        fails += test_attached_geometry_contract();
        fails += test_truncated_emphasis_contract();
        fails += test_runtime_geometry_pending_contract();
        fails += test_runtime_geometry_row_table_contract();
        return fails == 0 ? 0 : 1;
    }
    fails += test_stream_trace_contract();
    fails += test_long_mixed_stream();
    fails += test_paragraph_and_row_latency();
    fails += test_syntax_retention();
    fails += test_stream_overlong_code();
    fails += test_fenced_code_margins();
    fails += test_mixed_markdown_stream_decisions();
    fails += test_list_stream_decisions();
    fails += test_line_boundaries();
    fails += test_list_punctuation_decisions();
    fails += test_attached_emphasis_separator();
    fails += test_truncated_word_decisions();
    fails += test_spooled_url_wrapping();
    fails += test_one_column_continuations();
    fails += test_combining_boundaries();
    fails += test_punctuation_display_columns();
    fails += test_punctuation_and_attached_wrapping();
    fails += test_punctuation_token_boundaries();
    fails += test_nested_emphasis_spaces();
    fails += test_punctuation_before_literal();
    fails += test_manual_dotted_word();
    fails += test_autolink_inside_attached_emphasis();
    fails += test_less_than_after_emphasis();
    fails += test_adjacent_style_boundaries();
    fails += test_punctuation_before_styled_url();
    fails += test_attached_emphasis_left_margin();
    fails += test_interrupted_inline_decisions();
    fails += test_rejected_styled_schemes();
    fails += test_url_transition_decisions();
    fails += test_streamed_url_suffix();
    fails += test_streamed_url_inside_emphasis();
    fails += test_hard_wrapped_url_boundaries();
    fails += test_query_word_budget();
    fails += test_url_query_decisions();
    /* Exercise non-ASCII folding of I where Turkish locale data is installed. */
    if (setlocale(LC_CTYPE, "tr_TR.ISO-8859-9") || setlocale(LC_CTYPE, "tr_TR.UTF-8")) {
        fails += test_url_query_decisions();
        setlocale(LC_CTYPE, "C");
    }
    fails += test_markup_after_emphasis();
    fails += test_unclosed_url_label();
    fails += test_text_around_terminal_url();
    fails += test_url_markers();
    fails += test_url_transitions();
    fails += test_styled_url_boundaries();
    fails += test_nested_url_boundary();
    fails += test_bare_and_explicit_addresses();
    fails += test_url_span_placements();
    fails += test_attached_url_decisions(0) + test_attached_url_decisions(1);
    fails += test_attached_urls_in_quotes();
    fails += test_attached_word_storage_decisions();
    fails += test_quoted_list_attached_emphasis();
    fails += test_nbsp_list_margins();
    fails += test_table_stream_decisions();
    fails += test_fenced_diagrams();
    fails += test_table_utf8_boundaries();
    fails += test_quoted_fence_prefixes();
    fails += test_deep_quoted_fence();
    fails += test_literal_code_token_levels();
    fails += test_repeated_quoted_code();
    fails += test_table_filter_after_fence();
    fails += test_task_item_fences();
    fails += test_inline_context_across_writes();
    fails += test_html_attached_word_budget();
    fails += test_long_fence_close();
    fails += test_fence_padding_retention_limit();
    fails += test_plain_intraword_underscore_contract();
    fails += test_literal_nbsp_stream_contract();
    fails += test_escaped_markdown_contract();
    fails += test_literal_escape_api_contract();
    fails += test_literal_html_contract();
    fails += test_emphasis_escape_newline_contract();
    fails += test_rejected_emphasis_syntax();
    fails += test_inline_token_splits();
    fails += test_nested_emphasis_word_limits();
    fails += test_spooled_emphasis_suffix_contract();
    fails += test_token_escape_finish(MDF_FORMAT_ANSI);
    fails += test_token_escape_finish(MDF_FORMAT_HTML);
    fails += test_html_text_fragments(0) + test_html_text_fragments(1);
    fails += test_html_text_emission_limit();
    fails += test_spooled_literal_html_contract();
    fails += test_escape_allocator_contract();
    fails += test_inline_code_ellipsis_width();
    fails += test_unicode_width_stream_contract();
    fails += test_margin_contract();
    fails += test_table_contract();
    fails += test_constrained_table_work();
    fails += test_constrained_table_allocation();
    fails += test_table_row_retention();
    fails += test_table_release_boundary();
    fails += test_adaptive_table_contract();
    fails += test_table_pipe_escape_contract();
    fails += test_chart_trace_contract();
    fails += test_tile_label_color_contract();
    fails += test_runtime_width_autolink_contract();
    fails += test_fallback_link_punctuation_contract();
    fails += test_link_punctuation_margins();
    fails += test_fallback_terminal_edge();
    fails += test_parenthesized_link_wrap();
    fails += test_long_link_margin_contract();
    fails += test_terminal_wrapped_links_contract();
    fails += test_scheme_relative_url_cursor_contract();
    fails += test_styled_prefixed_terminal_urls_contract();
    fails += test_link_destination_parentheses_contract();
    fails += test_table_link_destination_parentheses_contract();
    fails += test_osc8_link_wrapping_contract();
    fails += test_osc8_link_allocation_contract();
    fails += test_osc8_split_link_buffer_contract();
    fails += test_attached_entity_limits();
    fails += test_manual_inline_boundaries(0);
    fails += test_manual_inline_boundaries(1);
    fails += test_osc8_manual_finish_contract();
    fails += test_osc8_manual_finish_failure_contract();
    fails += test_osc8_emission_capacity_contract();
    fails += test_osc8_link_edge_contract();
    fails += test_osc8_quote_style_contract();
    fails += test_styled_nested_quote_break();
    fails += test_osc8_label_style_contract();
    fails += test_autolink_punctuation_contract();
    fails += test_adjacent_autolink_decisions();
    fails += test_runtime_width_autolink_margin_contract();
    fails += test_runtime_width_quoted_list_autolink_contract();
    fails += test_runtime_width_autolink_noop_contract();
    fails += test_runtime_width_link_tail_contract();
    fails += test_runtime_width_code_margin_contract();
    fails += test_emphasized_code_margin();
    fails += test_runtime_width_list_prefix_progress_contract();
    fails += test_runtime_geometry_stream_contract();
    fails += test_attached_geometry_contract();
    fails += test_attached_nested_boundaries();
    fails += test_inline_layout_decisions();
    fails += test_nested_opener_prefix();
    fails += test_truncated_emphasis_contract();
    fails += test_runtime_geometry_pending_contract();
    fails += test_runtime_geometry_midline_contract();
    fails += test_runtime_geometry_zero_margin_after_newline_contract();
    fails += test_runtime_geometry_margin_transition_matrix();
    fails += test_runtime_geometry_repeated_midline_updates();
    fails += test_runtime_geometry_midline_pending_contract();
    fails += test_runtime_geometry_quoted_list_contract();
    fails += test_runtime_geometry_row_table_contract();
    fails += test_runtime_geometry_row_table_word_width_contract();
    fails += test_runtime_geometry_row_table_wide_glyph_contract();
    fails += test_runtime_geometry_full_table_contract();
    fails += test_list_table_padding();
    fails += test_quoted_table_resize();
    fails += test_runtime_geometry_headerless_row_table_contract();
    fails += test_runtime_geometry_next_document_contract();
    fails += test_html_link_safety_contract();
    fails += test_ansi_nested_emphasis_edge_contract();
    fails += test_html_inline_fence_prefixes();
    fails += test_html_quoted_headings();
    fails += test_html_heading_links();
    fails += test_html_table_links();
    fails += test_html_prefixed_line_endings();
    fails += test_html_inline_boundaries();
    fails += test_html_blockquote_nested_emphasis_contract();
    return fails == 0 ? 0 : 1;
}
