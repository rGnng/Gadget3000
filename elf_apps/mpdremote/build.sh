#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
G3K_DIR="$(cd "$ROOT_DIR/../.." && pwd)"
BUILD_DIR="$ROOT_DIR/build"
OBJ_DIR="$BUILD_DIR/obj"

export IDF_PYTHON_ENV_PATH="${IDF_PYTHON_ENV_PATH:-/Users/n/.espressif/python_env/idf5.5_py3.9_env}"
source /Users/n/esp/esp-idf-5.5.6/export.sh >/dev/null 2>&1

CC=riscv32-esp-elf-gcc
STRIP=riscv32-esp-elf-strip
NM=riscv32-esp-elf-nm

IDF_COMP="$IDF_PATH/components"
LVGL_DIR="$G3K_DIR/managed_components/lvgl__lvgl"
G3K_CFG_DIR="$G3K_DIR/build/config"

if [ ! -f "$G3K_CFG_DIR/sdkconfig.h" ]; then
    echo "[!] Missing $G3K_CFG_DIR/sdkconfig.h — run idf.py build in Gadget3000 first."
    exit 1
fi

mkdir -p "$OBJ_DIR"

COMMON_FLAGS=(
    -march=rv32imafc_zicsr_zifencei
    -mabi=ilp32f
    -fPIC
    -ffunction-sections
    -fdata-sections
    -fvisibility=hidden
    -O2
    -DESP_PLATFORM=1
    -DLV_LVGL_H_INCLUDE_SIMPLE=1
    -DSTBI_NO_THREAD_LOCALS
    -Wno-error
    -Wno-unused-function
    -Wno-unused-variable
    -Wno-unused-parameter
    -Wno-missing-field-initializers
    -Wno-format-truncation
    -I"$G3K_CFG_DIR"
    -I"$ROOT_DIR/src"
    -I"$ROOT_DIR/app/ui"
    -I"$ROOT_DIR/app/backend"
    -I"$ROOT_DIR/app/mpd"
    -I"$ROOT_DIR/vendor/cjson"
    -I"$ROOT_DIR/vendor/tjpgd"
    -I"$ROOT_DIR/vendor/stb"
    -I"$G3K_DIR/main"
    -I"$LVGL_DIR"
    -I"$LVGL_DIR/src"
    -I"$IDF_COMP/esp_common/include"
    -I"$IDF_COMP/esp_system/include"
    -I"$IDF_COMP/esp_system/port/soc"
    -I"$IDF_COMP/esp_system/port/include/riscv"
    -I"$IDF_COMP/esp_rom/include"
    -I"$IDF_COMP/esp_rom/esp32p4/include"
    -I"$IDF_COMP/esp_rom/esp32p4/include/esp32p4"
    -I"$IDF_COMP/esp_mm/include"
    -I"$IDF_COMP/esp_hw_support/include"
    -I"$IDF_COMP/esp_hw_support/include/esp_private"
    -I"$IDF_COMP/esp_hw_support/include/soc"
    -I"$IDF_COMP/esp_hw_support/include/soc/esp32p4"
    -I"$IDF_COMP/esp_hw_support/port/esp32p4/include"
    -I"$IDF_COMP/esp_timer/include"
    -I"$IDF_COMP/esp_driver_ppa/include"
    -I"$IDF_COMP/heap/include"
    -I"$IDF_COMP/log/include"
    -I"$IDF_COMP/hal/include"
    -I"$IDF_COMP/hal/platform_port/include"
    -I"$IDF_COMP/hal/esp32p4/include"
    -I"$IDF_COMP/soc/include"
    -I"$IDF_COMP/soc/esp32p4"
    -I"$IDF_COMP/soc/esp32p4/include"
    -I"$IDF_COMP/soc/esp32p4/register/hw_ver1"
    -I"$IDF_COMP/riscv/include"
    -I"$IDF_COMP/freertos/FreeRTOS-Kernel/include"
    -I"$IDF_COMP/freertos/FreeRTOS-Kernel/include/freertos"
    -I"$IDF_COMP/freertos/FreeRTOS-Kernel/portable/riscv/include"
    -I"$IDF_COMP/freertos/FreeRTOS-Kernel/portable/riscv/include/freertos"
    -I"$IDF_COMP/freertos/esp_additions/include"
    -I"$IDF_COMP/freertos/esp_additions/include/freertos"
    -I"$IDF_COMP/freertos/config/include"
    -I"$IDF_COMP/freertos/config/include/freertos"
    -I"$IDF_COMP/freertos/config/riscv/include"
    -I"$IDF_COMP/freertos/config/riscv/include/freertos"
    -I"$IDF_COMP/lwip/include"
    -I"$IDF_COMP/lwip/include/apps"
    -I"$IDF_COMP/lwip/include/apps/sntp"
    -I"$IDF_COMP/lwip/lwip/src/include"
    -I"$IDF_COMP/lwip/port/include"
    -I"$IDF_COMP/lwip/port/freertos/include"
    -I"$IDF_COMP/lwip/port/esp32xx/include"
    -I"$IDF_COMP/lwip/port/esp32xx/include/arch"
    -I"$IDF_COMP/newlib/platform_include"
)

