#!/usr/bin/env bash
# One-command ESP-Mosaico S31 firmware build & flash helper for Yami Learning Companion.
#
# Usage:
#   ./scripts/flash_mosaico.sh                          # Auto-detect LAN IP & USB port, build + flash (Server mode)
#   ./scripts/flash_mosaico.sh --standalone             # Build + flash Standalone firmware (no compile-time YAMI_BACKEND_URL)
#   ./scripts/flash_mosaico.sh --backend http://192.168.1.20:8000 --port /dev/cu.usbmodem1101
#   ./scripts/flash_mosaico.sh --build-only             # Compile only (no board connected)

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_DIR="$ROOT_DIR/firmware/yami"
VIBE_DIR="${YAMI_MOSAICO_VIBE_DIR:-$ROOT_DIR/firmware/esp-mosaico-vibe}"
VIBE_COMMIT="d6aa4a8d3277b0c7ad3d38e54c403f2388814d1e"
FW_DIR="$VIBE_DIR/projects/yami-release"
BACKEND_URL=""
SERIAL_PORT=""
BUILD_ONLY=0
MONITOR=0
STANDALONE=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --backend)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --backend requires a URL argument" >&2
        exit 1
      fi
      BACKEND_URL="$2"; shift 2 ;;
    --port)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --port requires a device path argument" >&2
        exit 1
      fi
      SERIAL_PORT="$2"; shift 2 ;;
    --standalone) STANDALONE=1; shift ;;
    --build-only) BUILD_ONLY=1; shift ;;
    --monitor) MONITOR=1; shift ;;
    -h|--help)
      echo "Usage: $0 [--standalone] [--backend http://<LAN_IP>:8000] [--port /dev/cu.usbmodem*] [--build-only] [--monitor]"
      exit 0
      ;;
    *) echo "Unknown arg: $1" >&2; exit 1 ;;
  esac
done

if [[ "$STANDALONE" -eq 1 && -n "$BACKEND_URL" ]]; then
  echo "ERROR: --standalone cannot be combined with --backend" >&2
  exit 1
fi

if [[ ! -f "$PROJECT_DIR/CMakeLists.txt" ]]; then
  echo "ERROR: Yami firmware source not found at: $PROJECT_DIR"
  exit 1
fi

# 1. Source ESP-IDF if idf.py not already in PATH
if ! command -v idf.py >/dev/null 2>&1; then
  for idf_candidate in \
    "${IDF_PATH:-}/export.sh" \
    "$HOME/esp/esp-idf/export.sh" \
    "$HOME/esp/v5.4/esp-idf/export.sh" \
    "$HOME/esp/v5.3/esp-idf/export.sh"; do
    if [[ -f "$idf_candidate" ]]; then
      echo "==> Loading ESP-IDF from $idf_candidate"
      # shellcheck disable=SC1090
      if source "$idf_candidate" >/dev/null && command -v idf.py >/dev/null 2>&1; then
        break
      fi
    fi
  done
fi

if ! command -v idf.py >/dev/null 2>&1; then
  echo "ERROR: idf.py not found. Activate an ESP32-S31-capable ESP-IDF 6.2+ environment first."
  exit 1
fi

# 2. Auto-detect host LAN IP for Mosaico -> Backend connection (unless --standalone)
if [[ "$STANDALONE" -eq 1 ]]; then
  echo "==> Mode: standalone (omitting compile-time YAMI_BACKEND_URL)"
else
  if [[ -z "$BACKEND_URL" ]]; then
    LAN_IP=""
    if command -v ipconfig >/dev/null 2>&1; then
      LAN_IP="$(ipconfig getifaddr en0 2>/dev/null || ipconfig getifaddr en1 2>/dev/null || true)"
    elif command -v hostname >/dev/null 2>&1; then
      LAN_IP="$(hostname -I 2>/dev/null | awk '{print $1}' || true)"
    fi
    if [[ -z "$LAN_IP" ]]; then
      echo "ERROR: Could not auto-detect LAN IP. Pass --backend http://<YOUR_LAN_IP>:8000"
      exit 1
    fi
    BACKEND_URL="http://${LAN_IP}:8000"
  fi
  echo "==> Target YAMI_BACKEND_URL: $BACKEND_URL"
fi

# 3. Auto-detect USB serial port if flashing
if [[ "$BUILD_ONLY" -eq 0 && -z "$SERIAL_PORT" ]]; then
  SERIAL_PORT="$(ls /dev/cu.usbmodem* /dev/cu.usbserial* /dev/ttyACM* /dev/ttyUSB* 2>/dev/null | head -n 1 || true)"
  if [[ -z "$SERIAL_PORT" ]]; then
    echo "ERROR: No ESP-Mosaico USB serial port detected."
    echo "Connect ESP-Mosaico via USB-C data cable, or pass --port <DEV> / --build-only."
    exit 1
  fi
  echo "==> Detected serial port: $SERIAL_PORT"
fi

if [[ ! -e "$VIBE_DIR" ]]; then
  mkdir -p "$(dirname "$VIBE_DIR")"
  vibe_checkout="$(mktemp -d "${VIBE_DIR}.XXXXXX")"
  trap 'rm -rf "$vibe_checkout"' EXIT
  git -C "$vibe_checkout" init -q
  git -C "$vibe_checkout" remote add origin https://github.com/esp-mosaico/esp-mosaico-vibe.git
  git -C "$vibe_checkout" fetch --depth 1 origin "$VIBE_COMMIT"
  git -C "$vibe_checkout" checkout --detach "$VIBE_COMMIT"
  mv "$vibe_checkout" "$VIBE_DIR"
  trap - EXIT
