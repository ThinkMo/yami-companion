// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef YAMI_HOST_TEST
#ifndef YAMI_ESP_ERR_T_DEFINED
#define YAMI_ESP_ERR_T_DEFINED
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_NOT_FOUND 0x105
#endif
#ifndef ESP_ERR_INVALID_STATE
#define ESP_ERR_INVALID_STATE 0x103
#endif
#ifndef ESP_ERR_INVALID_SIZE
#define ESP_ERR_INVALID_SIZE 0x104
#endif
#else
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Compute Tencent Cloud API v3 Authorization header value (TC3-HMAC-SHA256)
 * matching backend/adapters/tencent_tts.py:_tc3_post().
 */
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
);

/**
 * Build a signed wss://tts.cloud.tencent.com/stream_ws URL (Action=TextToStreamAudioWS)
 * matching backend/adapters/tencent_tts.py:TencentTTSAdapter.build_signed_ws_url().
 */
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
);

/**
 * Normalize fractions ("1/6" -> "六分之一"), ranges ("1-5题" -> "第一题到第五题"),
 * and page numbers ("第24页" -> "第二十四页") for elementary-school Chinese speech.
 * Returns strlen(out).
 */
size_t yami_tc_normalize_cn_tts(const char *in, char *out, size_t out_cap);

/**
 * Normalize 16kHz 16-bit mono PCM loudness in-place using smooth tanh soft-limiting
 * (target_rms=7200.0, max_gain=5.5), matching boost_pcm_loudness().
 */
void yami_tc_boost_pcm_loudness(int16_t *samples, size_t count);

/** Write a canonical 44-byte 16-bit mono PCM WAV header. */
void yami_tc_write_wav_header(uint8_t out_hdr[44], uint32_t pcm_len, uint32_t sample_rate);

/** Encode `src` into standard RFC 4648 Base64 NUL-terminated string. */
esp_err_t yami_tc_base64_encode(
    const uint8_t *src,
    size_t src_len,
    char *dst,
    size_t dst_cap,
    size_t *out_len
);

/** Decode standard RFC 4648 Base64 text into `dst`. */
esp_err_t yami_tc_base64_decode(
    const char *src,
    size_t src_len,
    uint8_t *dst,
    size_t dst_cap,
    size_t *out_len
);

typedef struct {
    char *dst;
    size_t cap;
    size_t len;
    uint8_t rem[3];
    size_t rem_len;
} yami_tc_b64_stream_t;

/** Initialize streaming Base64 encoder into caller-provided `dst` buffer of `cap` bytes. */
void yami_tc_b64_stream_init(yami_tc_b64_stream_t *st, char *dst, size_t cap);

/** Feed an arbitrary chunk of bytes into the streaming Base64 encoder. */
esp_err_t yami_tc_b64_stream_update(yami_tc_b64_stream_t *st, const uint8_t *data, size_t len);

/** Finalize padding and NUL-terminate `dst`. */
esp_err_t yami_tc_b64_stream_finish(yami_tc_b64_stream_t *st, size_t *out_len);

#ifdef __cplusplus
}
#endif
