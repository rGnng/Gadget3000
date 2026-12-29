#!/usr/bin/env bash
# Run after idf.py build has fetched LVGL. No device or ESP-IDF environment needed.
set -eu
cd "$(dirname "$0")/../.."
lvgl="$PWD/managed_components/lvgl__lvgl"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cmake -S "$lvgl" -B "$tmp/lv" -DLV_CONF_SKIP=ON -DCMAKE_C_FLAGS=-DLV_MEM_SIZE=1048576 \
    -DCONFIG_LV_BUILD_DEMOS=OFF -DCONFIG_LV_BUILD_EXAMPLES=OFF
cmake --build "$tmp/lv" --target lvgl --parallel 6

mkdir "$tmp/freertos"
touch "$tmp"/{sdkconfig,esp_log,freertos/FreeRTOS,freertos/semphr}.h
printf '#pragma once\ntypedef int esp_err_t;\n' > "$tmp/esp_err.h"
cc -std=gnu11 -Wno-deprecated-declarations -DLV_CONF_SKIP -DLV_MEM_SIZE=1048576 \
    -I"$tmp" -Imain -I"$lvgl" -I"$lvgl/include" -I"$lvgl/include/lvgl" \
    tests/elf_config/check.c "$tmp/lv/liblvgl.a" -lm -o "$tmp/check"
"$tmp/check"
