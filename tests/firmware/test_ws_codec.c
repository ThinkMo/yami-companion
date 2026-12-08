// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "yami_ws_codec.h"

typedef struct {
    const uint8_t *rx;
    size_t rx_len;
    size_t rx_pos;
    size_t max_chunk; /* simulate partial socket reads */

    uint8_t tx_opcodes[8];
    uint8_t tx_payloads[8][128];
    size_t tx_lens[8];
    size_t tx_count;
} mock_ws_io_t;

static int mock_read_exact(void *ctx, uint8_t *buf, size_t len, bool allow_timeout_on_first)
{
    mock_ws_io_t *m = (mock_ws_io_t *)ctx;
    if (m->rx_pos >= m->rx_len) {
        return allow_timeout_on_first ? 0 : -1;
    }
    if (m->rx_pos + len > m->rx_len) {
        return -1;
    }
    size_t got = 0;
    while (got < len) {
        size_t step = len - got;
        if (m->max_chunk > 0 && step > m->max_chunk) {
            step = m->max_chunk;
        }
        memcpy(buf + got, m->rx + m->rx_pos, step);
        m->rx_pos += step;
        got += step;
    }
    return 1;
}

static int mock_send_frame(void *ctx, uint8_t opcode, const uint8_t *payload, size_t len)
{
    mock_ws_io_t *m = (mock_ws_io_t *)ctx;
    if (m->tx_count >= 8 || len > sizeof(m->tx_payloads[0])) {
        return -1;
    }
    size_t idx = m->tx_count++;
    m->tx_opcodes[idx] = opcode;
    m->tx_lens[idx] = len;
    if (len > 0 && payload) {
        memcpy(m->tx_payloads[idx], payload, len);
    }
    return 0;
}

static size_t append_ws_frame(
    uint8_t *dst,
    size_t cap,
    size_t off,
    bool fin,
    uint8_t opcode,
    bool masked,
    const uint8_t mask[4],
    const uint8_t *payload,
    size_t len
)
{
    assert(off + 2 <= cap);
    dst[off++] = (uint8_t)((fin ? 0x80 : 0x00) | (opcode & 0x0F));
    uint8_t mask_bit = masked ? 0x80 : 0x00;
    if (len < 126) {
        dst[off++] = (uint8_t)(mask_bit | len);
    } else if (len <= 0xFFFF) {
        assert(off + 3 <= cap);
        dst[off++] = (uint8_t)(mask_bit | 126);
        dst[off++] = (uint8_t)((len >> 8) & 0xFF);
        dst[off++] = (uint8_t)(len & 0xFF);
    } else {
        assert(0 && "unused 64-bit length in unit test");
    }
    if (masked) {
        assert(off + 4 <= cap);
        memcpy(dst + off, mask, 4);
        off += 4;
    }
    assert(off + len <= cap);
    for (size_t i = 0; i < len; i++) {
        dst[off + i] = masked ? (uint8_t)(payload[i] ^ mask[i & 3]) : payload[i];
    }
    return off + len;
}

