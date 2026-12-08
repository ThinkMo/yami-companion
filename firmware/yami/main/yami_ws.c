// SPDX-License-Identifier: Apache-2.0
#include "yami_ws.h"
#include "yami_nvs.h"

#include "esp_tls.h"
#include "esp_tls_crypto.h"
#include "esp_random.h"
#include "esp_timer.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>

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

static int parse_endpoint(const char *url, char *host, size_t host_cap, int *port, bool *secure)
{
    const char *scheme_end = strstr(url, "://");
    if (!scheme_end) {
        return -1;
    }
    size_t scheme_len = scheme_end - url;
    if ((scheme_len == 5 && !strncasecmp(url, "https", 5)) ||
        (scheme_len == 3 && !strncasecmp(url, "wss", 3))) {
        *secure = true;
        *port = 443;
    } else if ((scheme_len == 4 && !strncasecmp(url, "http", 4)) ||
               (scheme_len == 2 && !strncasecmp(url, "ws", 2))) {
        *secure = false;
        *port = 80;
    } else {
        return -1;
    }

    const char *start = scheme_end + 3;
    const char *end = start + strcspn(start, "/?#");
    const char *colon = memchr(start, ':', end - start);
    size_t host_len = (colon ? colon : end) - start;
    if (!host_len || host_len >= host_cap ||
        strspn(start, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-_") < host_len) {
        return -1;
    }
    memcpy(host, start, host_len);
    host[host_len] = '\0';
    if (colon) {
        *port = 0;
        for (const char *p = colon + 1; p < end; p++) {
            if (*p < '0' || *p > '9') {
                return -1;
            }
            *port = *port * 10 + (*p - '0');
            if (*port > 65535) {
                return -1;
            }
        }
        if (!*port) {
            return -1;
        }
    }
    return 0;
}

static bool header_has_token(const char *value, const char *expected)
{
    for (;;) {
        value += strspn(value, " \t");
        const char *separator = strchr(value, ',');
        const char *end = separator ? separator : value + strlen(value);
        while (end > value && (end[-1] == ' ' || end[-1] == '\t')) {
            end--;
        }
        size_t size = end - value;
        if (size == strlen(expected) && !strncasecmp(value, expected, size)) {
            return true;
        }
        if (!separator) {
            return false;
        }
        value = separator + 1;
    }
}

static bool valid_upgrade(char *response, const char *expected_accept)
{
    if (strncmp(response, "HTTP/1.1 101", 12) || (response[12] != ' ' && response[12] != '\r')) {
        return false;
    }

    bool upgrade = false, connection = false, accepted = false;
    char *line = strstr(response, "\r\n");
    if (!line) {
        return false;
    }
    line += 2;
    while (strncmp(line, "\r\n", 2) != 0) {
        char *next = strstr(line, "\r\n");
        if (!next) {
            return false;
        }
        *next = '\0';
        char *value = strchr(line, ':');
        if (!value) {
            return false;
        }
        *value++ = '\0';
        value += strspn(value, " \t");
        char *end = next;
        while (end > value && (end[-1] == ' ' || end[-1] == '\t')) {
            *--end = '\0';
        }
        if (!strcasecmp(line, "Upgrade")) {
            upgrade |= header_has_token(value, "websocket");
        } else if (!strcasecmp(line, "Connection")) {
            connection |= header_has_token(value, "upgrade");
        } else if (!strcasecmp(line, "Sec-WebSocket-Accept")) {
            if (accepted || strcmp(value, expected_accept)) {
                return false;
            }
            accepted = true;
        } else if (!strcasecmp(line, "Sec-WebSocket-Extensions") || !strcasecmp(line, "Sec-WebSocket-Protocol")) {
            return false;
        }
        line = next + 2;
    }
    return upgrade && connection && accepted;
}

static int read_upgrade(yami_ws_t *ws, const char *expected_accept, int timeout_ms)
{
    char response[1024];
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (size_t i = 0; i + 1 < sizeof(response); i++) {
        int64_t remaining_us = deadline - esp_timer_get_time();
        if (remaining_us <= 0 || set_sock_timeout(ws->sock, SO_RCVTIMEO, (remaining_us + 999) / 1000) != 0 ||
                esp_tls_conn_read(ws->tls, response + i, 1) != 1 || response[i] == '\0') {
            return -1;
        }
        if (i >= 3 && memcmp(response + i - 3, "\r\n\r\n", 4) == 0) {
            response[i + 1] = '\0';
            return valid_upgrade(response, expected_accept) ? 0 : -1;
        }
    }
    return -1;
}

int yami_ws_connect(yami_ws_t *ws, const char *base_url, const char *path, int timeout_ms)
{
    if (!ws || !base_url || !path || path[0] != '/' || strpbrk(path, " \t\r\n")) {
        return -1;
    }
    ws->sock = -1;
    ws->connected = false;
    ws->tls = NULL;

    char host[96];
    int port;
    bool secure;
    if (parse_endpoint(base_url, host, sizeof(host), &port, &secure) != 0) {
        return -1;
    }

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

    char uid[32] = {0};
    char token[96] = {0};
    yami_nvs_get_hardware_uid(uid, sizeof(uid));
    if (!uid[0] || !yami_nvs_load_device_token(token, sizeof(token)) || strpbrk(token, "\r\n")) {
        return -1;
    }

    unsigned char nonce[16], key[25] = {0}, digest[20], expected_accept[29] = {0};
    unsigned char accept_input[61];
    size_t encoded_len;
    esp_fill_random(nonce, sizeof(nonce));
    if (esp_crypto_base64_encode(key, sizeof(key), &encoded_len, nonce, sizeof(nonce)) != 0) {
        return -1;
    }
    int input_len = snprintf((char *)accept_input, sizeof(accept_input), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    if (input_len < 0 || (size_t)input_len >= sizeof(accept_input) ||
        esp_crypto_sha1(accept_input, input_len, digest) != 0 ||
        esp_crypto_base64_encode(expected_accept, sizeof(expected_accept), &encoded_len, digest, sizeof(digest)) != 0) {
        return -1;
    }
    char req[512];
    int req_len = snprintf(
        req,
        sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "X-Hardware-Uid: %s\r\nX-Device-Token: %s\r\n\r\n",
        path,
        host,
        port,
        key,
        uid,
        token
    );
    if (req_len <= 0 || (size_t)req_len >= sizeof(req)) {
        return -1;
    }

    ws->tls = esp_tls_init();
    if (!ws->tls) {
        return -1;
    }
    if (esp_tls_conn_new_sync(host, strlen(host), port, &cfg, ws->tls) != 1 ||
        esp_tls_get_conn_sockfd(ws->tls, &ws->sock) != ESP_OK || ws->sock < 0) {
        yami_ws_close(ws);
        return -1;
    }

    int nodelay = 1;
    (void)setsockopt(ws->sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    if (send_all(ws, (const uint8_t *)req, (size_t)req_len) != 0 ||
        read_upgrade(ws, (const char *)expected_accept, io_timeout) != 0) {
        yami_ws_close(ws);
        return -1;
    }

    ws->connected = true;
    return 0;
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

    for (;;) {
        uint8_t h2[2];
        int r = recv_exact(ws, h2, 2, true);
        if (r == 0) {
            return 0; /* timeout */
        }
        if (r < 0) {
            ws->connected = false;
            return -1;
        }

        const uint8_t opcode = h2[0] & 0x0F;
        const bool masked = (h2[1] & 0x80) != 0;
        uint64_t plen = h2[1] & 0x7F;

        if (plen == 126) {
            uint8_t ext[2];
            if (recv_exact(ws, ext, 2, false) <= 0) {
                ws->connected = false;
                return -1;
            }
            plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
        } else if (plen == 127) {
            uint8_t ext[8];
            if (recv_exact(ws, ext, 8, false) <= 0) {
                ws->connected = false;
                return -1;
            }
            plen = 0;
            for (int i = 0; i < 8; i++) {
                plen = (plen << 8) | (uint64_t)ext[i];
            }
        }

        uint8_t mask[4] = {0};
        if (masked && recv_exact(ws, mask, 4, false) <= 0) {
            ws->connected = false;
            return -1;
        }

        const size_t keep = (plen <= (uint64_t)buf_cap) ? (size_t)plen : buf_cap;
        if (keep > 0 && recv_exact(ws, buf, keep, false) <= 0) {
            ws->connected = false;
            return -1;
        }
        if (masked) {
            for (size_t i = 0; i < keep; i++) {
                buf[i] ^= mask[i & 3];
            }
        }

        /* Drain any excess bytes beyond buf_cap so frame alignment stays intact */
        uint64_t remain = plen - (uint64_t)keep;
        uint8_t discard[256];
        while (remain > 0) {
            size_t step = (remain > sizeof(discard)) ? sizeof(discard) : (size_t)remain;
            if (recv_exact(ws, discard, step, false) <= 0) {
                ws->connected = false;
                return -1;
            }
            remain -= step;
        }

        if (opcode == YAMI_WS_OP_PING) {
            (void)ws_send_frame(ws, YAMI_WS_OP_PONG, buf, keep);
            continue;
        }
        if (opcode == YAMI_WS_OP_CLOSE) {
            ws->connected = false;
            return -1;
        }

        *out_opcode = opcode;
        *out_len = keep;
        return 1;
    }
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
