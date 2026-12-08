// SPDX-License-Identifier: Apache-2.0
#include "yami_cloud_tc3_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef YAMI_HOST_TEST
#include "esp_heap_caps.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#if defined(MBEDTLS_MAJOR_VERSION) && (MBEDTLS_MAJOR_VERSION >= 4)
#include "psa/crypto.h"
#endif
#endif

static const char k_b64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static const char k_hex_lower[] = "0123456789abcdef";
static const char k_hex_upper[] = "0123456789ABCDEF";

static void *tc_core_alloc(size_t sz)
{
#ifdef YAMI_HOST_TEST
    return malloc(sz);
#else
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);
#endif
}

static void *tc_core_realloc(void *ptr, size_t sz)
{
#ifdef YAMI_HOST_TEST
    return realloc(ptr, sz);
#else
    void *p = heap_caps_realloc(ptr, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : realloc(ptr, sz);
#endif
}

/* ---------------- SHA-256 & HMAC-SHA256 ---------------- */

#ifdef YAMI_HOST_TEST

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} tc_sha256_ctx_t;

static const uint32_t k_sha256_k[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

static inline uint32_t sha_rotr(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32U - n));
}

static void tc_sha256_transform(tc_sha256_ctx_t *ctx, const uint8_t block[64])
{
    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; i++, j += 4) {
        m[i] = ((uint32_t)block[j] << 24) | ((uint32_t)block[j + 1] << 16) |
               ((uint32_t)block[j + 2] << 8) | (uint32_t)block[j + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sha_rotr(m[i - 15], 7U) ^ sha_rotr(m[i - 15], 18U) ^ (m[i - 15] >> 3);
        uint32_t s1 = sha_rotr(m[i - 2], 17U) ^ sha_rotr(m[i - 2], 19U) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = sha_rotr(e, 6U) ^ sha_rotr(e, 11U) ^ sha_rotr(e, 25U);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + k_sha256_k[i] + m[i];
        uint32_t S0 = sha_rotr(a, 2U) ^ sha_rotr(a, 13U) ^ sha_rotr(a, 22U);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void tc_sha256_init(tc_sha256_ctx_t *ctx)
{
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667U;
    ctx->state[1] = 0xbb67ae85U;
    ctx->state[2] = 0x3c6ef372U;
    ctx->state[3] = 0xa54ff53aU;
    ctx->state[4] = 0x510e527fU;
    ctx->state[5] = 0x9b05688cU;
    ctx->state[6] = 0x1f83d9abU;
    ctx->state[7] = 0x5be0cd19U;
}

static void tc_sha256_update(tc_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64U) {
            tc_sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512ULL;
            ctx->datalen = 0;
        }
    }
}

static void tc_sha256_final(tc_sha256_ctx_t *ctx, uint8_t hash[32])
{
    size_t i = ctx->datalen;
    if (ctx->datalen < 56U) {
        ctx->data[i++] = 0x80U;
        while (i < 56U) {
            ctx->data[i++] = 0x00U;
        }
    } else {
        ctx->data[i++] = 0x80U;
        while (i < 64U) {
            ctx->data[i++] = 0x00U;
        }
        tc_sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56U);
    }

    ctx->bitlen += (uint64_t)ctx->datalen * 8ULL;
    for (int b = 0; b < 8; b++) {
        ctx->data[63 - b] = (uint8_t)((ctx->bitlen >> (b * 8)) & 0xFFU);
    }
    tc_sha256_transform(ctx, ctx->data);

    for (int w = 0; w < 8; w++) {
        hash[w * 4 + 0] = (uint8_t)((ctx->state[w] >> 24) & 0xFFU);
        hash[w * 4 + 1] = (uint8_t)((ctx->state[w] >> 16) & 0xFFU);
        hash[w * 4 + 2] = (uint8_t)((ctx->state[w] >> 8) & 0xFFU);
        hash[w * 4 + 3] = (uint8_t)(ctx->state[w] & 0xFFU);
    }
}

typedef struct {
    tc_sha256_ctx_t inner;
} tc_hash_ctx_t;

static esp_err_t tc_hash_init(tc_hash_ctx_t *ctx)
{
    if (!ctx) {
        return ESP_ERR_INVALID_ARG;
    }
    tc_sha256_init(&ctx->inner);
    return ESP_OK;
}

static esp_err_t tc_hash_update(tc_hash_ctx_t *ctx, const uint8_t *data, size_t len)
{
    if (!ctx) {
        return ESP_ERR_INVALID_ARG;
    }
    if (data && len > 0U) {
        tc_sha256_update(&ctx->inner, data, len);
    }
    return ESP_OK;
}