static void test_parse_full_url_dingtalk_and_variants(void)
{
    char host[128] = {0};
    char pq[512] = {0};
    int port = 0;
    bool secure = false;

    int rc = yami_ws_parse_full_url(
        "wss://wss-open-connection.dingtalk.com:443/connect?ticket=abc%2B123&x=1",
        host,
        sizeof(host),
        &port,
        &secure,
        pq,
        sizeof(pq)
    );
    assert(rc == 0);
    assert(strcmp(host, "wss-open-connection.dingtalk.com") == 0);
    assert(port == 443);
    assert(secure == true);
    assert(strcmp(pq, "/connect?ticket=abc%2B123&x=1") == 0);

    rc = yami_ws_parse_full_url(
        "wss://tts.cloud.tencent.com/stream_ws?Action=TextToStreamAudioWS&Signature=xyz%3D",
        host,
        sizeof(host),
        &port,
        &secure,
        pq,
        sizeof(pq)
    );
    assert(rc == 0);
    assert(strcmp(host, "tts.cloud.tencent.com") == 0);
    assert(port == 443);
    assert(secure == true);
    assert(strcmp(pq, "/stream_ws?Action=TextToStreamAudioWS&Signature=xyz%3D") == 0);

    rc = yami_ws_parse_full_url(
        "http://192.168.2.105:8000",
        host,
        sizeof(host),
        &port,
        &secure,
        pq,
        sizeof(pq)
    );
    assert(rc == 0);
    assert(strcmp(host, "192.168.2.105") == 0);
    assert(port == 8000);
    assert(secure == false);
    assert(strcmp(pq, "/") == 0);

    rc = yami_ws_parse_full_url(
        "ws://example.com?token=1#ignore_frag",
        host,
        sizeof(host),
        &port,
        &secure,
        pq,
        sizeof(pq)
    );
    assert(rc == 0);
    assert(strcmp(host, "example.com") == 0);
    assert(port == 80);
    assert(secure == false);
    assert(strcmp(pq, "/?token=1") == 0);

    /* Error cases */
    assert(yami_ws_parse_full_url("ftp://example.com/a", host, sizeof(host), &port, &secure, pq, sizeof(pq)) == -1);
    assert(yami_ws_parse_full_url("wss:///connect", host, sizeof(host), &port, &secure, pq, sizeof(pq)) == -1);
    assert(yami_ws_parse_full_url("wss://example.com:70000/a", host, sizeof(host), &port, &secure, pq, sizeof(pq)) == -1);
    assert(yami_ws_parse_full_url("wss://example.com:0/a", host, sizeof(host), &port, &secure, pq, sizeof(pq)) == -1);
    assert(yami_ws_parse_full_url("wss://example.com/a b", host, sizeof(host), &port, &secure, pq, sizeof(pq)) == -1);
    assert(yami_ws_parse_full_url("wss://example.com/abcdef", host, sizeof(host), &port, &secure, pq, 4) == -1);
    assert(yami_ws_parse_full_url(NULL, host, sizeof(host), &port, &secure, pq, sizeof(pq)) == -1);
    assert(yami_ws_parse_full_url("wss://example.com/a", host, sizeof(host), &port, &secure, NULL, 0) == -1);
}

static void test_build_upgrade_req_long_tencent_query(void)
{
    char long_pq[1280];
    const char *prefix = "/stream_ws?Action=TextToStreamAudioWS&AppId=1250000000&Codec=pcm&SampleRate=16000&SecretId=AKIDTEST";
    size_t pos = (size_t)snprintf(long_pq, sizeof(long_pq), "%s", prefix);
    assert(pos == strlen(prefix));
    while (pos < 1120) {
        int n = snprintf(long_pq + pos, sizeof(long_pq) - pos, "&PadParam%02zu=0123456789ABCDEF", pos % 100);
        assert(n > 0);
        pos += (size_t)n;
    }
    assert(pos >= 1100 && pos < sizeof(long_pq));

    char *req = (char *)malloc(2048);
    assert(req != NULL);

    int req_len = yami_ws_build_upgrade_req(
        req,
        2048,
        "tts.cloud.tencent.com",
        443,
        long_pq,
        "dGhlIHNhbXBsZSBub25jZQ==",
        "Authorization: Bearer key\r\n"
    );
    assert(req_len > 1200 && req_len < 2048);
    assert((size_t)req_len == strlen(req));
    assert(strncmp(req, "GET /stream_ws?", 15) == 0);
    assert(strstr(req, long_pq) != NULL);
    assert(strstr(req, "\r\nHost: tts.cloud.tencent.com\r\n") != NULL);
    assert(strstr(req, "\r\nUpgrade: websocket\r\n") != NULL);
    assert(strstr(req, "\r\nConnection: Upgrade\r\n") != NULL);
    assert(strstr(req, "\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n") != NULL);
    assert(strstr(req, "\r\nSec-WebSocket-Version: 13\r\n") != NULL);
    assert(strstr(req, "\r\nAuthorization: Bearer key\r\n\r\n") != NULL);
    assert(strcmp(req + req_len - 4, "\r\n\r\n") == 0);

    /* Non-default port includes :port in Host header, NULL extra_headers works */
    int req2_len = yami_ws_build_upgrade_req(
        req,
        2048,
        "192.168.2.105",
        8000,
        "/v1/ws/voice",
        "dGhlIHNhbXBsZSBub25jZQ==",
        NULL
    );
    assert(req2_len > 0 && req2_len < 2048);
    assert(strstr(req, "\r\nHost: 192.168.2.105:8000\r\n") != NULL);
    assert(strcmp(req + req2_len - 4, "\r\n\r\n") == 0);

    /* Truncation / injection rejection */
    assert(yami_ws_build_upgrade_req(req, 512, "tts.cloud.tencent.com", 443, long_pq, "dGhlIHNhbXBsZSBub25jZQ==", NULL) == -1);
    assert(yami_ws_build_upgrade_req(req, 2048, "tts.cloud.tencent.com", 443, "/bad\r\npath", "dGhlIHNhbXBsZSBub25jZQ==", NULL) == -1);
    assert(yami_ws_build_upgrade_req(req, 2048, "tts.cloud.tencent.com", 443, "/ok", "dGhlIHNhbXBsZSBub25jZQ==", "X-A: 1\r\n\r\n") == -1);

    free(req);
}

