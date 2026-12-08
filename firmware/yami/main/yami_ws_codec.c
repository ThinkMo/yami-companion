// SPDX-License-Identifier: Apache-2.0
#include "yami_ws_codec.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static bool has_ctl_or_ws(const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p <= 0x20 || *p == 0x7F) {
            return true;
        }
    }
    return false;
}

static bool valid_extra_headers(const char *extra_headers)
{
    if (!extra_headers || !extra_headers[0]) {
        return true;
    }
    if (extra_headers[0] == '\r' || extra_headers[0] == '\n') {
        return false;
    }
    for (const char *p = extra_headers; *p; p++) {
        if (*p == '\r') {
            if (p[1] != '\n') {
                return false;
            }
            /* Reject empty header line (\r\n\r\n) that would terminate headers early */
            if (p[2] == '\r' && p[3] == '\n') {
                return false;
            }
            if (p[2] == '\n') {
                return false;
            }
            p++; /* skip '\n' */
        } else if (*p == '\n') {
            return false;
        } else if ((unsigned char)*p < 0x20 && *p != '\t') {
            return false;
        } else if ((unsigned char)*p == 0x7F) {
            return false;
        }
    }
    return true;
}

static const char *parse_endpoint_internal(
    const char *url,
    char *host,
    size_t host_cap,
    int *port,
    bool *secure
)
{
    if (!url || !host || host_cap == 0 || !port || !secure) {
        return NULL;
    }
    const char *scheme_end = strstr(url, "://");
    if (!scheme_end) {
        return NULL;
    }
    size_t scheme_len = (size_t)(scheme_end - url);
    if ((scheme_len == 5 && !strncasecmp(url, "https", 5)) ||
        (scheme_len == 3 && !strncasecmp(url, "wss", 3))) {
        *secure = true;
        *port = 443;
    } else if ((scheme_len == 4 && !strncasecmp(url, "http", 4)) ||
               (scheme_len == 2 && !strncasecmp(url, "ws", 2))) {
        *secure = false;
        *port = 80;
    } else {
        return NULL;
    }

    const char *start = scheme_end + 3;
    const char *end = start + strcspn(start, "/?#");
    const char *colon = memchr(start, ':', (size_t)(end - start));
    size_t host_len = (size_t)((colon ? colon : end) - start);
    if (!host_len || host_len >= host_cap ||
        strspn(start, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-_") < host_len) {
        return NULL;
    }
    memcpy(host, start, host_len);
    host[host_len] = '\0';

    if (colon) {
        if (colon + 1 >= end) {
            return NULL;
        }
        int parsed_port = 0;
        for (const char *p = colon + 1; p < end; p++) {
            if (*p < '0' || *p > '9') {
                return NULL;
            }
            parsed_port = parsed_port * 10 + (*p - '0');
            if (parsed_port > 65535) {
                return NULL;
            }
        }
        if (parsed_port <= 0) {
            return NULL;
        }
        *port = parsed_port;
    }
    return end;
}

int yami_ws_parse_endpoint(const char *url, char *host, size_t host_cap, int *port, bool *secure)
{
    return parse_endpoint_internal(url, host, host_cap, port, secure) ? 0 : -1;
}

int yami_ws_parse_full_url(
    const char *url,
    char *host,
    size_t host_cap,
    int *port,
    bool *secure,
    char *path_query,
    size_t pq_cap
)
{
    if (!path_query || pq_cap == 0) {
        return -1;
    }
    const char *end = parse_endpoint_internal(url, host, host_cap, port, secure);
    if (!end) {
        return -1;
    }

    if (*end == '\0' || *end == '#') {
        if (pq_cap < 2) {
            return -1;
        }
        path_query[0] = '/';
        path_query[1] = '\0';
        return 0;
    }

    const char *frag = strchr(end, '#');
    size_t raw_len = frag ? (size_t)(frag - end) : strlen(end);
    bool need_leading_slash = (*end == '?');
    size_t total_len = raw_len + (need_leading_slash ? 1U : 0U);
    if (total_len == 0 || total_len >= pq_cap) {
        return -1;
    }

    size_t off = 0;
    if (need_leading_slash) {
        path_query[off++] = '/';
    }
    memcpy(path_query + off, end, raw_len);
    path_query[off + raw_len] = '\0';

    if (has_ctl_or_ws(path_query)) {
        return -1;
    }
    return 0;
}

int yami_ws_build_upgrade_req(
    char *out,
    size_t cap,
    const char *host,
    int port,
    const char *path_query,
    const char *ws_key,
    const char *extra_headers
)
{
    if (!out || cap == 0 || !host || !host[0] || port <= 0 || port > 65535 ||
        !path_query || path_query[0] != '/' || !ws_key || !ws_key[0]) {
        return -1;
    }
    if (has_ctl_or_ws(host) || has_ctl_or_ws(path_query) || has_ctl_or_ws(ws_key) ||
        !valid_extra_headers(extra_headers)) {
        return -1;
    }

    char port_suffix[16] = {0};
    if (port != 80 && port != 443) {
        int pn = snprintf(port_suffix, sizeof(port_suffix), ":%d", port);
        if (pn <= 0 || (size_t)pn >= sizeof(port_suffix)) {
            return -1;
        }
    }

    const char *eh = (extra_headers && extra_headers[0]) ? extra_headers : "";
    size_t eh_len = strlen(eh);
    const char *tail = "\r\n";
    if (eh_len > 0 && !(eh_len >= 2 && eh[eh_len - 2] == '\r' && eh[eh_len - 1] == '\n')) {
        tail = "\r\n\r\n";
    }

    int req_len = snprintf(
        out,
        cap,
        "GET %s HTTP/1.1\r\n"
        "Host: %s%s\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "%s%s",
        path_query,
        host,
        port_suffix,
        ws_key,
        eh,
        tail
    );
    if (req_len <= 0 || (size_t)req_len >= cap) {
        return -1;
    }
    return req_len;
}

static bool header_has_token(const char *value, const char *expected)
{
    size_t expected_len = strlen(expected);
    for (;;) {
        value += strspn(value, " \t");
        const char *separator = strchr(value, ',');
        const char *end = separator ? separator : value + strlen(value);
        while (end > value && (end[-1] == ' ' || end[-1] == '\t')) {
            end--;
        }
        size_t size = (size_t)(end - value);
        if (size == expected_len && !strncasecmp(value, expected, size)) {
            return true;
        }
        if (!separator) {
            return false;
        }
        value = separator + 1;
    }
}

bool yami_ws_valid_upgrade(char *response, const char *expected_accept)
{
    if (!response || !expected_accept || !expected_accept[0]) {
        return false;
    }
    if (strncmp(response, "HTTP/1.1 101", 12) || (response[12] != ' ' && response[12] != '\r')) {
        return false;
    }

    bool upgrade = false;
    bool connection = false;
    bool accepted = false;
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
            if (accepted || strcmp(value, expected_accept) != 0) {
                return false;
            }
            accepted = true;
        } else if (!strcasecmp(line, "Sec-WebSocket-Extensions") ||
                   !strcasecmp(line, "Sec-WebSocket-Protocol")) {
            return false;
        }
        line = next + 2;
    }
    return upgrade && connection && accepted;
}

