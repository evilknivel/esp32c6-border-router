#!/usr/bin/env bash
# Build the ESP32-C6 + W5500 border router and produce a single merged image
# (bootloader + partition table + otadata + app + web UI) that can be flashed
# at offset 0x0 with browser flashers (ESPHome Web, Espressif esptool-js, ESP Web Tools).
#
# Usage: scripts/build-webflash.sh [output-dir]     (default: ./dist)
# Requires: esp-idf/install.sh esp32c6 has been run once.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$(mkdir -p "${1:-$ROOT/dist}" && cd "${1:-$ROOT/dist}" && pwd)"
EXAMPLE="$ROOT/esp-thread-br/examples/basic_thread_border_router"
PATCH="$ROOT/patches/basic_thread_border_router-native-radio.patch"
NAME="esp32c6-thread-br-w5500"

# shellcheck disable=SC1091
. "$ROOT/esp-idf/export.sh" >/dev/null

# Apply the native-radio patch for the build only, and revert it afterwards.
applied=0
if (cd "$ROOT/esp-thread-br" && git apply --check "$PATCH" 2>/dev/null); then
    (cd "$ROOT/esp-thread-br" && git apply "$PATCH")
    applied=1
fi
cleanup() { [ "$applied" = 1 ] && (cd "$ROOT/esp-thread-br" && git apply -R "$PATCH"); }
trap cleanup EXIT

cd "$EXAMPLE"
rm -rf build sdkconfig
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;../../../config/sdkconfig.defaults.esp32c6-w5500" \
       set-target esp32c6
idf.py build
idf.py merge-bin -o "$OUT/$NAME.factory.bin"
cp build/esp_ot_br.bin "$OUT/$NAME.ota.bin"

# Manifest for ESP Web Tools (https://esphome.github.io/esp-web-tools/)
cat > "$OUT/manifest.json" <<EOF
{
  "name": "ESP32-C6 Thread Border Router (W5500 Ethernet)",
  "version": "$(git -C "$ROOT" describe --always)",
  "new_install_prompt_erase": true,
  "builds": [
    { "chipFamily": "ESP32-C6", "parts": [ { "path": "$NAME.factory.bin", "offset": 0 } ] }
  ]
}
EOF

rm -rf build sdkconfig dependencies.lock managed_components
ls -l "$OUT"
