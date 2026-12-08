// SPDX-License-Identifier: Apache-2.0
#include "yami_voice_engine.h"

static esp_err_t realtime_run_audio_turn(
    const uint8_t *pcm,
    size_t pcm_len,
    bool allow_writes,
    const yami_voice_sink_t *sink,
    int *out_err_reason
)
{
    (void)pcm;
    (void)pcm_len;
    (void)allow_writes;
    (void)sink;
    if (out_err_reason) {
        *out_err_reason = YAMI_ERR_UNSUPPORTED;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t realtime_run_vision_turn(
    const uint8_t *jpeg,
    size_t jpeg_len,
    bool is_submission,
    const char *asg_id,
    const yami_voice_sink_t *sink
)
{
    (void)jpeg;
    (void)jpeg_len;
    (void)is_submission;
    (void)asg_id;
    (void)sink;
    return ESP_ERR_NOT_SUPPORTED;
}

static const yami_voice_engine_t s_realtime_engine = {
    .name = "realtime",
    .run_audio_turn = realtime_run_audio_turn,
    .run_vision_turn = realtime_run_vision_turn,
};

const yami_voice_engine_t *yami_voice_engine_realtime(void)
{
    return &s_realtime_engine;
}
