#!/usr/bin/env bash
set -euo pipefail
sensor_test_root="$(cd "$(dirname "$0")" && pwd)"
sensor_test_dir="$(mktemp -d)"
trap 'rm -f "$sensor_test_dir/sensors"; rmdir "$sensor_test_dir"' EXIT
"${CXX:-c++}" -std=c++11 -Wall -Wextra -Werror -pedantic \
  -fsanitize=address,undefined -fno-omit-frame-pointer -DARDUINO_ARCH_ESP32 \
  -I"$sensor_test_root/sensor_stubs" "$sensor_test_root/sensor_test.cpp" \
  -o "$sensor_test_dir/sensors"
"$sensor_test_dir/sensors"
