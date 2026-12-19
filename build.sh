#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SKETCH_DIR="${ROOT_DIR}/autotyper_rp2350"
BUILD_DIR="${ROOT_DIR}/build"
OUTPUT_UF2="${ROOT_DIR}/autotyper_rp2350.uf2"
RP2040_INDEX_URL="https://github.com/earlephilhower/arduino-pico/releases/download/global/package_rp2040_index.json"
FQBN="rp2040:rp2040:generic_rp2350:arch=arm,variantchip=RP2350A,flash=2097152_1048576,usbstack=picosdk"

export PATH="${HOME}/.local/bin:${PATH}"

if ! command -v arduino-cli >/dev/null 2>&1; then
  mkdir -p "${HOME}/.local/bin"
  curl -fsSL https://raw.githubusercontent.com/arduino/arduino-cli/master/install.sh | BINDIR="${HOME}/.local/bin" sh
fi

if ! arduino-cli core list | awk '{print $1}' | grep -qx "rp2040:rp2040"; then
  arduino-cli core update-index --additional-urls "${RP2040_INDEX_URL}"
  arduino-cli core install rp2040:rp2040 --additional-urls "${RP2040_INDEX_URL}"
fi

if ! arduino-cli lib list | awk '{print $1}' | grep -qx "ArduinoJson"; then
  arduino-cli lib update-index
  arduino-cli lib install ArduinoJson
fi

if ! arduino-cli lib list | grep -Fq "Adafruit NeoPixel"; then
  arduino-cli lib update-index
  arduino-cli lib install "Adafruit NeoPixel"
fi

rm -rf "${BUILD_DIR}"
mkdir -p "${BUILD_DIR}"

arduino-cli compile \
  --fqbn "${FQBN}" \
  --output-dir "${BUILD_DIR}" \
  "${SKETCH_DIR}"

UF2_FILE="$(find "${BUILD_DIR}" -maxdepth 1 -name '*.uf2' | head -n 1)"
cp "${UF2_FILE}" "${OUTPUT_UF2}"
ls -lh "${OUTPUT_UF2}"