int yami_ws_codec_recv_frame(
    const yami_ws_io_t *io,
    uint8_t *out_opcode,
    uint8_t *buf,
    size_t buf_cap,
    size_t *out_len
)
{
    if (!io || !io->read_exact || !out_opcode || !out_len || (!buf && buf_cap > 0)) {
        return -1;
    }

    bool in_frag = false;
    uint8_t msg_opcode = 0;
    size_t total = 0;
    int frag_timeouts = 0;

    for (;;) {
        uint8_t h2[2];
        int r = io->read_exact(io->ctx, h2, 2, true);
        if (r == 0) {
            if (!in_frag) {
                return 0; /* idle timeout before message started */
            }
            if (++frag_timeouts > 10) {
                return -1;
            }
            continue;
        }
        if (r < 0) {
            return -1;
        }
        frag_timeouts = 0;

        const bool fin = (h2[0] & 0x80) != 0;
        const uint8_t opcode = h2[0] & 0x0F;
        const bool masked = (h2[1] & 0x80) != 0;
        uint64_t plen = h2[1] & 0x7F;

        if (plen == 126) {
            uint8_t ext[2];
            if (io->read_exact(io->ctx, ext, 2, false) <= 0) {
                return -1;
            }
            plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
        } else if (plen == 127) {
            uint8_t ext[8];
            if (io->read_exact(io->ctx, ext, 8, false) <= 0) {
                return -1;
            }
            plen = 0;
            for (int i = 0; i < 8; i++) {
                plen = (plen << 8) | (uint64_t)ext[i];
            }
        }

        uint8_t mask[4] = {0};
        if (masked && io->read_exact(io->ctx, mask, 4, false) <= 0) {
            return -1;
        }

        /* Control frames (0x8..0xF) may be interleaved between data fragments */
        if ((opcode & 0x08) != 0) {
            if (!fin || plen > 125) {
                return -1;
            }
            uint8_t ctrl[125];
            size_t clen = (size_t)plen;
            if (clen > 0 && io->read_exact(io->ctx, ctrl, clen, false) <= 0) {
                return -1;
            }
            if (masked) {
                for (size_t i = 0; i < clen; i++) {
                    ctrl[i] ^= mask[i & 3];
                }
            }
            if (opcode == YAMI_WS_OP_PING) {
                if (io->send_frame && io->send_frame(io->ctx, YAMI_WS_OP_PONG, ctrl, clen) != 0) {
                    return -1;
                }
                continue;
            }
            if (opcode == YAMI_WS_OP_PONG) {
                continue;
            }
            /* YAMI_WS_OP_CLOSE or unknown control opcode */
            return -1;
        }

        /* Data frames: validate opcode and fragmentation sequence */
        if (opcode != YAMI_WS_OP_CONT && opcode != YAMI_WS_OP_TEXT && opcode != YAMI_WS_OP_BINARY) {
            return -1;
        }
        if (!in_frag) {
            if (opcode == YAMI_WS_OP_CONT) {
                return -1;
            }
            msg_opcode = opcode;
            in_frag = true;
            total = 0;
        } else {
            if (opcode != YAMI_WS_OP_CONT) {
                return -1;
            }
        }

        size_t avail = (total < buf_cap) ? (buf_cap - total) : 0;
        size_t keep = (plen <= (uint64_t)avail) ? (size_t)plen : avail;
        if (keep > 0 && io->read_exact(io->ctx, buf + total, keep, false) <= 0) {
            return -1;
        }
        if (masked) {
            for (size_t i = 0; i < keep; i++) {
                buf[total + i] ^= mask[i & 3];
            }
        }
        total += keep;

        /* Drain any excess bytes beyond buf_cap so frame alignment stays intact */
        uint64_t remain = plen - (uint64_t)keep;
        uint8_t discard[256];
        while (remain > 0) {
            size_t step = (remain > sizeof(discard)) ? sizeof(discard) : (size_t)remain;
            if (io->read_exact(io->ctx, discard, step, false) <= 0) {
                return -1;
            }
            remain -= step;
        }

        if (fin) {
            *out_opcode = msg_opcode;
            *out_len = total;
            return 1;
        }
    }
}
