// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "yami_ws_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int sock;
    bool connected;
    struct esp_tls *tls;
} yami_ws_t;

/**
 * Connect to a WebSocket endpoint using http:// or ws:// for TCP and
 * https:// or wss:// for certificate-verified TLS.
 * Example: base_url="http://192.168.2.105:8000", path="/v1/ws/voice"
 */
int yami_ws_connect(yami_ws_t *ws, const char *base_url, const char *path, int timeout_ms);

/**
 * Connect to a full http(s):// or ws(s):// WebSocket URL (preserving path and
 * long query strings) with optional extra HTTP headers (may be NULL).
 */
int yami_ws_connect_url(yami_ws_t *ws, const char *full_url, const char *extra_headers, int timeout_ms);

int yami_ws_send_text(yami_ws_t *ws, const char *text);
int yami_ws_send_binary(yami_ws_t *ws, const uint8_t *data, size_t len);

/**
 * Receive one complete WebSocket message (reassembling fragmented frames and
 * replying to interleaved PING control frames automatically).
 * Returns:
 *   1  : received a message (out_opcode & out_len populated)
 *   0  : timeout (no data yet, connection still open)
 *  -1  : closed or socket/protocol error
 */
int yami_ws_recv_frame(
    yami_ws_t *ws,
    uint8_t *out_opcode,
    uint8_t *buf,
    size_t buf_cap,
    size_t *out_len,
    int timeout_ms
);

void yami_ws_close(yami_ws_t *ws);

#ifdef __cplusplus
}
#endif
