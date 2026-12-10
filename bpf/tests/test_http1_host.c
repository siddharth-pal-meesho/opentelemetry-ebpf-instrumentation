// Copyright The OpenTelemetry Authors
// SPDX-License-Identifier: Apache-2.0

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <bpfcore/bpf_helpers.h>
#include <bpfcore/utils.h>
#include <common/scratch_mem.h>

static inline long bpf_loop(unsigned int count,
                            int (*callback)(unsigned int, void *),
                            void *ctx,
                            unsigned long long flags) {
    (void)flags;
    for (unsigned int i = 0; i < count; i++) {
        if (callback(i, ctx)) {
            break;
        }
    }
    return 0;
}

static unsigned int reads;
static bool fail_reads;

static long test_probe_read(void *dst, unsigned int size, const void *src) {
    reads++;
    if (fail_reads) {
        return -1;
    }
    memcpy(dst, src, size);
    return 0;
}

// The shared stubs no-op every read and map lookup: the scan needs real ones.
#define bpf_probe_read test_probe_read
#undef SCRATCH_MEM_SIZED
#define SCRATCH_MEM_SIZED(NAME, SIZE)                                                              \
    static unsigned char NAME##_storage[SIZE];                                                     \
    static __always_inline void *NAME##_mem(void) {                                                \
        return NAME##_storage;                                                                     \
    }
#include <common/http1_host.h>
#undef bpf_probe_read

static unsigned char request[k_http1_host_max_header_bytes * 2];

// request_with_host builds a request whose Host line starts at offset (or has
// none when host is NULL), padded with X-Padding headers, then a body that
// carries a Host-looking line the scan must never read.
static u32 request_with_host(u32 offset, const char *host_line) {
    const char line[] = "POST /api/v1/events HTTP/1.1\r\n";
    u32 n = sizeof(line) - 1;
    memcpy(request, line, n);
    while (n + 64 < offset) {
        const char pad[] = "X-Padding: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n";
        memcpy(request + n, pad, sizeof(pad) - 1);
        n += sizeof(pad) - 1;
    }
    if (host_line) {
        memcpy(request + n, host_line, strlen(host_line));
        n += strlen(host_line);
    }
    const char tail[] = "Content-Length: 22\r\n\r\nHost: body.example\r\n\r\n";
    memcpy(request + n, tail, sizeof(tail) - 1);
    return n + sizeof(tail) - 1;
}

static void scan(http1_host_scan_t *state, const unsigned char *buf, u32 len) {
    http1_host_read(state, buf, len);
}

static void expect_host(const http1_host_scan_t *state, const char *host) {
    if (state->result != k_http1_host_found || state->value_length != strlen(host) ||
        memcmp(state->host, host, strlen(host)) != 0) {
        fprintf(stderr,
                "FAIL: want host %s, got result=%d len=%d host=%.*s\n",
                host,
                state->result,
                state->value_length,
                state->value_length,
                state->host);
        assert(0);
    }
}

static void test_host_in_first_bytes(void) {
    const u32 len = request_with_host(0, "Host: orders.prd.meesho.int\r\n");
    http1_host_scan_t state = {};
    scan(&state, request, len);
    expect_host(&state, "orders.prd.meesho.int");
}

static void test_host_past_the_copy(void) {
    const u32 offsets[] = {300, 600, 1023, 1024, 1025, 3000, 8192, 15000};
    for (u32 i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        const u32 len = request_with_host(offsets[i], "Host: orders.prd.meesho.int:8080\r\n");
        http1_host_scan_t state = {};
        scan(&state, request, len);
        expect_host(&state, "orders.prd.meesho.int:8080");
    }
}

static void test_every_split(void) {
    const u32 len = request_with_host(300, "Host: ab.prd.mrouter.int\r\n");
    for (u32 split = 0; split <= len; split++) {
        http1_host_scan_t state = {};
        scan(&state, request, split);
        scan(&state, request + split, len - split);
        expect_host(&state, "ab.prd.mrouter.int");
    }
}

