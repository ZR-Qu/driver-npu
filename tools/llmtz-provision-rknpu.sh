#!/usr/bin/env bash
set -euo pipefail

TESTER="${TESTER:-/home/radxa/file/driver-npu/build-tools/rknpu_llmtz_prepare_test}"
HOST="${HOST:-/usr/local/bin/llm_tz_host}"
TEEC_LIB_DIR="${TEEC_LIB_DIR:-/opt/llm-tz/lib}"
DRIVER_VERSION_CODE="${DRIVER_VERSION_CODE:-908}"

if [[ ! -x "$TESTER" ]]; then
  echo "missing executable tester: $TESTER" >&2
  echo "build it with: gcc -Wall -Wextra -O2 -o build-tools/rknpu_llmtz_prepare_test tools/rknpu_llmtz_prepare_test.c" >&2
  exit 1
fi
if [[ ! -x "$HOST" ]]; then
  echo "missing executable host: $HOST" >&2
  exit 1
fi

output="$("$TESTER")"
printf '%s\n' "$output"

measurement_line="$(printf '%s\n' "$output" | grep 'owner GET_MEASUREMENT:' | tail -1)"
if [[ -z "$measurement_line" ]]; then
  echo "failed to find owner GET_MEASUREMENT line in tester output" >&2
  exit 1
fi

text_size="$(printf '%s\n' "$measurement_line" | sed -n 's/.* text_size=\([0-9][0-9]*\) sha256=.*/\1/p')"
sha256="$(printf '%s\n' "$measurement_line" | sed -n 's/.* sha256=\([0-9a-fA-F]\{64\}\).*/\1/p')"

if [[ -z "$text_size" || -z "$sha256" ]]; then
  echo "failed to parse text_size/sha256 from: $measurement_line" >&2
  exit 1
fi

echo "provisioning RKNPU measurement baseline:"
echo "  driver_version_code=$DRIVER_VERSION_CODE"
echo "  text_size=$text_size"
echo "  sha256=$sha256"

sudo env LD_LIBRARY_PATH="$TEEC_LIB_DIR" \
  "$HOST" provision-rknpu-measurement \
  "$DRIVER_VERSION_CODE" \
  "$text_size" \
  "$sha256"