static esp_err_t tc_hash_final(tc_hash_ctx_t *ctx, uint8_t out[32])
{
    if (!ctx || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    tc_sha256_final(&ctx->inner, out);
    return ESP_OK;
}

static void tc_hash_free(tc_hash_ctx_t *ctx)
{
    (void)ctx;
}

#else /* !YAMI_HOST_TEST (ESP-IDF software SHA-256 via mbedtls_md pure digest API) */

static void tc_ensure_crypto_init(void)
{
#if defined(MBEDTLS_MAJOR_VERSION) && (MBEDTLS_MAJOR_VERSION >= 4)
    (void)psa_crypto_init();
#endif
}

typedef struct {
    mbedtls_md_context_t md;
    bool initialized;
} tc_hash_ctx_t;

static esp_err_t tc_hash_init(tc_hash_ctx_t *ctx)
{
    if (!ctx) {
        return ESP_ERR_INVALID_ARG;
    }
    tc_ensure_crypto_init();
    mbedtls_md_init(&ctx->md);
    ctx->initialized = true;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!info) {
        mbedtls_md_free(&ctx->md);
        ctx->initialized = false;
        return ESP_FAIL;
    }
    if (mbedtls_md_setup(&ctx->md, info, 0) != 0) {
        mbedtls_md_free(&ctx->md);
        ctx->initialized = false;
        return ESP_FAIL;
    }
    if (mbedtls_md_starts(&ctx->md) != 0) {
        mbedtls_md_free(&ctx->md);
        ctx->initialized = false;
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t tc_hash_update(tc_hash_ctx_t *ctx, const uint8_t *data, size_t len)
{
    if (!ctx || !ctx->initialized) {
        return ESP_ERR_INVALID_ARG;
    }
    if (data && len > 0U) {
        if (mbedtls_md_update(&ctx->md, data, len) != 0) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

static esp_err_t tc_hash_final(tc_hash_ctx_t *ctx, uint8_t out[32])
{
    if (!ctx || !ctx->initialized || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    return mbedtls_md_finish(&ctx->md, out) == 0 ? ESP_OK : ESP_FAIL;
}

static void tc_hash_free(tc_hash_ctx_t *ctx)
{
    if (ctx && ctx->initialized) {
        mbedtls_md_free(&ctx->md);
        ctx->initialized = false;
    }
}

#endif /* YAMI_HOST_TEST */

static esp_err_t tc_sha256(const uint8_t *in, size_t len, uint8_t out[32])
{
    tc_hash_ctx_t ctx;
    esp_err_t err = tc_hash_init(&ctx);
    if (err != ESP_OK) {
        return err;
    }
    if (in && len > 0U) {
        err = tc_hash_update(&ctx, in, len);
    }
    if (err == ESP_OK) {
        err = tc_hash_final(&ctx, out);
    }
    tc_hash_free(&ctx);
    return err;
}

static esp_err_t tc_hmac_sha256(
    const uint8_t *key,
    size_t key_len,
    const uint8_t *msg,
    size_t msg_len,
    uint8_t out[32]
)
{
    uint8_t k_pad[64];
    memset(k_pad, 0, sizeof(k_pad));
    if (key && key_len > 64U) {
        esp_err_t kerr = tc_sha256(key, key_len, k_pad);
        if (kerr != ESP_OK) {
            return kerr;
        }
    } else if (key && key_len > 0U) {
        memcpy(k_pad, key, key_len);
    }

    uint8_t ipad[64];
    uint8_t opad[64];
    for (size_t i = 0; i < 64U; i++) {
        ipad[i] = k_pad[i] ^ 0x36U;
        opad[i] = k_pad[i] ^ 0x5cU;
    }

    uint8_t inner_hash[32];
    tc_hash_ctx_t ctx;
    esp_err_t err = tc_hash_init(&ctx);
    if (err != ESP_OK) {
        return err;
    }
    err = tc_hash_update(&ctx, ipad, sizeof(ipad));
    if (err == ESP_OK && msg && msg_len > 0U) {
        err = tc_hash_update(&ctx, msg, msg_len);
    }
    if (err == ESP_OK) {
        err = tc_hash_final(&ctx, inner_hash);
    }
    tc_hash_free(&ctx);
    if (err != ESP_OK) {
        return err;
    }

    err = tc_hash_init(&ctx);
    if (err != ESP_OK) {
        return err;
    }
    err = tc_hash_update(&ctx, opad, sizeof(opad));
    if (err == ESP_OK) {
        err = tc_hash_update(&ctx, inner_hash, sizeof(inner_hash));
    }
    if (err == ESP_OK) {
        err = tc_hash_final(&ctx, out);
    }
    tc_hash_free(&ctx);
    return err;
}

static void bytes_to_hex_lower(const uint8_t *in, size_t len, char *out)
{
    for (size_t i = 0; i < len; i++) {
        out[i * 2 + 0] = k_hex_lower[(in[i] >> 4) & 0x0FU];
        out[i * 2 + 1] = k_hex_lower[in[i] & 0x0FU];
    }
    out[len * 2] = '\0';
}

/* ---------------- Base64 (one-shot & streaming) ---------------- */

void yami_tc_b64_stream_init(yami_tc_b64_stream_t *st, char *dst, size_t cap)
{
    if (!st) {
        return;
    }
    st->dst = dst;
    st->cap = cap;
    st->len = 0;
    st->rem_len = 0;
    if (dst && cap > 0) {
        dst[0] = '\0';
    }
}

static esp_err_t b64_emit_triplet(yami_tc_b64_stream_t *st, const uint8_t b[3])
{
    if (!st->dst || st->len + 4U >= st->cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint32_t v = ((uint32_t)b[0] << 16) | ((uint32_t)b[1] << 8) | (uint32_t)b[2];
    st->dst[st->len++] = k_b64_alphabet[(v >> 18) & 0x3FU];
    st->dst[st->len++] = k_b64_alphabet[(v >> 12) & 0x3FU];
    st->dst[st->len++] = k_b64_alphabet[(v >> 6) & 0x3FU];
    st->dst[st->len++] = k_b64_alphabet[v & 0x3FU];
    return ESP_OK;
}

esp_err_t yami_tc_b64_stream_update(yami_tc_b64_stream_t *st, const uint8_t *data, size_t len)
{
    if (!st || !st->dst || (!data && len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t idx = 0;
    if (st->rem_len > 0) {
        while (idx < len && st->rem_len < 3U) {
            st->rem[st->rem_len++] = data[idx++];
        }
        if (st->rem_len == 3U) {
            esp_err_t err = b64_emit_triplet(st, st->rem);
            if (err != ESP_OK) {
                return err;
            }
            st->rem_len = 0;
        }
    }
    while (idx + 3U <= len) {
        esp_err_t err = b64_emit_triplet(st, data + idx);
        if (err != ESP_OK) {
            return err;
        }
        idx += 3U;
    }
    while (idx < len) {
        st->rem[st->rem_len++] = data[idx++];
    }
    return ESP_OK;
}

esp_err_t yami_tc_b64_stream_finish(yami_tc_b64_stream_t *st, size_t *out_len)
{
    if (!st || !st->dst || st->cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (st->rem_len > 0) {
        if (st->len + 4U >= st->cap) {
            return ESP_ERR_INVALID_SIZE;
        }
        uint8_t b0 = st->rem[0];
        uint8_t b1 = (st->rem_len > 1U) ? st->rem[1] : 0U;
        uint32_t v = ((uint32_t)b0 << 16) | ((uint32_t)b1 << 8);
        st->dst[st->len++] = k_b64_alphabet[(v >> 18) & 0x3FU];
        st->dst[st->len++] = k_b64_alphabet[(v >> 12) & 0x3FU];
        st->dst[st->len++] = (st->rem_len > 1U) ? k_b64_alphabet[(v >> 6) & 0x3FU] : '=';
        st->dst[st->len++] = '=';
        st->rem_len = 0;
    }
    if (st->len >= st->cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    st->dst[st->len] = '\0';
    if (out_len) {
        *out_len = st->len;
    }
    return ESP_OK;
}

esp_err_t yami_tc_base64_encode(
    const uint8_t *src,
    size_t src_len,
    char *dst,
    size_t dst_cap,
    size_t *out_len
)
{
    if (!dst || dst_cap == 0 || (!src && src_len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (src_len == 0) {
        dst[0] = '\0';
        if (out_len) {
            *out_len = 0;
        }
        return ESP_OK;
    }
#ifndef YAMI_HOST_TEST
    size_t olen = 0;
    int rc = mbedtls_base64_encode((unsigned char *)dst, dst_cap, &olen, src, src_len);
    if (rc != 0) {
        dst[0] = '\0';
        return ESP_ERR_INVALID_SIZE;
    }
    if (out_len) {
        *out_len = olen;
    }
    return ESP_OK;
#else
    yami_tc_b64_stream_t st;
    yami_tc_b64_stream_init(&st, dst, dst_cap);
    esp_err_t err = yami_tc_b64_stream_update(&st, src, src_len);
    if (err != ESP_OK) {
        dst[0] = '\0';
        return err;
    }
    return yami_tc_b64_stream_finish(&st, out_len);
#endif
}

#ifdef YAMI_HOST_TEST
static int b64_char_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
#endif

esp_err_t yami_tc_base64_decode(
    const char *src,
    size_t src_len,
    uint8_t *dst,
    size_t dst_cap,
    size_t *out_len
)
{
    if (!dst || (!src && src_len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (src_len == 0) {
        if (out_len) {
            *out_len = 0;
        }
        return ESP_OK;
    }
#ifndef YAMI_HOST_TEST
    size_t olen = 0;
    int rc = mbedtls_base64_decode(dst, dst_cap, &olen, (const unsigned char *)src, src_len);
    if (rc == MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (rc != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (out_len) {
        *out_len = olen;
    }
    return ESP_OK;
#else
    size_t clean_len = 0;
    uint32_t accum = 0;
    int bits = 0;
    size_t out_idx = 0;
    bool seen_pad = false;
    int pad_count = 0;

    for (size_t i = 0; i < src_len; i++) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        clean_len++;
        if (c == '=') {
            seen_pad = true;
            pad_count++;
            if (pad_count > 2) {
                return ESP_ERR_INVALID_ARG;
            }
            continue;
        }
        if (seen_pad) {
            return ESP_ERR_INVALID_ARG;
        }
        int val = b64_char_val(c);
        if (val < 0) {
            return ESP_ERR_INVALID_ARG;
        }
        accum = (accum << 6) | (uint32_t)val;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out_idx >= dst_cap) {
                return ESP_ERR_INVALID_SIZE;
            }
            dst[out_idx++] = (uint8_t)((accum >> bits) & 0xFFU);
        }
    }
    if ((clean_len % 4U) != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    if (out_len) {
        *out_len = out_idx;
    }
    return ESP_OK;
#endif
}

/* ---------------- TC3 Signer ---------------- */

static void tc3_format_utc_date(int64_t ts, char out[40])
{
    int64_t z = ts / 86400LL;
    if (ts < 0 && (ts % 86400LL) != 0) {
        z -= 1;
    }
    z += 719468LL;
    int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    uint64_t doe = (uint64_t)(z - era * 146097LL);
    uint64_t yoe = (doe - doe / 1460ULL + doe / 36524ULL - doe / 146096ULL) / 365ULL;
    int64_t y = (int64_t)yoe + era * 400LL;
    uint64_t doy = doe - (365ULL * yoe + yoe / 4ULL - yoe / 100ULL);
    uint64_t mp = (5ULL * doy + 2ULL) / 153ULL;
    uint64_t d = doy - (153ULL * mp + 2ULL) / 5ULL + 1ULL;
    uint64_t m = mp < 10ULL ? mp + 3ULL : mp - 9ULL;
    y += (m <= 2ULL) ? 1 : 0;

    unsigned uy = (y >= 0 && y <= 9999) ? (unsigned)y : 1970U;
    unsigned um = (m >= 1 && m <= 12) ? (unsigned)m : 1U;
    unsigned ud = (d >= 1 && d <= 31) ? (unsigned)d : 1U;
    snprintf(out, 40, "%04u-%02u-%02u", uy, um, ud);
}

esp_err_t yami_tc3_sign_request(
    const char *service,
    const char *host,
    const char *action,
    const char *body,
    int64_t ts,
    const char *secret_id,
    const char *secret_key,
    char *out_auth,
    size_t auth_cap
)
{
    if (out_auth && auth_cap > 0) {
        out_auth[0] = '\0';
    }
    if (!service || !service[0] || !host || !host[0] || !action || !action[0] ||
        !body || !secret_id || !secret_id[0] || !secret_key || !secret_key[0] ||
        !out_auth || auth_cap == 0 || ts < 0) {
        return ESP_ERR_INVALID_ARG;
    }

    char date[40];
    tc3_format_utc_date(ts, date);

    uint8_t payload_digest[32];
    if (tc_sha256((const uint8_t *)body, strlen(body), payload_digest) != ESP_OK) {
        return ESP_FAIL;
    }
    char hashed_payload[65];
    bytes_to_hex_lower(payload_digest, 32, hashed_payload);

    size_t action_len = strlen(action);
    char *action_lower = (char *)malloc(action_len + 1U);
    if (!action_lower) {
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < action_len; i++) {
        char c = action[i];
        action_lower[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    action_lower[action_len] = '\0';

    const char *signed_headers = "content-type;host;x-tc-action";
    size_t host_len = strlen(host);
    size_t canon_cap = 160U + host_len + action_len + 65U;
    char *canonical_req = (char *)malloc(canon_cap);
    if (!canonical_req) {
        free(action_lower);
        return ESP_ERR_NO_MEM;
    }
    int canon_len = snprintf(
        canonical_req,
        canon_cap,
        "POST\n/\n\ncontent-type:application/json; charset=utf-8\nhost:%s\nx-tc-action:%s\n\n%s\n%s",
        host,
        action_lower,
        signed_headers,
        hashed_payload
    );
    free(action_lower);
    if (canon_len <= 0 || (size_t)canon_len >= canon_cap) {
        free(canonical_req);
        return ESP_FAIL;
    }

    uint8_t canon_digest[32];
    if (tc_sha256((const uint8_t *)canonical_req, (size_t)canon_len, canon_digest) != ESP_OK) {
        free(canonical_req);
        return ESP_FAIL;
    }
    free(canonical_req);

    char hashed_canon[65];
    bytes_to_hex_lower(canon_digest, 32, hashed_canon);

    size_t service_len = strlen(service);
    size_t scope_cap = 64U + service_len;
    char *scope = (char *)malloc(scope_cap);
    if (!scope) {
        return ESP_ERR_NO_MEM;
    }
    int scope_len = snprintf(scope, scope_cap, "%s/%s/tc3_request", date, service);
    if (scope_len <= 0 || (size_t)scope_len >= scope_cap) {
        free(scope);
        return ESP_FAIL;
    }

    size_t sts_cap = 128U + (size_t)scope_len;
    char *string_to_sign = (char *)malloc(sts_cap);
    if (!string_to_sign) {
        free(scope);
        return ESP_ERR_NO_MEM;
    }
    int sts_len = snprintf(
        string_to_sign,
        sts_cap,
        "TC3-HMAC-SHA256\n%lld\n%s\n%s",
        (long long)ts,
        scope,
        hashed_canon
    );
    if (sts_len <= 0 || (size_t)sts_len >= sts_cap) {
        free(string_to_sign);
        free(scope);
        return ESP_FAIL;
    }

    size_t key_len = strlen(secret_key);
    size_t tc3_key_cap = 4U + key_len;
    char *tc3_key = (char *)malloc(tc3_key_cap);
    if (!tc3_key) {
        free(string_to_sign);
        free(scope);
        return ESP_ERR_NO_MEM;
    }
    int tc3_key_len = snprintf(tc3_key, tc3_key_cap, "TC3%s", secret_key);

    uint8_t secret_date[32];
    uint8_t secret_service[32];
    uint8_t secret_signing[32];
    uint8_t sig[32];
    esp_err_t rc = ESP_OK;

    if (tc3_key_len <= 0 || (size_t)tc3_key_len >= tc3_key_cap ||
        tc_hmac_sha256((const uint8_t *)tc3_key, (size_t)tc3_key_len,
                       (const uint8_t *)date, strlen(date), secret_date) != ESP_OK ||
        tc_hmac_sha256(secret_date, 32U,
                       (const uint8_t *)service, service_len, secret_service) != ESP_OK ||
        tc_hmac_sha256(secret_service, 32U,
                       (const uint8_t *)"tc3_request", 11U, secret_signing) != ESP_OK ||
        tc_hmac_sha256(secret_signing, 32U,
                       (const uint8_t *)string_to_sign, (size_t)sts_len, sig) != ESP_OK) {
        rc = ESP_FAIL;
    }

    memset(tc3_key, 0, tc3_key_cap);
    free(tc3_key);
    free(string_to_sign);

    if (rc != ESP_OK) {
        free(scope);
        return rc;
    }

    char sig_hex[65];
    bytes_to_hex_lower(sig, 32U, sig_hex);

    int written = snprintf(
        out_auth,
        auth_cap,
        "TC3-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s",
        secret_id,
        scope,
        signed_headers,
        sig_hex
    );
    free(scope);

    if (written < 0 || (size_t)written >= auth_cap) {
        out_auth[0] = '\0';
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

/* ---------------- Chinese TTS Normalizer ---------------- */

static bool is_ascii_digit(char c)
{
    return c >= '0' && c <= '9';
}

static size_t match_ws_len(const char *s)
{
    unsigned char c = (unsigned char)s[0];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
        return 1U;
    }
    if (c == 0xC2U && (unsigned char)s[1] == 0xA0U) {
        return 2U;
    }
    if (c == 0xE3U && (unsigned char)s[1] == 0x80U && (unsigned char)s[2] == 0x80U) {
        return 3U;
    }
    return 0U;
}

static size_t skip_ws(const char *s, size_t idx)
{
    for (;;) {
        size_t step = match_ws_len(s + idx);
        if (step == 0U) {
            return idx;
        }
        idx += step;
    }
}

static bool buf_append_str(char **dst, size_t *len, size_t *cap, const char *s, size_t slen)
{
    if (*len + slen + 1U > *cap) {
        size_t new_cap = (*cap == 0U) ? 128U : *cap;
        while (new_cap < *len + slen + 1U) {
            new_cap *= 2U;
        }
        char *nb = (char *)tc_core_realloc(*dst, new_cap);
        if (!nb) {
            return false;
        }
        *dst = nb;
        *cap = new_cap;
    }
    if (slen > 0U) {
        memcpy(*dst + *len, s, slen);
        *len += slen;
    }
    (*dst)[*len] = '\0';
    return true;
}

static bool buf_append_lit(char **dst, size_t *len, size_t *cap, const char *lit)
{
    return buf_append_str(dst, len, cap, lit, strlen(lit));
}

static bool buf_append_cn_int(char **dst, size_t *len, size_t *cap, int n)
{
    static const char *const k_digits[10] = {
        "零", "一", "二", "三", "四", "五", "六", "七", "八", "九"
    };
    if (n < 0) {
        if (!buf_append_lit(dst, len, cap, "负")) {
            return false;
        }
        n = -n;
    }
    if (n < 10) {
        return buf_append_lit(dst, len, cap, k_digits[n]);
    }
    if (n < 20) {
        if (!buf_append_lit(dst, len, cap, "十")) {
            return false;
        }
        if (n > 10) {
            return buf_append_lit(dst, len, cap, k_digits[n - 10]);
        }
        return true;
    }
    if (n < 100) {
        int tens = n / 10;
        int ones = n % 10;
        if (!buf_append_lit(dst, len, cap, k_digits[tens]) ||
            !buf_append_lit(dst, len, cap, "十")) {
            return false;
        }
        if (ones != 0) {
            return buf_append_lit(dst, len, cap, k_digits[ones]);
        }
        return true;
    }
    char num_buf[24];
    int nlen = snprintf(num_buf, sizeof(num_buf), "%d", n);
    if (nlen < 0) {
        return false;
    }
    return buf_append_str(dst, len, cap, num_buf, (size_t)nlen);
}

static char *norm_pass_fractions(const char *src)
{
    size_t slen = strlen(src);
    size_t cap = slen * 2U + 64U;
    size_t len = 0U;
    char *out = (char *)tc_core_alloc(cap);
    if (!out) {
        return NULL;
    }
    out[0] = '\0';

    size_t i = 0U;
    while (i < slen) {
        bool matched = false;
        if ((i == 0U || !is_ascii_digit(src[i - 1U])) && is_ascii_digit(src[i])) {
            size_t p = i;
            int d1 = 0;
            for (int k = 0; k < 2 && is_ascii_digit(src[p]); k++, p++) {
                d1 = d1 * 10 + (src[p] - '0');
            }
            p = skip_ws(src, p);
            if (src[p] == '/') {
                p = skip_ws(src, p + 1U);
                if (is_ascii_digit(src[p])) {
                    int d2 = 0;
                    for (int k = 0; k < 2 && is_ascii_digit(src[p]); k++, p++) {
                        d2 = d2 * 10 + (src[p] - '0');
                    }
                    if (!is_ascii_digit(src[p])) {
                        if (!buf_append_cn_int(&out, &len, &cap, d2) ||
                            !buf_append_lit(&out, &len, &cap, "分之") ||
                            !buf_append_cn_int(&out, &len, &cap, d1)) {
                            free(out);
                            return NULL;
                        }
                        i = p;
                        matched = true;
                    }
                }
            }
        }
        if (!matched) {
            if (!buf_append_str(&out, &len, &cap, src + i, 1U)) {
                free(out);
                return NULL;
            }
            i++;
        }
    }
    return out;
}

static size_t match_range_dash_len(const char *s)
{
    if (s[0] == '-' || s[0] == '~') {
        return 1U;
    }
    if ((unsigned char)s[0] == 0xE2U &&
        (unsigned char)s[1] == 0x80U &&
        (unsigned char)s[2] == 0x93U) {
        return 3U;
    }
    return 0U;
}

static char *norm_pass_ranges(const char *src)
{
    size_t slen = strlen(src);
    size_t cap = slen * 2U + 64U;
    size_t len = 0U;
    char *out = (char *)tc_core_alloc(cap);
    if (!out) {
        return NULL;
    }
    out[0] = '\0';

    size_t i = 0U;
    while (i < slen) {
        bool matched = false;
        if (is_ascii_digit(src[i])) {
            size_t p = i;
            int n1 = 0;
            for (int k = 0; k < 2 && is_ascii_digit(src[p]); k++, p++) {
                n1 = n1 * 10 + (src[p] - '0');
            }
            p = skip_ws(src, p);
            size_t dash_len = match_range_dash_len(src + p);
            if (dash_len > 0U) {
                p = skip_ws(src, p + dash_len);
                if (is_ascii_digit(src[p])) {
                    int n2 = 0;
                    for (int k = 0; k < 2 && is_ascii_digit(src[p]); k++, p++) {
                        n2 = n2 * 10 + (src[p] - '0');
                    }
                    p = skip_ws(src, p);
                    if (strncmp(src + p, "题", 3U) == 0) {
                        p += 3U;
                        if (!buf_append_lit(&out, &len, &cap, "第") ||
                            !buf_append_cn_int(&out, &len, &cap, n1) ||
                            !buf_append_lit(&out, &len, &cap, "题到第") ||
                            !buf_append_cn_int(&out, &len, &cap, n2) ||
                            !buf_append_lit(&out, &len, &cap, "题")) {
                            free(out);
                            return NULL;
                        }
                        i = p;
                        matched = true;
                    }
                }
            }
        }
        if (!matched) {
            if (!buf_append_str(&out, &len, &cap, src + i, 1U)) {
                free(out);
                return NULL;
            }
            i++;
        }
    }
    return out;
}

static char *norm_pass_pages(const char *src)
{
    size_t slen = strlen(src);
    size_t cap = slen * 2U + 64U;
    size_t len = 0U;
    char *out = (char *)tc_core_alloc(cap);
    if (!out) {
        return NULL;
    }
    out[0] = '\0';

    size_t i = 0U;
    while (i < slen) {
        bool matched = false;
        if (strncmp(src + i, "第", 3U) == 0) {
            size_t p = skip_ws(src, i + 3U);
            if (is_ascii_digit(src[p])) {
                int n = 0;
                for (int k = 0; k < 3 && is_ascii_digit(src[p]); k++, p++) {
                    n = n * 10 + (src[p] - '0');
                }
                p = skip_ws(src, p);
                if (strncmp(src + p, "页", 3U) == 0) {
                    p += 3U;
                    if (!buf_append_lit(&out, &len, &cap, "第") ||
                        !buf_append_cn_int(&out, &len, &cap, n) ||
                        !buf_append_lit(&out, &len, &cap, "页")) {
                        free(out);
                        return NULL;
                    }
                    i = p;
                    matched = true;
                }
            }
        }
        if (!matched) {
            if (!buf_append_str(&out, &len, &cap, src + i, 1U)) {
                free(out);
                return NULL;
            }
            i++;
        }
    }
    return out;
}

static size_t copy_utf8_safe(const char *src, char *out, size_t out_cap)
{
    if (!out || out_cap == 0U) {
        return 0U;
    }
    if (!src) {
        out[0] = '\0';
        return 0U;
    }
    size_t slen = strlen(src);
    if (slen < out_cap) {
        memcpy(out, src, slen + 1U);
        return slen;
    }
    size_t n = out_cap - 1U;
    while (n > 0U && (((unsigned char)src[n] & 0xC0U) == 0x80U)) {
        n--;
    }
    memcpy(out, src, n);
    out[n] = '\0';
    return n;
}

size_t yami_tc_normalize_cn_tts(const char *in, char *out, size_t out_cap)
{
    if (!out || out_cap == 0U) {
        return 0U;
    }
    if (!in || in[0] == '\0') {
        out[0] = '\0';
        return 0U;
    }
    char *p1 = norm_pass_fractions(in);
    if (!p1) {
        return copy_utf8_safe(in, out, out_cap);
    }
    char *p2 = norm_pass_ranges(p1);
    free(p1);
    if (!p2) {
        return copy_utf8_safe(in, out, out_cap);
    }
    char *p3 = norm_pass_pages(p2);
    free(p2);
    if (!p3) {
        return copy_utf8_safe(in, out, out_cap);
    }
    size_t written = copy_utf8_safe(p3, out, out_cap);
    free(p3);
    return written;
}

/* ---------------- Tencent Stream WS URL Builder ---------------- */

static bool is_url_unreserved(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.' || c == '~';
}

static bool buf_append_url_encoded(
    char **dst,
    size_t *len,
    size_t *cap,
    const char *s
)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (is_url_unreserved(*p)) {
            if (!buf_append_str(dst, len, cap, (const char *)p, 1U)) {
                return false;
            }
        } else {
            char pct[4] = {'%', k_hex_upper[(*p >> 4) & 0x0FU], k_hex_upper[*p & 0x0FU], '\0'};
            if (!buf_append_str(dst, len, cap, pct, 3U)) {
                return false;
            }
        }
    }
    return true;
}

esp_err_t yami_tc_build_tts_ws_url(
    const char *app_id,
    const char *secret_id,
    const char *secret_key,
    int voice_type,
    const char *text,
    const char *session_id,
    int64_t ts,
    char *out_url,
    size_t url_cap
)
{
    if (out_url && url_cap > 0U) {
        out_url[0] = '\0';
    }
    if (!app_id || !app_id[0] || !secret_id || !secret_id[0] ||
        !secret_key || !secret_key[0] || !text || !out_url || url_cap == 0U ||
        ts < 0 || ts > (INT64_MAX - 300LL)) {
        return ESP_ERR_INVALID_ARG;
    }

    int vt = (voice_type > 0) ? voice_type : 101001;
    char sid_buf[64];
    const char *sid = (session_id && session_id[0]) ? session_id : NULL;
    if (!sid) {
        snprintf(sid_buf, sizeof(sid_buf), "yami-ws-%lld", (long long)ts);
        sid = sid_buf;
    }

    size_t norm_cap = strlen(text) * 4U + 64U;
    char *norm_text = (char *)tc_core_alloc(norm_cap);
    if (!norm_text) {
        return ESP_ERR_NO_MEM;
    }
    (void)yami_tc_normalize_cn_tts(text, norm_text, norm_cap);

    char expired_str[32];
    char ts_str[32];
    char vt_str[24];
    snprintf(expired_str, sizeof(expired_str), "%lld", (long long)(ts + 300LL));
    snprintf(ts_str, sizeof(ts_str), "%lld", (long long)ts);
    snprintf(vt_str, sizeof(vt_str), "%d", vt);

    const struct {
        const char *k;
        const char *v;
    } params[12] = {
        {"Action", "TextToStreamAudioWS"},
        {"AppId", app_id},
        {"Codec", "pcm"},
        {"Expired", expired_str},
        {"SampleRate", "16000"},
        {"SecretId", secret_id},
        {"SessionId", sid},
        {"Speed", "0.0"},
        {"Text", norm_text},
        {"Timestamp", ts_str},
        {"VoiceType", vt_str},
        {"Volume", "0.0"},
    };

    size_t sign_cap = norm_cap + 512U;
    size_t sign_len = 0U;
    char *sign_src = (char *)tc_core_alloc(sign_cap);
    if (!sign_src) {
        free(norm_text);
        return ESP_ERR_NO_MEM;
    }
    sign_src[0] = '\0';

    bool ok = buf_append_lit(&sign_src, &sign_len, &sign_cap, "GETtts.cloud.tencent.com/stream_ws?");
    for (size_t i = 0; i < 12U && ok; i++) {
        if (i > 0U) {
            ok = buf_append_lit(&sign_src, &sign_len, &sign_cap, "&");
        }
        ok = ok &&
             buf_append_lit(&sign_src, &sign_len, &sign_cap, params[i].k) &&
             buf_append_lit(&sign_src, &sign_len, &sign_cap, "=") &&
             buf_append_lit(&sign_src, &sign_len, &sign_cap, params[i].v);
    }
    if (!ok) {
        free(sign_src);
        free(norm_text);
        return ESP_ERR_NO_MEM;
    }

    uint8_t digest[32];
    esp_err_t h_err = tc_hmac_sha256(
        (const uint8_t *)secret_key,
        strlen(secret_key),
        (const uint8_t *)sign_src,
        sign_len,
        digest
    );
    free(sign_src);
    if (h_err != ESP_OK) {
        free(norm_text);
        return h_err;
    }

    char sig_b64[64];
    if (yami_tc_base64_encode(digest, sizeof(digest), sig_b64, sizeof(sig_b64), NULL) != ESP_OK) {
        free(norm_text);
        return ESP_FAIL;
    }

    size_t url_build_cap = norm_cap * 3U + 512U;
    size_t url_build_len = 0U;
    char *url_buf = (char *)tc_core_alloc(url_build_cap);
    if (!url_buf) {
        free(norm_text);
        return ESP_ERR_NO_MEM;
    }
    url_buf[0] = '\0';

    ok = buf_append_lit(&url_buf, &url_build_len, &url_build_cap, "wss://tts.cloud.tencent.com/stream_ws?");
    for (size_t i = 0; i < 12U && ok; i++) {
        if (i > 0U) {
            ok = buf_append_lit(&url_buf, &url_build_len, &url_build_cap, "&");
        }
        ok = ok &&
             buf_append_url_encoded(&url_buf, &url_build_len, &url_build_cap, params[i].k) &&
             buf_append_lit(&url_buf, &url_build_len, &url_build_cap, "=") &&
             buf_append_url_encoded(&url_buf, &url_build_len, &url_build_cap, params[i].v);
    }
    ok = ok &&
         buf_append_lit(&url_buf, &url_build_len, &url_build_cap, "&Signature=") &&
         buf_append_url_encoded(&url_buf, &url_build_len, &url_build_cap, sig_b64);

    free(norm_text);
    if (!ok) {
        free(url_buf);
        return ESP_ERR_NO_MEM;
    }

    if (url_build_len >= url_cap) {
        free(url_buf);
        out_url[0] = '\0';
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(out_url, url_buf, url_build_len + 1U);
    free(url_buf);
    return ESP_OK;
}

/* ---------------- PCM Loudness Boost & WAV Header ---------------- */

void yami_tc_boost_pcm_loudness(int16_t *samples, size_t count)
{
    if (!samples || count == 0U) {
        return;
    }
    uint64_t sum_sq = 0ULL;
    for (size_t i = 0; i < count; i++) {
        int64_t s = (int64_t)samples[i];
        sum_sq += (uint64_t)(s * s);
    }
    double rms = sqrt((double)sum_sq / (double)count);
    if (rms < 10.0) {
        return;
    }
    double gain = 7200.0 / rms;
    if (gain > 5.5) {
        gain = 5.5;
    }
    for (size_t i = 0; i < count; i++) {
        double x = ((double)samples[i] * gain) / 31000.0;
        int32_t y = (int32_t)(31000.0 * tanh(x));
        if (y < -32767) {
            y = -32767;
        } else if (y > 32767) {
            y = 32767;
        }
        samples[i] = (int16_t)y;
    }
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

void yami_tc_write_wav_header(uint8_t out_hdr[44], uint32_t pcm_len, uint32_t sample_rate)
{
    if (!out_hdr) {
        return;
    }
    uint32_t sr = sample_rate > 0U ? sample_rate : 16000U;
    memcpy(out_hdr + 0, "RIFF", 4U);
    put_le32(out_hdr + 4, 36U + pcm_len);
    memcpy(out_hdr + 8, "WAVE", 4U);
    memcpy(out_hdr + 12, "fmt ", 4U);
    put_le32(out_hdr + 16, 16U);       /* Subchunk1Size (PCM) */
    put_le16(out_hdr + 20, 1U);        /* AudioFormat = 1 (PCM) */
    put_le16(out_hdr + 22, 1U);        /* NumChannels = 1 */
    put_le32(out_hdr + 24, sr);        /* SampleRate */
    put_le32(out_hdr + 28, sr * 2U);   /* ByteRate = sr * 1 * 2 */
    put_le16(out_hdr + 32, 2U);        /* BlockAlign = 2 */
    put_le16(out_hdr + 34, 16U);       /* BitsPerSample = 16 */
    memcpy(out_hdr + 36, "data", 4U);
    put_le32(out_hdr + 40, pcm_len);
}