static void test_one_byte_buffers(void) {
    const u32 len = request_with_host(700, "Host: ab.prd.mrouter.int\r\n");
    http1_host_scan_t state = {};
    for (u32 i = 0; i < len; i++) {
        scan(&state, request + i, 1);
    }
    expect_host(&state, "ab.prd.mrouter.int");
}

static void test_name_forms(void) {
    const char *lines[] = {
        "HOST: a.example\r\n",
        "hOsT: a.example\r\n",
        "Host:a.example\r\n",
        "Host: \t a.example \t \r\n",
        "Host: a.example\n",
    };
    for (u32 i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        const u32 len = request_with_host(400, lines[i]);
        http1_host_scan_t state = {};
        scan(&state, request, len);
        expect_host(&state, "a.example");
    }
}

static void test_lookalike_headers_are_skipped(void) {
    const u32 len = request_with_host(
        200, "X-Forwarded-Host: proxy.example\r\nHostname: nope\r\nHost: real.example\r\n");
    http1_host_scan_t state = {};
    scan(&state, request, len);
    expect_host(&state, "real.example");
}

static void test_bare_lf_request(void) {
    const char req[] = "GET / HTTP/1.1\nAccept: */*\nHost: lf.example\n\n";
    http1_host_scan_t state = {};
    scan(&state, (const unsigned char *)req, sizeof(req) - 1);
    expect_host(&state, "lf.example");
}

static void test_no_host_stops_at_header_end(void) {
    const u32 len = request_with_host(500, NULL);
    http1_host_scan_t state = {};
    scan(&state, request, len);
    assert(state.result == k_http1_host_absent);
    assert(state.phase == k_http1_host_done);
    // the body's Host line is never read
    assert(state.bytes < len - 10);
}

static void test_empty_value_is_absent(void) {
    const u32 len = request_with_host(100, "Host: \r\n");
    http1_host_scan_t state = {};
    scan(&state, request, len);
    assert(state.result == k_http1_host_absent);
}

static void test_value_length_bounds(void) {
    char line[256];
    char host[k_http1_host_max_len + 2];

    memset(host, 'h', k_http1_host_max_len);
    host[k_http1_host_max_len] = '\0';
    snprintf(line, sizeof(line), "Host: %s\r\n", host);
    u32 len = request_with_host(100, line);
    http1_host_scan_t fits = {};
    scan(&fits, request, len);
    expect_host(&fits, host);

    memset(host, 'h', k_http1_host_max_len + 1);
    host[k_http1_host_max_len + 1] = '\0';
    snprintf(line, sizeof(line), "Host: %s\r\n", host);
    len = request_with_host(100, line);
    http1_host_scan_t too_long = {};
    scan(&too_long, request, len);
    assert(too_long.result == k_http1_host_too_long);
}

static void test_scan_limit(void) {
    const u32 len =
        request_with_host(k_http1_host_max_header_bytes + 200, "Host: late.example\r\n");
    http1_host_scan_t state = {};
    scan(&state, request, len);
    assert(state.result == k_http1_host_limit);
    assert(state.bytes == k_http1_host_max_header_bytes);

    // a finished scan reads nothing more
    const unsigned int before = reads;
    scan(&state, request, len);
    assert(reads == before);
}

static void test_failed_read(void) {
    const u32 len = request_with_host(600, "Host: a.example\r\n");
    http1_host_scan_t state = {};
    fail_reads = true;
    scan(&state, request, len);
    fail_reads = false;
    assert(state.result == k_http1_host_unreadable);
}

static void test_short_block_reads_once(void) {
    const u32 len = request_with_host(0, "Host: a.example\r\n");
    http1_host_scan_t state = {};
    const unsigned int before = reads;
    scan(&state, request, len);
    assert(reads - before == 1);
    expect_host(&state, "a.example");
}