C_SRCS=(
    "$ROOT_DIR/src/g3k_mpdremote_bridge.c"
    "$ROOT_DIR/src/app_config.c"
    "$ROOT_DIR/src/mpd_client.c"
    "$ROOT_DIR/src/thumb_cache.c"
    "$ROOT_DIR/src/jpeg_thumbnail.c"
    "$ROOT_DIR/src/star_store.c"
    "$ROOT_DIR/app/mpd/mpd_wire.c"
    "$ROOT_DIR/app/backend/mock_player.c"
    "$ROOT_DIR/app/backend/media_index.c"
    "$ROOT_DIR/app/backend/screen_idle.c"
    "$ROOT_DIR/app/backend/np_battery.c"
    "$ROOT_DIR/app/backend/fast_scroll.c"
    "$ROOT_DIR/app/backend/cover_gradient.c"
    "$ROOT_DIR/app/backend/cover_gradient_math.c"
    "$ROOT_DIR/app/ui/ui.c"
    "$ROOT_DIR/app/ui/theme.c"
    "$ROOT_DIR/vendor/cjson/cJSON.c"
    "$ROOT_DIR/vendor/tjpgd/tjpgd.c"
)

for f in "$ROOT_DIR/app/ui/fonts"/*.c; do
    C_SRCS+=("$f")
done

OBJS=()
echo "[*] Compiling ${#C_SRCS[@]} C units for MPD Remote ESP32-P4 ELF..."
PIDS=()
for src in "${C_SRCS[@]}"; do
    rel="${src#$ROOT_DIR/}"
    key="${rel//\//_}"
    obj="$OBJ_DIR/${key%.c}.o"
    OBJS+=("$obj")
    if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ]; then
        "$CC" "${COMMON_FLAGS[@]}" -c "$src" -o "$obj" &
        PIDS+=($!)
        if [ "${#PIDS[@]}" -ge 8 ]; then
            wait "${PIDS[0]}"
            PIDS=("${PIDS[@]:1}")
        fi
    fi
done
for pid in "${PIDS[@]}"; do wait "$pid"; done

OUT_ELF="$BUILD_DIR/mpdremote.elf"
OUT_UNSTRIPPED="$BUILD_DIR/mpdremote.unstripped.elf"
echo "[*] Linking $OUT_ELF..."
"$CC" \
    -march=rv32imafc_zicsr_zifencei \
    -mabi=ilp32f \
    -nostartfiles \
    -nostdlib \
    -fPIC \
    -shared \
    -e app_main \
    -Wl,-u,g3k_elf_meta \
    -Wl,--gc-sections \
    "${OBJS[@]}" \
    -o "$OUT_UNSTRIPPED"

cp -f "$OUT_UNSTRIPPED" "$OUT_ELF"
"$STRIP" \
    --strip-all \
    --strip-unneeded \
    --remove-section=.comment \
    --remove-section=.dynamic \
    --remove-section=.riscv.attributes \
    "$OUT_ELF"

cp -f "$ROOT_DIR/app.json" "$BUILD_DIR/app.json"

echo "[+] Built $OUT_ELF ($(wc -c < "$OUT_ELF" | tr -d ' ') bytes)"
echo "[*] Undefined symbols imported by mpdremote.elf:"
"$NM" -u "$OUT_UNSTRIPPED" | awk '{print $2}' | sort -u
