// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YAMI_WS_OP_CONT   0x0
#define YAMI_WS_OP_TEXT   0x1
#define YAMI_WS_OP_BINARY 0x2
#define YAMI_WS_OP_CLOSE  0x8
#define YAMI_WS_OP_PING   0x9
#define YAMI_WS_OP_PONG   0xA

#define YAMI_WS_HANDSHAKE_BUF_SIZE 2048U

typedef struct {
    /**
     * Read `len` exact bytes into `buf`.
     * Returns:
     *   1  : read all `len` bytes
     *   0  : timeout on first byte (only allowed when allow_timeout_on_first is true)
     *  -1  : EOF or transport error
     */
    int (*read_exact)(void *ctx, uint8_t *buf, size_t len, bool allow_timeout_on_first);
    /**
     * Send a complete WebSocket control frame (e.g. PONG in response to PING).
     * Returns 0 on success, -1 on error.
     */
    int (*send_frame)(void *ctx, uint8_t opcode, const uint8_t *payload, size_t len);
    void *ctx;
} yami_ws_io_t;

/**
 * Parse scheme, host, port, and TLS flag from an http(s):// or ws(s):// URL.
 * Returns 0 on success, -1 on invalid URL or insufficient host_cap.
 */
int yami_ws_parse_endpoint(const char *url, char *host, size_t host_cap, int *port, bool *secure);

/**
 * Parse a full http(s):// or ws(s):// URL preserving path and query string
 * (stripping any #fragment; defaulting to "/" when path/query is absent).
 * Returns 0 on success, -1 on error or truncation.
 */
int yami_ws_parse_full_url(
    const char *url,
    char *host,
    size_t host_cap,
    int *port,
    bool *secure,
    char *path_query,
    size_t pq_cap
);

/**
 * Build an HTTP/1.1 WebSocket upgrade request into `out` (capacity `cap`).
 * Returns the byte length (> 0) on success, or -1 on invalid input / truncation.
 */
int yami_ws_build_upgrade_req(
    char *out,
    size_t cap,
    const char *host,
    int port,
    const char *path_query,
    const char *ws_key,
    const char *extra_headers
);

/**
 * Validate an HTTP/1.1 101 Switching Protocols response against `expected_accept`.
 * Note: mutates `response` in-place while parsing header lines.
 */
bool yami_ws_valid_upgrade(char *response, const char *expected_accept);

/**
 * Receive one complete WebSocket message (reassembling RFC 6455 fragments where
 * FIN=0 and continuation frames have opcode=0x0, while replying to interleaved
 * PING control frames immediately without overwriting message payload).
 * Returns:
 *   1  : received complete message (out_opcode & out_len populated)
 *   0  : timeout before any message bytes arrived
 *  -1  : close frame, protocol error, or transport error
 */
int yami_ws_codec_recv_frame(
    const yami_ws_io_t *io,
    uint8_t *out_opcode,
    uint8_t *buf,
    size_t buf_cap,
    size_t *out_len
);

#ifdef __cplusplus
}
#endif