enum { k_first_seq = 4000000000u }; // the sequence wraps within the request

// feed hands the scan one buffer the way the tracer does: a request's first
// buffer always, a later one only when it starts where the last one ended.
static void feed(http1_host_scan_t *state,
                 bool first,
                 const unsigned char *buf,
                 u32 read_len,
                 u32 total_len,
                 u32 seq,
                 u8 seq_valid) {
    if (!first) {
        if (state->phase == k_http1_host_done) {
            return;
        }
        if (!http1_host_continues(state, seq, seq_valid)) {
            http1_host_stop(state, k_http1_host_gap);
            return;
        }
    }
    http1_host_read(state, buf, read_len);
    http1_host_scanned(state, read_len, total_len, seq, seq_valid);
}

static void test_next_buffer_in_sequence_continues(void) {
    const u32 len = request_with_host(600, "Host: a.example\r\n");
    const u32 first_len = 300;

    http1_host_scan_t state = {};
    feed(&state, true, request, first_len, first_len, k_first_seq, 1);
    assert(state.phase != k_http1_host_done);
    feed(&state, false, request + first_len, len - first_len, len - first_len, k_first_seq + first_len, 1);
    expect_host(&state, "a.example");
}

// A read the tracer never saw sits between the two buffers. The second one
// starts mid-line and holds a Host line that is not the request's.
static void test_missed_bytes_stop_the_scan(void) {
    const u32 len = request_with_host(600, "Host: other.example\r\n");
    const u32 first_len = 300;
    const u32 missed = 1;

    http1_host_scan_t state = {};
    feed(&state, true, request, first_len, first_len, k_first_seq, 1);
    feed(&state,
         false,
         request + first_len + missed,
         len - first_len - missed,
         len - first_len - missed,
         k_first_seq + first_len + missed,
         1);
    assert(state.result == k_http1_host_gap);
    assert(state.phase == k_http1_host_done);
}

// Only the head of the buffer is readable, as with the socket filter's
// capture or a copy cut with no user buffer behind it.
static void test_unreadable_tail_stops_the_scan(void) {
    const u32 len = request_with_host(600, "Host: other.example\r\n");
    const u32 readable = 256;

    http1_host_scan_t state = {};
    feed(&state, true, request, readable, len, k_first_seq, 1);
    assert(state.result == k_http1_host_gap);

    feed(&state, false, request + readable, len - readable, len - readable, k_first_seq + len, 1);
    assert(state.result == k_http1_host_gap);
}

static void test_host_before_the_unreadable_tail_is_kept(void) {
    const u32 len = request_with_host(0, "Host: a.example\r\n");
    const u32 readable = 64;

    http1_host_scan_t state = {};
    feed(&state, true, request, readable, len, k_first_seq, 1);
    expect_host(&state, "a.example");
}

static void test_no_sequence_never_continues(void) {
    const u32 len = request_with_host(600, "Host: a.example\r\n");
    const u32 first_len = 300;

    http1_host_scan_t state = {};
    feed(&state, true, request, first_len, first_len, 0, 0);
    feed(&state, false, request + first_len, len - first_len, len - first_len, 0, 0);
    assert(state.result == k_http1_host_gap);
}

int main(void) {
    test_host_in_first_bytes();
    test_host_past_the_copy();
    test_every_split();
    test_one_byte_buffers();
    test_name_forms();
    test_lookalike_headers_are_skipped();
    test_bare_lf_request();
    test_no_host_stops_at_header_end();
    test_empty_value_is_absent();
    test_value_length_bounds();
    test_scan_limit();
    test_failed_read();
    test_short_block_reads_once();
    test_next_buffer_in_sequence_continues();
    test_missed_bytes_stop_the_scan();
    test_unreadable_tail_stops_the_scan();
    test_host_before_the_unreadable_tail_is_kept();
    test_no_sequence_never_continues();
    printf("test_http1_host: all passed\n");
    return 0;
}
