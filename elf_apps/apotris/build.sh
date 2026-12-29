#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
G3K_DIR="$(cd "$ROOT_DIR/../.." && pwd)"
TAB5_DIR="$ROOT_DIR/tab5"
TP_DIR="$ROOT_DIR/third_party"
BUILD_DIR="$ROOT_DIR/build"
GEN_DIR="$BUILD_DIR/generated"
OBJ_DIR="$BUILD_DIR/obj"

export IDF_PYTHON_ENV_PATH="${IDF_PYTHON_ENV_PATH:-/Users/n/.espressif/python_env/idf5.5_py3.9_env}"
source /Users/n/esp/esp-idf-5.5.6/export.sh >/dev/null 2>&1

CC=riscv32-esp-elf-gcc
CXX=riscv32-esp-elf-g++
STRIP=riscv32-esp-elf-strip
NM=riscv32-esp-elf-nm

mkdir -p "$TP_DIR" "$GEN_DIR" "$OBJ_DIR"

if [ ! -d "$TP_DIR/apotris/.git" ]; then
    git clone --no-checkout https://gitea.com/akouzoukos/apotris.git "$TP_DIR/apotris"
    git -C "$TP_DIR/apotris" checkout c0b7d1a5ca7475a429666632807d1e471b8d144b
fi
if [ ! -d "$TP_DIR/tilengine/.git" ]; then
    git clone --no-checkout https://gitea.com/Apotris/Tilengine.git "$TP_DIR/tilengine"
    git -C "$TP_DIR/tilengine" checkout 114c5e794c39cc8e8a3db36eec6eb3442cdd08ed
fi
if [ ! -d "$TP_DIR/font8x8/.git" ]; then
    git clone --no-checkout https://github.com/dhepper/font8x8.git "$TP_DIR/font8x8"
    git -C "$TP_DIR/font8x8" checkout 8e279d2d864e79128e96188a6b9526cfa3fbfef9
fi

python3 "$TAB5_DIR/prepare.py" \
    "$TP_DIR/apotris" \
    "$GEN_DIR" \
    "$TP_DIR/font8x8/font8x8_basic.h" \
    "$TP_DIR/tilengine"

# Re-enable main menu "Quit" so it exits the ELF app cleanly back to Gadget3000 Launcher
python3 - "$GEN_DIR/menu_system.cpp" << 'PY'
import sys
p = sys.argv[1]
s = open(p, "r").read()
old = '    } else if (str == "Quit") {\n        return;'
new = '    } else if (str == "Quit") {\n        quit();\n        return;'
assert old in s, "Expected Quit branch in menu_system.cpp"
open(p, "w").write(s.replace(old, new, 1))
PY

# Minimal stub sdkconfig.h + esp_err.h so tab5_settings.hpp compiles cleanly without full IDF headers
cat > "$GEN_DIR/sdkconfig.h" << 'EOF'
#pragma once
EOF
cat > "$GEN_DIR/esp_err.h" << 'EOF'
#pragma once
typedef int esp_err_t;
#define ESP_OK 0
EOF

COMMON_FLAGS=(
    -march=rv32imafc_zicsr_zifencei
    -mabi=ilp32f
    -fPIC
    -ffunction-sections
    -fdata-sections
    -fvisibility=hidden
    -DTAB5
    -DTE
    -DTAB5_TILE_SCALE=1
    -DSTBI_NO_THREAD_LOCALS
    -I"$G3K_DIR/main"
    -I"$TAB5_DIR"
    -I"$GEN_DIR"
    -I"$TP_DIR/tilengine/include"
    -I"$TP_DIR/tilengine/src"
    -I"$TP_DIR/apotris/include"
)

C_FLAGS=(
    "${COMMON_FLAGS[@]}"
    -DTLN_EXCLUDE_WINDOW
    -O3
    -Wno-error
    -Wno-incompatible-pointer-types
    -Wno-address
    -Wno-parentheses
    -Wno-unused-label
)

CXX_FLAGS=(
    "${COMMON_FLAGS[@]}"
    -std=gnu++17
    -O2
    -fno-exceptions
    -Wno-error
    -Wno-address
    -Wno-parentheses
    -Wno-unknown-pragmas
    -Wno-unused-label
)

