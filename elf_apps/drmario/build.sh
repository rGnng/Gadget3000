#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
G3K_DIR="$(cd "$ROOT_DIR/../.." && pwd)"
BUILD_DIR="$ROOT_DIR/build"
GEN_DIR="$BUILD_DIR/generated"
OBJ_DIR="$BUILD_DIR/obj"

DRMARIO_ROM="${DRMARIO_ROM:-/Users/n/Downloads/drmarioast/Dr. Mario (Japan, USA) (Rev 1).nes}"
DRMARIO_SPC="${DRMARIO_SPC:-/Users/n/Downloads/drmarioast/analysis/out/snes/audio/spc_ram.bin}"

if [ ! -f "$DRMARIO_ROM" ]; then
    echo "[!] Missing Dr. Mario NES ROM: $DRMARIO_ROM"
    echo "    Set DRMARIO_ROM=/path/to/drmario.nes and re-run."
    exit 1
fi

export IDF_PYTHON_ENV_PATH="${IDF_PYTHON_ENV_PATH:-/Users/n/.espressif/python_env/idf5.5_py3.9_env}"
source /Users/n/esp/esp-idf-5.5.6/export.sh >/dev/null 2>&1

CXX=riscv32-esp-elf-g++
STRIP=riscv32-esp-elf-strip
NM=riscv32-esp-elf-nm

mkdir -p "$GEN_DIR" "$OBJ_DIR"

# Step 1: Extract NES ROM graphics/nametables/PRG locally into build/generated/ (gitignored)
if [ ! -f "$GEN_DIR/nes_rom_assets.h" ] || [ ! -f "$GEN_DIR/drmario_prg.bin" ]; then
    echo "[*] Extracting NES ROM assets into $GEN_DIR..."
    python3 "$ROOT_DIR/tools/nes_rom_extract.py" --rom "$DRMARIO_ROM" --out-dir "$GEN_DIR"
fi

# Step 2: Convert NES 2A03 (+ optional SNES SPC700) music & SFX into IMA-ADPCM/PCM headers
if [ ! -f "$GEN_DIR/nes_music_adpcm.h" ] || [ ! -f "$GEN_DIR/nes_sfx_pcm.h" ]; then
    echo "[*] Building host nes_music_convert tool..."
    clang++ -O2 -std=c++17 $(pkg-config --cflags --libs libgme) \
        "$ROOT_DIR/tools/nes_music_convert.cpp" \
        -o "$BUILD_DIR/nes_music_convert"
    echo "[*] Converting NES/SNES BGM + SFX..."
    if [ -f "$DRMARIO_SPC" ]; then
        "$BUILD_DIR/nes_music_convert" --prg "$GEN_DIR/drmario_prg.bin" --spc "$DRMARIO_SPC" --out-dir "$GEN_DIR"
    else
        "$BUILD_DIR/nes_music_convert" --prg "$GEN_DIR/drmario_prg.bin" --out-dir "$GEN_DIR"
    fi
fi

CXX_FLAGS=(
    -march=rv32imafc_zicsr_zifencei
    -mabi=ilp32f
    -fPIC
    -ffunction-sections
    -fdata-sections
    -fvisibility=hidden
    -std=gnu++17
    -O3
    -fno-exceptions
    -fno-rtti
    -Wno-error
    -I"$G3K_DIR/main"
    -I"$ROOT_DIR/src"
    -I"$GEN_DIR"
)

CXX_SRCS=(
    "$ROOT_DIR/src/g3k_drmario_bridge.cpp"
    "$ROOT_DIR/src/drmario_game.cpp"
    "$ROOT_DIR/src/nes_ppu_render.cpp"
)

OBJS=()
echo "[*] Compiling ${#CXX_SRCS[@]} C++ units for Dr. Mario ESP32-P4 ELF..."
for src in "${CXX_SRCS[@]}"; do
    base="$(basename "$src" .cpp)"
    obj="$OBJ_DIR/${base}.o"
    OBJS+=("$obj")
    "$CXX" "${CXX_FLAGS[@]}" -c "$src" -o "$obj"
done

OUT_ELF="$BUILD_DIR/drmario.elf"
OUT_UNSTRIPPED="$BUILD_DIR/drmario.unstripped.elf"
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
echo "[*] Undefined symbols imported by drmario.elf:"
"$NM" -u "$OUT_UNSTRIPPED" | awk '{print $2}' | sort -u
