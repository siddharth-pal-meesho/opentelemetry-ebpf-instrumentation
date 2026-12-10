// Copyright The OpenTelemetry Authors
// SPDX-License-Identifier: Apache-2.0

// Meesho fork: the Host header of an HTTP/1 request, wherever it sits in the
// header block. The request copy in http_info_t holds only the first
// FULL_BUF_SIZE bytes, and clients that write their own headers before Host
// (Java, Node) push it past that copy. A request whose host is not read is
// named by the address it dialed, which behind a proxy is the proxy.

#pragma once

#include <bpfcore/utils.h>

#include <common/algorithm.h>
#include <common/http1_host_types.h>
#include <common/scratch_mem.h>

SCRATCH_MEM_SIZED(http1_host_buf, k_http1_host_read_chunk_bytes);

static const char k_http1_host_name[] = "host";
enum { k_http1_host_name_len = sizeof(k_http1_host_name) - 1 };

static __always_inline void http1_host_stop(http1_host_scan_t *scan,
                                            enum http1_host_result result) {
    scan->result = result;
    scan->phase = k_http1_host_done;
}

static __always_inline void http1_host_end_value(http1_host_scan_t *scan) {
    if (scan->value_end == 0) {
        http1_host_stop(scan, k_http1_host_absent);
        return;
    }
    scan->value_length = scan->value_end;
    http1_host_stop(scan, k_http1_host_found);
}

static __always_inline void http1_host_value_byte(http1_host_scan_t *scan, unsigned char c) {
    const u32 pos = scan->value_length;
    if (pos >= k_http1_host_max_len) {
        http1_host_stop(scan, k_http1_host_too_long);
        return;
    }

    scan->host[pos & (k_http1_host_max_len - 1)] = c;
    scan->value_length++;
    if (c != ' ' && c != '\t') {
        scan->value_end = scan->value_length;
    }
}

// http1_host_scan_byte advances the scan by one byte of the request.
static __always_inline void http1_host_scan_byte(http1_host_scan_t *scan, unsigned char c) {
    scan->bytes++;

    if (c == '\r' || c == '\n') {
        if (scan->phase == k_http1_host_header_value || scan->phase == k_http1_host_header_space) {
            http1_host_end_value(scan);
            return;
        }
    }

    if (c == '\n') {
        const bool empty_line =
            scan->line_length == 0 || (scan->line_length == 1 && scan->previous == '\r');
        if (scan->phase != k_http1_host_request_line && empty_line) {
            http1_host_stop(scan, k_http1_host_absent);
            return;
        }

        scan->line_length = 0;
        scan->name_length = 0;
        scan->previous = c;
        scan->phase = k_http1_host_header_name;
        return;
    }

    scan->previous = c;
    scan->line_length++;

    switch (scan->phase) {
    case k_http1_host_header_name: {
        const u32 pos = scan->name_length;
        if (pos < k_http1_host_name_len) {
            if ((c | k_http1_host_lowercase_bit) != (unsigned char)k_http1_host_name[pos]) {
                scan->phase = k_http1_host_skip_header;
                return;
            }
            scan->name_length++;
            return;
        }
        scan->phase = c == ':' ? k_http1_host_header_space : k_http1_host_skip_header;
        return;
    }
    case k_http1_host_header_space:
        if (c == ' ' || c == '\t') {
            return;
        }
        scan->phase = k_http1_host_header_value;
        http1_host_value_byte(scan, c);
        return;
    case k_http1_host_header_value:
        http1_host_value_byte(scan, c);
        return;
    default:
        return;
    }
}

struct http1_host_read_ctx {
    http1_host_scan_t *scan;
    unsigned char *buf; // the chunk of src the scan is in
    const unsigned char *src;
    u32 len;
    u8 _pad[4];
};

// Reads the next chunk of src only when the scan reaches it, so a short header
// block costs one small read.
static int http1_host_read_byte(u32 index, void *data) {
    struct http1_host_read_ctx *ctx = data;
    if (index >= k_http1_host_max_header_bytes) {
        return 1;
    }

    const u32 offset = index % k_http1_host_read_chunk_bytes;
    if (offset == 0) {
        u32 chunk = ctx->len - index;
        bpf_clamp_umax(chunk, k_http1_host_read_chunk_bytes);
        if (bpf_probe_read(ctx->buf, chunk, ctx->src + index) != 0) {
            http1_host_stop(ctx->scan, k_http1_host_unreadable);
            return 1;
        }
    }

    http1_host_scan_byte(ctx->scan, ctx->buf[offset & (k_http1_host_read_chunk_bytes - 1)]);
    return ctx->scan->phase == k_http1_host_done;
}

// http1_host_read scans len more bytes of the request at src. A scan left
// unfinished continues with the next buffer of the same request.
static __always_inline void
http1_host_read(http1_host_scan_t *scan, const unsigned char *src, u32 len) {
    if (scan->phase == k_http1_host_done) {
        return;
    }
    if (scan->bytes >= k_http1_host_max_header_bytes) {
        http1_host_stop(scan, k_http1_host_limit);
        return;
    }

    unsigned char *buf = http1_host_buf_mem();
    if (!buf) {
        return;
    }

    struct http1_host_read_ctx ctx = {
        .scan = scan,
        .buf = buf,
        .src = src,
        .len = min(len, k_http1_host_max_header_bytes - scan->bytes),
    };

    bpf_loop(ctx.len, http1_host_read_byte, &ctx, 0);

    if (scan->phase != k_http1_host_done && scan->bytes >= k_http1_host_max_header_bytes) {
        http1_host_stop(scan, k_http1_host_limit);
    }
}

// http1_host_scanned records where the buffer just scanned ends in its TCP
// stream. read_len of its total_len bytes were readable: a scan that goes on
// past bytes it could not read would take another line for the Host header.
static __always_inline void http1_host_scanned(
    http1_host_scan_t *scan, u32 read_len, u32 total_len, u32 seq, u8 seq_valid) {
    if (scan->phase == k_http1_host_done) {
        return;
    }
    if (read_len < total_len) {
        http1_host_stop(scan, k_http1_host_gap);
        return;
    }

    scan->next_seq = seq + total_len;
    scan->seq_valid = seq_valid;
}

// http1_host_continues says whether a buffer that starts at seq holds the
// bytes right after the ones scanned so far.
static __always_inline bool
http1_host_continues(const http1_host_scan_t *scan, u32 seq, u8 seq_valid) {
    return seq_valid && scan->seq_valid && seq == scan->next_seq;
}