static void test_valid_upgrade(void)
{
    char ok[] =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: keep-alive, Upgrade\r\n"
        "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
        "\r\n";
    assert(yami_ws_valid_upgrade(ok, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == true);

    char bad_key[] =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: wrong==\r\n"
        "\r\n";
    assert(yami_ws_valid_upgrade(bad_key, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == false);

    char bad_ext[] =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
        "Sec-WebSocket-Extensions: permessage-deflate\r\n"
        "\r\n";
    assert(yami_ws_valid_upgrade(bad_ext, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == false);
}

static void test_fragment_reassembly_with_interleaved_ping(void)
{
    uint8_t expected[300];
    const char *hdr = "{\"type\":\"delta\",\"text\":\"";
    size_t hlen = strlen(hdr);
    memcpy(expected, hdr, hlen);
    for (size_t i = hlen; i < 298; i++) {
        expected[i] = (uint8_t)('a' + (i % 26));
    }
    expected[298] = '"';
    expected[299] = '}';

    uint8_t wire[1024];
    size_t wlen = 0;
    const uint8_t mask0[4] = {0};
    const uint8_t ping_payload[6] = {'h', 'b', '-', '1', '2', '3'};

    /* Fragment 1: FIN=0, op=1 (100 bytes) */
    wlen = append_ws_frame(wire, sizeof(wire), wlen, false, YAMI_WS_OP_TEXT, false, mask0, expected, 100);
    /* Interleaved PING: FIN=1, op=9 (6 bytes) */
    wlen = append_ws_frame(wire, sizeof(wire), wlen, true, YAMI_WS_OP_PING, false, mask0, ping_payload, sizeof(ping_payload));
    /* Fragment 2: FIN=0, op=0 (100 bytes) */
    wlen = append_ws_frame(wire, sizeof(wire), wlen, false, YAMI_WS_OP_CONT, false, mask0, expected + 100, 100);
    /* Fragment 3: FIN=1, op=0 (100 bytes) */
    wlen = append_ws_frame(wire, sizeof(wire), wlen, true, YAMI_WS_OP_CONT, false, mask0, expected + 200, 100);

    mock_ws_io_t mock = {
        .rx = wire,
        .rx_len = wlen,
        .rx_pos = 0,
        .max_chunk = 7, /* stress partial reads across headers & payload */
    };
    yami_ws_io_t io = {
        .read_exact = mock_read_exact,
        .send_frame = mock_send_frame,
        .ctx = &mock,
    };

    uint8_t out_op = 0;
    uint8_t out_buf[512] = {0};
    size_t out_len = 0;

    int rc = yami_ws_codec_recv_frame(&io, &out_op, out_buf, sizeof(out_buf), &out_len);
    assert(rc == 1);
    assert(out_op == YAMI_WS_OP_TEXT);
    assert(out_len == 300);
    assert(memcmp(out_buf, expected, 300) == 0);

    assert(mock.tx_count == 1);
    assert(mock.tx_opcodes[0] == YAMI_WS_OP_PONG);
    assert(mock.tx_lens[0] == sizeof(ping_payload));
    assert(memcmp(mock.tx_payloads[0], ping_payload, sizeof(ping_payload)) == 0);
    assert(mock.rx_pos == mock.rx_len);

    /* Next call at EOF/timeout returns 0 */
    rc = yami_ws_codec_recv_frame(&io, &out_op, out_buf, sizeof(out_buf), &out_len);
    assert(rc == 0);
}

static void test_fragment_protocol_errors_and_drain(void)
{
    uint8_t wire[512];
    const uint8_t mask0[4] = {0};
    const uint8_t mask_k[4] = {0x12, 0x34, 0x56, 0x78};

    /* 1. Unexpected continuation frame when not in fragmented message -> -1 */
    size_t wlen = append_ws_frame(wire, sizeof(wire), 0, true, YAMI_WS_OP_CONT, false, mask0, (const uint8_t *)"abc", 3);
    mock_ws_io_t m1 = {.rx = wire, .rx_len = wlen};
    yami_ws_io_t io1 = {.read_exact = mock_read_exact, .send_frame = mock_send_frame, .ctx = &m1};
    uint8_t op = 0, buf[64];
    size_t len = 0;
    assert(yami_ws_codec_recv_frame(&io1, &op, buf, sizeof(buf), &len) == -1);

    /* 2. Fragmented PING (FIN=0, op=9) -> -1 */
    wlen = append_ws_frame(wire, sizeof(wire), 0, false, YAMI_WS_OP_PING, false, mask0, (const uint8_t *)"hi", 2);
    mock_ws_io_t m2 = {.rx = wire, .rx_len = wlen};
    yami_ws_io_t io2 = {.read_exact = mock_read_exact, .send_frame = mock_send_frame, .ctx = &m2};
    assert(yami_ws_codec_recv_frame(&io2, &op, buf, sizeof(buf), &len) == -1);

    /* 3. Drain excess bytes beyond buf_cap across fragments without losing next frame alignment */
    uint8_t big1[150];
    memset(big1, 'A', sizeof(big1));
    const uint8_t next_msg[] = "OK";
    wlen = 0;
    wlen = append_ws_frame(wire, sizeof(wire), wlen, false, YAMI_WS_OP_BINARY, true, mask_k, big1, 100);
    wlen = append_ws_frame(wire, sizeof(wire), wlen, true, YAMI_WS_OP_CONT, false, mask0, big1 + 100, 50);
    wlen = append_ws_frame(wire, sizeof(wire), wlen, true, YAMI_WS_OP_TEXT, false, mask0, next_msg, 2);

    mock_ws_io_t m3 = {.rx = wire, .rx_len = wlen};
    yami_ws_io_t io3 = {.read_exact = mock_read_exact, .send_frame = mock_send_frame, .ctx = &m3};
    assert(yami_ws_codec_recv_frame(&io3, &op, buf, 32, &len) == 1);
    assert(op == YAMI_WS_OP_BINARY);
    assert(len == 32);
    for (size_t i = 0; i < 32; i++) {
        assert(buf[i] == 'A');
    }
    assert(yami_ws_codec_recv_frame(&io3, &op, buf, sizeof(buf), &len) == 1);
    assert(op == YAMI_WS_OP_TEXT);
    assert(len == 2);
    assert(memcmp(buf, "OK", 2) == 0);
}

int main(void)
{
    test_parse_full_url_dingtalk_and_variants();
    test_build_upgrade_req_long_tencent_query();
    test_valid_upgrade();
    test_fragment_reassembly_with_interleaved_ping();
    test_fragment_protocol_errors_and_drain();
    printf("test_ws_codec: ALL PASSED\n");
    return 0;
}