fi
if [[ "$(git -C "$VIBE_DIR" rev-parse HEAD)" != "$VIBE_COMMIT" ]]; then
  echo "ERROR: ESP-Mosaico checkout must be at $VIBE_COMMIT. Select a separate checkout with YAMI_MOSAICO_VIBE_DIR."
  exit 1
fi
git -C "$VIBE_DIR" submodule update --init --recursive -- submodule/esp-mosaico-bsp submodule/esp-mosaico-utils

# Auto-rebuild embedded Web UI gzip bundle if missing or stale
WEB_HTML="$PROJECT_DIR/web/index.html"
WEB_GZ="$PROJECT_DIR/main/web_ui.html.gz"
if [[ ! -f "$WEB_GZ" || "$WEB_HTML" -nt "$WEB_GZ" ]]; then
  echo "==> Rebuilding embedded Web UI bundle ($WEB_GZ)..."
  if [[ -x "$ROOT_DIR/.venv/bin/python" ]]; then
    WEB_PY="$ROOT_DIR/.venv/bin/python"
  elif command -v python3 >/dev/null 2>&1; then
    WEB_PY="python3"
  else
    WEB_PY="python"
  fi
  "$WEB_PY" "$ROOT_DIR/tools/build_firmware_web.py"
fi
if [[ ! -f "$WEB_GZ" ]]; then
  echo "ERROR: Embedded Web UI bundle missing at: $WEB_GZ" >&2
  exit 1
fi
WEB_GZ_SIZE="$(wc -c < "$WEB_GZ" | tr -d '[:space:]')"
if [[ "$WEB_GZ_SIZE" -gt 46080 ]]; then
  echo "ERROR: $WEB_GZ exceeds 46080 bytes ($WEB_GZ_SIZE bytes)" >&2
  exit 1
fi

mkdir -p "$FW_DIR"
cp -R "$PROJECT_DIR/components" "$PROJECT_DIR/main" "$FW_DIR/"
cp "$PROJECT_DIR"/{CMakeLists.txt,dependencies.lock,partitions.csv,sdkconfig.defaults,sdkconfig.application.defaults} "$FW_DIR/"
cd "$FW_DIR"
if [[ "$STANDALONE" -eq 1 ]]; then
  export EXTRA_CFLAGS=""
else
  export EXTRA_CFLAGS="-DYAMI_BACKEND_URL=\"${BACKEND_URL}\""
fi

# ESP-IDF retains settings from previous builds ahead of sdkconfig defaults.
if [[ -f build/sdkconfig && ( "$PROJECT_DIR/sdkconfig.defaults" -nt build/sdkconfig || "$PROJECT_DIR/sdkconfig.application.defaults" -nt build/sdkconfig ) ]]; then
  echo "==> sdkconfig defaults changed; regenerating build/sdkconfig..."
  rm -f build/sdkconfig
fi
if [[ -f build/sdkconfig ]]; then
  python - <<'PY'
import re
from pathlib import Path

config = Path("build/sdkconfig")
previous = config.read_bytes()
updated = re.sub(
    rb"(?m)^CONFIG_MBEDTLS_HARDWARE_SHA=y(?=\r?$)",
    b"# CONFIG_MBEDTLS_HARDWARE_SHA is not set",
    previous,
)
if updated != previous:
    config.write_bytes(updated)
PY
fi

# Force bundle_embed.S re-assembly whenever ui/main.json is newer than the cached GSP embed object
if [[ -f build/esp-idf/app_hello/gsp_gen_bundle/bundle_embed.S && components/app_hello/ui/main.json -nt build/esp-idf/app_hello/gsp_gen_bundle/bundle_embed.S ]]; then
  rm -rf build/esp-idf/app_hello/gsp_gen_bundle
fi

echo "==> Building ESP-Mosaico Yami firmware..."
idf.py build

if [[ ! -s build/ui_apps.bin ]]; then
  echo "ERROR: build/ui_apps.bin is missing; rebuild the matching UI before flashing."
  exit 1
fi

if [[ "$BUILD_ONLY" -eq 1 ]]; then
  echo "✅ Build finished (--build-only)."
  exit 0
fi

echo "==> Flashing to $SERIAL_PORT..."
idf.py -p "$SERIAL_PORT" flash
echo "==> Flashing UI bundle (ui_apps.bin -> 0xf00000)..."
python -m esptool --chip esp32s31 -p "$SERIAL_PORT" -b 460800 --before default-reset --after hard-reset --no-stub write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0xf00000 build/ui_apps.bin
if [[ "$MONITOR" -eq 1 ]]; then
  idf.py -p "$SERIAL_PORT" monitor
else
  echo ""
  if [[ "$STANDALONE" -eq 1 ]]; then
    echo "✅ Flash complete (Standalone mode)!"
    echo "Next: Power on Mosaico, open http://yami-device.local or the IP on Mosaico's screen to configure cloud keys & DingTalk bot."
  else
    echo "✅ Flash complete!"
    echo "Next: Power on Mosaico, read the 6-digit pairing code on screen, and bind it in Guardian Web -> 设置 -> Mosaico 设备绑定."
  fi
fi