C_SRCS=(
    "$GEN_DIR/qrcodegen.c"
    "$GEN_DIR/tilengine_draw.c"
    "$GEN_DIR/tilengine_palette.c"
    "$TP_DIR/apotris/source/xoshiro128plusplus.c"
    "$TAB5_DIR/rgb565_blitters.c"
)

for f in "$TP_DIR/tilengine/src"/*.c; do
    base="$(basename "$f")"
    case "$base" in
        Test.c|Draw.c|Palette.c|Blitters.c) continue ;;
        *) C_SRCS+=("$f") ;;
    esac
done

CXX_SRCS=(
    "$ROOT_DIR/src/g3k_apotris_bridge.cpp"
    "$GEN_DIR/entry.cpp"
    "$GEN_DIR/renderer.cpp"
    "$GEN_DIR/menu_system.cpp"
    "$GEN_DIR/assets.cpp"
    "$GEN_DIR/text.cpp"
    "$GEN_DIR/saving.cpp"
    "$GEN_DIR/screen_menu.cpp"
    "$GEN_DIR/scene.cpp"
    "$GEN_DIR/screen_credits.cpp"
    "$GEN_DIR/screen_play_options.cpp"
    "$GEN_DIR/game.cpp"
    "$GEN_DIR/game_menus.cpp"
    "$GEN_DIR/rumble_patterns.cpp"
    "$GEN_DIR/screen_controls.cpp"
)

for mod in blockEngine bot descriptions multiplayer multiplayerClasses \
           matchmakingQueue prng screenAudio screenColorEditor screenException \
           screenGraphics screenHandling screenMultiplayerResults screenSkinEditor \
           skinFile sprites stb_impl tetromino; do
    CXX_SRCS+=("$TP_DIR/apotris/source/${mod}.cpp")
done

OBJS=()
echo "[*] Compiling ${#C_SRCS[@]} C + ${#CXX_SRCS[@]} C++ units for ESP32-P4 ELF..."
PIDS=()
for src in "${C_SRCS[@]}"; do
    base="$(basename "$src" .c)"
    obj="$OBJ_DIR/c_${base}.o"
    OBJS+=("$obj")
    if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ]; then
        "$CC" "${C_FLAGS[@]}" -c "$src" -o "$obj" &
        PIDS+=($!)
        if [ "${#PIDS[@]}" -ge 8 ]; then
            wait "${PIDS[0]}"
            PIDS=("${PIDS[@]:1}")
        fi
    fi
done
for src in "${CXX_SRCS[@]}"; do
    base="$(basename "$src" .cpp)"
    obj="$OBJ_DIR/cxx_${base}.o"
    OBJS+=("$obj")
    if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ]; then
        "$CXX" "${CXX_FLAGS[@]}" -c "$src" -o "$obj" &
        PIDS+=($!)
        if [ "${#PIDS[@]}" -ge 8 ]; then
            wait "${PIDS[0]}"
            PIDS=("${PIDS[@]:1}")
        fi
    fi
done
for pid in "${PIDS[@]}"; do wait "$pid"; done

OUT_ELF="$BUILD_DIR/apotris.elf"
echo "[*] Linking $OUT_ELF..."
"$CXX" \
    -march=rv32imafc_zicsr_zifencei \
    -mabi=ilp32f \
    -nostartfiles \
    -nostdlib \
    -fPIC \
    -shared \
    -e app_main \
    -Wl,-u,g3k_elf_meta \
    -Wl,--gc-sections \
    -Wl,--strip-all \
    -Wl,--strip-debug \
    -Wl,--strip-discarded \
    "${OBJS[@]}" \
    -o "$OUT_ELF"

"$STRIP" \
    --strip-unneeded \
    --remove-section=.comment \
    --remove-section=.dynamic \
    --remove-section=.riscv.attributes \
    "$OUT_ELF"

cp -f "$GEN_DIR/effects.pcm" "$BUILD_DIR/effects.pcm"
cp -f "$ROOT_DIR/app.json" "$BUILD_DIR/app.json"

echo "[+] Built $OUT_ELF ($(wc -c < "$OUT_ELF" | tr -d ' ') bytes)"
echo "[+] Copied $BUILD_DIR/effects.pcm ($(wc -c < "$BUILD_DIR/effects.pcm" | tr -d ' ') bytes)"
echo "[*] Undefined symbols imported by apotris.elf:"
"$NM" -u "$OUT_ELF"
