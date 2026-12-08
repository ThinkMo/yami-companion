// SPDX-License-Identifier: Apache-2.0
#include "yami_ws.h"
#include "yami_nvs.h"

#ifndef YAMI_HOST_TEST
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_tls_crypto.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>

#ifdef YAMI_HOST_TEST
#define ESP_OK 0
#define ESP_TLS_ERR_SSL_WANT_READ -0x6900
#define ESP_TLS_ERR_SSL_TIMEOUT   -0x6800
#define CONFIG_MBEDTLS_CERTIFICATE_BUNDLE 1

typedef struct {
    int timeout_ms;
    bool is_plain_tcp;
    bool skip_common_name;
    int (*crt_bundle_attach)(void *conf);
} esp_tls_cfg_t;

static int esp_crt_bundle_attach(void *conf) { (void)conf; return 0; }
static struct esp_tls *esp_tls_init(void) { return NULL; }
static int esp_tls_conn_new_sync(const char *host, int hostlen, int port, const esp_tls_cfg_t *cfg, struct esp_tls *tls)
{
    (void)host; (void)hostlen; (void)port; (void)cfg; (void)tls;
    return -1;
}
static int esp_tls_get_conn_sockfd(struct esp_tls *tls, int *sockfd)
{
    (void)tls; if (sockfd) *sockfd = -1; return -1;
}
static ssize_t esp_tls_conn_write(struct esp_tls *tls, const void *data, size_t datalen)
{
    (void)tls; (void)data; (void)datalen; return -1;
}
static ssize_t esp_tls_conn_read(struct esp_tls *tls, void *data, size_t datalen)
{
    (void)tls; (void)data; (void)datalen; return -1;
}
static void esp_tls_conn_destroy(struct esp_tls *tls) { (void)tls; }
static void esp_fill_random(void *buf, size_t len) { memset(buf, 0xA5, len); }
static int64_t esp_timer_get_time(void) { return 0; }
static int esp_crypto_base64_encode(unsigned char *dst, size_t dlen, size_t *olen, const unsigned char *src, size_t slen)
{
    (void)dst; (void)dlen; (void)olen; (void)src; (void)slen; return -1;
}
static int esp_crypto_sha1(const unsigned char *input, size_t ilen, unsigned char output[20])
{
    (void)input; (void)ilen; memset(output, 0, 20); return -1;
}
#endif

static void *ws_alloc(size_t sz)
{
#ifdef YAMI_HOST_TEST
    return malloc(sz);
#else
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);
#endif
}

static int set_sock_timeout(int sock, int optname, int timeout_ms)
{
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return setsockopt(sock, SOL_SOCKET, optname, &tv, sizeof(tv));
}

static int send_all(yami_ws_t *ws, const uint8_t *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = esp_tls_conn_write(ws->tls, data + sent, len - sent);
        if (n <= 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int recv_exact(yami_ws_t *ws, uint8_t *buf, size_t len, bool allow_timeout_on_first)
{
    size_t got = 0;
    while (got < len) {
        ssize_t n = esp_tls_conn_read(ws->tls, buf + got, len - got);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (allow_timeout_on_first && got == 0 &&
                (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_TIMEOUT ||
                 (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)))) {
            return 0;
        }
        return -1;
    }
    return 1;
}

static int read_upgrade(
    yami_ws_t *ws,
    char *response_buf,
    size_t response_cap,
    const char *expected_accept,
    int timeout_ms
)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (size_t i = 0; i + 1 < response_cap; i++) {
        int64_t remaining_us = deadline - esp_timer_get_time();
        if (remaining_us <= 0 ||
            set_sock_timeout(ws->sock, SO_RCVTIMEO, (int)((remaining_us + 999) / 1000)) != 0 ||
            esp_tls_conn_read(ws->tls, response_buf + i, 1) != 1 ||
            response_buf[i] == '\0') {
            return -1;
        }
        if (i >= 3 && memcmp(response_buf + i - 3, "\r\n\r\n", 4) == 0) {
            response_buf[i + 1] = '\0';
            return yami_ws_valid_upgrade(response_buf, expected_accept) ? 0 : -1;
        }
    }
    return -1;
}

