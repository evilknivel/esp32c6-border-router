#!/usr/bin/env bash
# Build the ESP32-C6 + W5500 border router and produce
#   <name>.factory.bin   merged image (bootloader + partition table + otadata + app + web UI)
#                        for offset 0x0 — browser flashers (ESP Web Tools, esptool-js) or esptool
#   <name>.ota.bin       app image only — for the device's OTA page (http://<br>:8070/)
#   <name>.manifest.json ESP Web Tools manifest for the factory image
#
# Usage: scripts/build-webflash.sh [8mb|4mb] [output-dir]   (defaults: 8mb, ./dist)
# Env:   FW_VERSION  version string embedded in the app (default: git describe)
#
# Uses an already exported ESP-IDF (idf.py on PATH, e.g. the espressif/idf container),
# otherwise sources esp-idf/export.sh from this repo (run esp-idf/install.sh esp32c6 once).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FLASH="${1:-8mb}"
OUT="$(mkdir -p "${2:-$ROOT/dist}" && cd "${2:-$ROOT/dist}" && pwd)"
EXAMPLE="$ROOT/esp-thread-br/examples/basic_thread_border_router"
VERSION="${FW_VERSION:-$(git -C "$ROOT" describe --always --tags)}"

DEFAULTS="sdkconfig.defaults;$ROOT/config/sdkconfig.defaults.esp32c6-w5500"
case "$FLASH" in
    8mb) NAME="esp32c6-thread-br-w5500" ;;
    4mb) NAME="esp32c6-thread-br-w5500-4mb"
         DEFAULTS="$DEFAULTS;$ROOT/config/sdkconfig.defaults.flash-4mb" ;;
    *)   echo "unknown flash size '$FLASH' (use 8mb or 4mb)" >&2; exit 1 ;;
esac

if ! command -v idf.py >/dev/null; then
    # shellcheck disable=SC1091
    . "$ROOT/esp-idf/export.sh" >/dev/null
fi

# Apply the local patches for the build only, and revert them afterwards.
applied=()
VERSION_DEFAULTS="$(mktemp)"
cleanup() {
    local i
    for ((i = ${#applied[@]} - 1; i >= 0; i--)); do
        git -C "$ROOT/esp-thread-br" apply -R "${applied[i]}"
    done
    rm -rf "$EXAMPLE/build" "$EXAMPLE/sdkconfig" "$EXAMPLE/dependencies.lock" "$EXAMPLE/managed_components" \
           "$VERSION_DEFAULTS"
}
trap cleanup EXIT
for patch in "$ROOT"/patches/*.patch; do
    if git -C "$ROOT/esp-thread-br" apply --check "$patch" 2>/dev/null; then
        git -C "$ROOT/esp-thread-br" apply "$patch"
        applied+=("$patch")
    else
        echo "warning: $(basename "$patch") does not apply cleanly (already applied?)" >&2
    fi
done

# Version is baked into the app descriptor; the OTA page compares it with the release tag.
printf 'CONFIG_APP_PROJECT_VER_FROM_CONFIG=y\nCONFIG_APP_PROJECT_VER="%s"\n' "$VERSION" > "$VERSION_DEFAULTS"
DEFAULTS="$DEFAULTS;$VERSION_DEFAULTS"

cd "$EXAMPLE"
rm -rf build sdkconfig
idf.py -D SDKCONFIG_DEFAULTS="$DEFAULTS" -D EXTRA_COMPONENT_DIRS="$ROOT/components" set-target esp32c6
idf.py build
idf.py merge-bin -o "$OUT/$NAME.factory.bin"
cp build/esp_ot_br.bin "$OUT/$NAME.ota.bin"

# Manifest for ESP Web Tools (https://esphome.github.io/esp-web-tools/)
cat > "$OUT/$NAME.manifest.json" <<EOF
{
  "name": "ESP32-C6 Thread Border Router (W5500 Ethernet, ${FLASH^^} flash)",
  "version": "$VERSION",
  "new_install_prompt_erase": true,
  "builds": [
    { "chipFamily": "ESP32-C6", "parts": [ { "path": "$NAME.factory.bin", "offset": 0 } ] }
  ]
}
EOF

ls -l "$OUT"
