#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Unified host-side firmware C unit/integration test runner + Python parity suite.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MAIN_DIR="$ROOT_DIR/firmware/yami/main"
TESTS_DIR="$ROOT_DIR/tests/firmware"
CJSON_C="$ROOT_DIR/firmware/esp-mosaico-vibe/projects/yami/managed_components/espressif__cjson/cJSON/cJSON.c"

if [[ ! -f "$CJSON_C" ]]; then
  echo "ERROR: cJSON.c not found at: $CJSON_C" >&2
  echo "Ensure firmware/esp-mosaico-vibe is checked out (run ./scripts/flash_mosaico.sh or clone esp-mosaico-vibe)." >&2
  exit 1
fi
CJSON_DIR="$(dirname "$CJSON_C")"

if [[ -x "$ROOT_DIR/.venv/bin/python" ]]; then
  PYTHON_BIN="$ROOT_DIR/.venv/bin/python"
elif command -v python3 >/dev/null 2>&1; then
  PYTHON_BIN="$(command -v python3)"
else
  echo "ERROR: Neither $ROOT_DIR/.venv/bin/python nor python3 was found." >&2
  exit 1
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

cd "$ROOT_DIR"

CFLAGS=(-std=c11 -Wall -Wextra -Werror -DYAMI_HOST_TEST -I"$MAIN_DIR" -I"$CJSON_DIR")
if [[ "${YAMI_ASAN:-0}" == "1" ]]; then
  CFLAGS+=(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
fi

echo "==> [0/10] Compiling vendor cJSON.c for host tests..."
# Upstream cJSON uses older C patterns; compile it once cleanly with -O1.
cc -std=c11 -O1 -Wno-deprecated-declarations -I"$CJSON_DIR" -c "$CJSON_C" -o "$TMP_DIR/cjson.o"

run_c_suite() {
  local label="$1"
  local bin_name="$2"
  shift 2
  echo "==> [$label] Compiling & running $bin_name..."
  cc "${CFLAGS[@]}" "$@" -o "$TMP_DIR/$bin_name"
  "$TMP_DIR/$bin_name"
}

# 1. Config & LittleFS atomic storage (+ standalone yami_nvs.c compile check)
run_c_suite "1/10" "test_config_and_storage" \
  "$TESTS_DIR/test_config_and_storage.c" \
  "$MAIN_DIR/yami_config.c" \
  "$MAIN_DIR/yami_storage.c"
cc "${CFLAGS[@]}" -c "$MAIN_DIR/yami_nvs.c" -o "$TMP_DIR/yami_nvs_chk.o"

# 2. Local engine (pet game, tasks, v1 migration)
run_c_suite "2/10" "test_local_engine" \
  "$TESTS_DIR/test_local_engine.c" \
  "$MAIN_DIR/yami_local_engine.c" \
  "$MAIN_DIR/yami_storage.c" \
  "$TMP_DIR/cjson.o" \
  -lm

# 3. WebSocket codec & transport
run_c_suite "3/10" "test_ws_codec" \
  "$TESTS_DIR/test_ws_codec.c" \
  "$MAIN_DIR/yami_ws_codec.c" \
  "$MAIN_DIR/yami_ws.c" \
  "$MAIN_DIR/yami_nvs.c"

# 4. Tencent Cloud TC3 signing & PCM/CN normalization
run_c_suite "4/10" "test_tc3_core" \
  "$TESTS_DIR/test_tc3_core.c" \
  "$MAIN_DIR/yami_cloud_tc3_core.c" \
  "$MAIN_DIR/yami_cloud_tc3.c" \
  "$MAIN_DIR/yami_config.c" \
  "$TMP_DIR/cjson.o" \
  -lm

# 5. Cloud AI JSON schema, tool calls & vision
run_c_suite "5/10" "test_cloud_ai_json" \
  "$TESTS_DIR/test_cloud_ai_json.c" \
  "$MAIN_DIR/yami_cloud_ai.c" \
  "$MAIN_DIR/yami_local_engine.c" \
  "$MAIN_DIR/yami_storage.c" \
  "$MAIN_DIR/yami_cloud_tc3_core.c" \
  "$TMP_DIR/cjson.o" \
  -lm

# 6a. Voice engine dispatch (pipeline + realtime stub)
run_c_suite "6a/10" "test_voice_engine_dispatch" \
  "$TESTS_DIR/test_voice_engine_dispatch.c" \
  "$MAIN_DIR/yami_voice_engine_pipeline.c" \
  "$MAIN_DIR/yami_voice_engine_realtime.c"

# 6b. Voice engine audio + server integration
run_c_suite "6b/10" "test_voice_engine_audio_server" \
  -DTEST_AUDIO_AND_SERVER \
  "$TESTS_DIR/test_voice_engine_dispatch.c" \
  "$MAIN_DIR/yami_audio.c" \
  "$MAIN_DIR/yami_voice_engine_server.c" \
  "$MAIN_DIR/yami_voice_engine_pipeline.c" \
  "$MAIN_DIR/yami_voice_engine_realtime.c" \
  "$MAIN_DIR/yami_cloud_tc3.c" \
  "$MAIN_DIR/yami_cloud_tc3_core.c" \
  "$MAIN_DIR/yami_cloud_ai.c" \
  "$MAIN_DIR/yami_local_engine.c" \
  "$MAIN_DIR/yami_storage.c" \
  "$MAIN_DIR/yami_config.c" \
  "$TMP_DIR/cjson.o" \
  -lm

# 7. DingTalk slash commands + Stream frames (runs all 9 tests)
run_c_suite "7/10" "test_dingtalk_cmd_and_frames" \
  -DTEST_DINGTALK_FRAMES \
  "$TESTS_DIR/test_dingtalk_cmd_and_frames.c" \
  "$MAIN_DIR/yami_dingtalk_cmd.c" \
  "$MAIN_DIR/yami_dingtalk.c" \
  "$MAIN_DIR/yami_local_engine.c" \
  "$MAIN_DIR/yami_storage.c" \
  "$TMP_DIR/cjson.o" \
  -lpthread

# 8. Embedded Web portal API handlers & security
run_c_suite "8/10" "test_web_handlers" \
  "$TESTS_DIR/test_web_handlers.c" \
  "$MAIN_DIR/yami_web.c" \
  "$MAIN_DIR/yami_config.c" \
  "$MAIN_DIR/yami_local_engine.c" \
  "$MAIN_DIR/yami_storage.c" \
  "$TMP_DIR/cjson.o"

# 9a. Runtime dual-mode controller (base 4 tests)
run_c_suite "9a/10" "test_runtime_dual_mode_base" \
  "$TESTS_DIR/test_runtime_dual_mode.c" \
  "$MAIN_DIR/yami_runtime.c" \
  "$MAIN_DIR/yami_config.c"

# 9b. Runtime dual-mode full 18-module integration (2 tests)
run_c_suite "9b/10" "test_runtime_dual_mode_full" \
  -DTEST_RUNTIME_FULL \
  "$TESTS_DIR/test_runtime_dual_mode.c" \
  "$MAIN_DIR/yami_runtime.c" \
  "$MAIN_DIR/yami_net.c" \
  "$MAIN_DIR/yami_config.c" \
  "$MAIN_DIR/yami_nvs.c" \
  "$MAIN_DIR/yami_storage.c" \
  "$MAIN_DIR/yami_local_engine.c" \
  "$MAIN_DIR/yami_audio.c" \
  "$MAIN_DIR/yami_voice_engine_server.c" \
  "$MAIN_DIR/yami_voice_engine_pipeline.c" \
  "$MAIN_DIR/yami_voice_engine_realtime.c" \
  "$MAIN_DIR/yami_cloud_ai.c" \
  "$MAIN_DIR/yami_cloud_tc3_core.c" \
  "$MAIN_DIR/yami_cloud_tc3.c" \
  "$MAIN_DIR/yami_dingtalk_cmd.c" \
  "$MAIN_DIR/yami_dingtalk.c" \
  "$MAIN_DIR/yami_web.c" \
  "$MAIN_DIR/yami_ws.c" \
  "$MAIN_DIR/yami_ws_codec.c" \
  "$TMP_DIR/cjson.o" \
  -lm \
  -lpthread

echo "==> [10/10] Running Python firmware parity & Web UI tests..."
"$PYTHON_BIN" -m pytest "$TESTS_DIR/" -v

echo ""
echo "✅ ALL HOST C FIRMWARE SUITES (9 suites / 11 builds) + PYTHON PARITY TESTS PASSED!"