static int ws_connect_internal(
    yami_ws_t *ws,
    const char *host,
    int port,
    bool secure,
    const char *path_query,
    const char *extra_headers,
    int timeout_ms
)
{
    if (!ws || !host || !host[0] || port <= 0 || port > 65535 || !path_query || path_query[0] != '/') {
        return -1;
    }
    ws->sock = -1;
    ws->connected = false;
    ws->tls = NULL;

    const int io_timeout = timeout_ms > 0 ? timeout_ms : 4000;
    esp_tls_cfg_t cfg = {
        .timeout_ms = io_timeout,
        .is_plain_tcp = !secure,
        .skip_common_name = false,
    };
    if (secure) {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
#else
        return -1;
#endif
    }

    unsigned char nonce[16];
    unsigned char key[25] = {0};
    unsigned char digest[20];
    unsigned char expected_accept[29] = {0};
    char accept_input[80];
    size_t encoded_len = 0;
    esp_fill_random(nonce, sizeof(nonce));
    if (esp_crypto_base64_encode(key, sizeof(key), &encoded_len, nonce, sizeof(nonce)) != 0) {
        return -1;
    }
    int input_len = snprintf(
        accept_input,
        sizeof(accept_input),
        "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
        (const char *)key
    );
    if (input_len < 0 || (size_t)input_len >= sizeof(accept_input) ||
        esp_crypto_sha1((const unsigned char *)accept_input, (size_t)input_len, digest) != 0 ||
        esp_crypto_base64_encode(expected_accept, sizeof(expected_accept), &encoded_len, digest, sizeof(digest)) != 0) {
        return -1;
    }

    char *handshake_buf = (char *)ws_alloc(YAMI_WS_HANDSHAKE_BUF_SIZE);
    if (!handshake_buf) {
        return -1;
    }

    int req_len = yami_ws_build_upgrade_req(
        handshake_buf,
        YAMI_WS_HANDSHAKE_BUF_SIZE,
        host,
        port,
        path_query,
        (const char *)key,
        extra_headers
    );
    if (req_len <= 0) {
        free(handshake_buf);
        return -1;
    }

    ws->tls = esp_tls_init();
    if (!ws->tls) {
        free(handshake_buf);
        return -1;
    }
    if (esp_tls_conn_new_sync(host, (int)strlen(host), port, &cfg, ws->tls) != 1 ||
        esp_tls_get_conn_sockfd(ws->tls, &ws->sock) != ESP_OK || ws->sock < 0) {
        free(handshake_buf);
        yami_ws_close(ws);
        return -1;
    }

    int nodelay = 1;
    (void)setsockopt(ws->sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    if (send_all(ws, (const uint8_t *)handshake_buf, (size_t)req_len) != 0 ||
        read_upgrade(ws, handshake_buf, YAMI_WS_HANDSHAKE_BUF_SIZE, (const char *)expected_accept, io_timeout) != 0) {
        free(handshake_buf);
        yami_ws_close(ws);
        return -1;
    }

    free(handshake_buf);
    ws->connected = true;
    return 0;
}

int yami_ws_connect(yami_ws_t *ws, const char *base_url, const char *path, int timeout_ms)
{
    if (!ws || !base_url || !path || path[0] != '/' || strpbrk(path, " \t\r\n")) {
        return -1;
    }
    ws->sock = -1;
    ws->connected = false;
    ws->tls = NULL;

    char host[128];
    int port = 0;
    bool secure = false;
    if (yami_ws_parse_endpoint(base_url, host, sizeof(host), &port, &secure) != 0) {
        return -1;
    }

    char uid[32] = {0};
    char token[96] = {0};
    yami_nvs_get_hardware_uid(uid, sizeof(uid));
    if (!uid[0] || !yami_nvs_load_device_token(token, sizeof(token)) || strpbrk(token, "\r\n")) {
        return -1;
    }

    char extra[256];
    int elen = snprintf(
        extra,
        sizeof(extra),
        "X-Hardware-Uid: %s\r\nX-Device-Token: %s\r\n",
        uid,
        token
    );
    if (elen <= 0 || (size_t)elen >= sizeof(extra)) {
        return -1;
    }

    return ws_connect_internal(ws, host, port, secure, path, extra, timeout_ms);
}

int yami_ws_connect_url(yami_ws_t *ws, const char *full_url, const char *extra_headers, int timeout_ms)
{
    if (!ws || !full_url) {
        return -1;
    }
    ws->sock = -1;
    ws->connected = false;
    ws->tls = NULL;

    char host[128];
    int port = 0;
    bool secure = false;
    char *path_query = (char *)ws_alloc(YAMI_WS_HANDSHAKE_BUF_SIZE);
    if (!path_query) {
        return -1;
    }

    int rc = -1;
    if (yami_ws_parse_full_url(
            full_url,
            host,
            sizeof(host),
            &port,
            &secure,
            path_query,
            YAMI_WS_HANDSHAKE_BUF_SIZE) == 0) {
        rc = ws_connect_internal(ws, host, port, secure, path_query, extra_headers, timeout_ms);
    }

    free(path_query);
    return rc;
}

static int ws_send_frame(yami_ws_t *ws, uint8_t opcode, const uint8_t *payload, size_t len)
{
    if (!ws || !ws->connected || ws->sock < 0) {
        return -1;
    }

    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80 | (opcode & 0x0F));

    if (len < 126) {
        hdr[hlen++] = (uint8_t)(0x80 | len);
    } else if (len <= 0xFFFF) {
        hdr[hlen++] = (uint8_t)(0x80 | 126);
        hdr[hlen++] = (uint8_t)((len >> 8) & 0xFF);
        hdr[hlen++] = (uint8_t)(len & 0xFF);
    } else {
        hdr[hlen++] = (uint8_t)(0x80 | 127);
        for (int i = 7; i >= 0; i--) {
            hdr[hlen++] = (uint8_t)((i < (int)sizeof(size_t)) ? ((len >> (i * 8)) & 0xFF) : 0);
        }
    }

    uint8_t mask[4];
    esp_fill_random(mask, sizeof(mask));
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;

    if (send_all(ws, hdr, hlen) != 0) {
        ws->connected = false;
        return -1;
    }

    uint8_t tmp[512];
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > sizeof(tmp)) {
            chunk = sizeof(tmp);
        }
        for (size_t i = 0; i < chunk; i++) {
            tmp[i] = payload[off + i] ^ mask[(off + i) & 3];
        }
        if (send_all(ws, tmp, chunk) != 0) {
            ws->connected = false;
            return -1;
        }
        off += chunk;
    }
    return 0;
}

