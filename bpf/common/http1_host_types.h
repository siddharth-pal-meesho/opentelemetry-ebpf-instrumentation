// Copyright The OpenTelemetry Authors
// SPDX-License-Identifier: Apache-2.0

// Meesho fork: state of the HTTP/1 Host header scan (common/http1_host.h),
// kept in http_info_t so a scan can continue across a request's buffers.

#pragma once

#include <bpfcore/vmlinux.h>

enum {
    // host[:port] as the request carries it. A longer value is reported as
    // too long, never cut: a cut host would name another service.
    k_http1_host_max_len = 128,
    k_http1_host_max_header_bytes = 16 * 1024,
    // Copied and scanned per step, so a short header block costs one small read.
    k_http1_host_read_chunk_bytes = 1024,
};

enum { k_http1_host_lowercase_bit = 0x20 };

enum http1_host_phase : u8 {
    k_http1_host_request_line,
    k_http1_host_header_name,
    k_http1_host_header_space,
    k_http1_host_header_value,
    k_http1_host_skip_header,
    k_http1_host_done,
};

// Why the scan stopped. Userspace trusts host only with k_http1_host_found.
enum http1_host_result : u8 {
    k_http1_host_scanning,
    k_http1_host_found,
    k_http1_host_absent,    // the header block ended without a Host header
    k_http1_host_too_long,  // the value does not fit host
    k_http1_host_limit,      // no Host in the first k_http1_host_max_header_bytes
    k_http1_host_unreadable, // a read of the request failed
    k_http1_host_gap         // bytes of the request went by unseen
};

typedef struct http1_host_scan {
    u32 bytes;
    u16 line_length;
    enum http1_host_phase phase;
    enum http1_host_result result;
    u8 name_length;
    u8 value_length;
    // value_length without trailing spaces and tabs
    u8 value_end;
    unsigned char previous;
    unsigned char host[k_http1_host_max_len];
    // TCP sequence the request's next buffer starts at, when seq_valid
    u32 next_seq;
    u8 seq_valid;
    // keeps http_info_t free of implicit padding (-Wpadded)
    u8 _pad[7];
} http1_host_scan_t;

