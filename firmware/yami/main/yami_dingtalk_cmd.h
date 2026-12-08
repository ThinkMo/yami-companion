// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "yami_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Try to handle `raw_text` as a deterministic DingTalk `/` slash command.
 *
 * Trims leading and trailing ASCII whitespace and UTF-8 full-width spaces
 * (U+3000, \xE3\x80\x80) before checking `/`.
 *
 * Returns true if the trimmed message starts with `/` and was handled locally
 * (including unknown `/` commands such as `/pet`, which return a help hint so
 * they NEVER leak to the LLM).
 * Returns false if the message is empty or does not start with `/`.
 *
 * NOTE: Callers must NOT invoke this when the incoming DingTalk message carries
 * an image attachment (`downloadCode`); image messages flow to Vision AI.
 */
bool yami_dingtalk_try_slash_cmd(
    const yami_config_t *cfg,
    const char *raw_text,
    const char *sender_id,
    const char *lan_ip,
    char *out_title,
    size_t title_cap,
    char *out_md,
    size_t md_cap,
    bool *out_wants_desk,
    char *out_say_text,
    size_t say_cap
);

#ifdef __cplusplus
}
#endif