int yami_ws_send_text(yami_ws_t *ws, const char *text)
{
    if (!text) {
        return -1;
    }
    return ws_send_frame(ws, YAMI_WS_OP_TEXT, (const uint8_t *)text, strlen(text));
}

int yami_ws_send_binary(yami_ws_t *ws, const uint8_t *data, size_t len)
{
    if (!data && len > 0) {
        return -1;
    }
    return ws_send_frame(ws, YAMI_WS_OP_BINARY, data, len);
}

static int ws_io_read_exact(void *ctx, uint8_t *buf, size_t len, bool allow_timeout_on_first)
{
    return recv_exact((yami_ws_t *)ctx, buf, len, allow_timeout_on_first);
}

static int ws_io_send_frame(void *ctx, uint8_t opcode, const uint8_t *payload, size_t len)
{
    return ws_send_frame((yami_ws_t *)ctx, opcode, payload, len);
}

int yami_ws_recv_frame(
    yami_ws_t *ws,
    uint8_t *out_opcode,
    uint8_t *buf,
    size_t buf_cap,
    size_t *out_len,
    int timeout_ms
)
{
    if (!ws || !ws->connected || ws->sock < 0 || !out_opcode || !buf || !out_len) {
        return -1;
    }
    (void)set_sock_timeout(ws->sock, SO_RCVTIMEO, timeout_ms > 0 ? timeout_ms : 200);

    const yami_ws_io_t io = {
        .read_exact = ws_io_read_exact,
        .send_frame = ws_io_send_frame,
        .ctx = ws,
    };
    int rc = yami_ws_codec_recv_frame(&io, out_opcode, buf, buf_cap, out_len);
    if (rc < 0) {
        ws->connected = false;
    }
    return rc;
}

void yami_ws_close(yami_ws_t *ws)
{
    if (!ws) {
        return;
    }
    if (ws->tls) {
        if (ws->connected) {
            (void)ws_send_frame(ws, YAMI_WS_OP_CLOSE, NULL, 0);
        }
        esp_tls_conn_destroy(ws->tls);
    }
    ws->tls = NULL;
    ws->sock = -1;
    ws->connected = false;
}
