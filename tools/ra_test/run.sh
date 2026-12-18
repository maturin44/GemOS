#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="/tmp/gemos_ra_test_build"
VER="$(head -n 1 "$REPO_ROOT/VERSION" | tr -d '[:space:]')"

mkdir -p "$BUILD_DIR"
RC_DEFS=(
    -DRC_CLIENT_SUPPORTS_HASH=1
    -DRC_DISABLE_LUA=1
    -DRC_NO_THREADS=1
    -DRC_HASH_NO_ENCRYPTED=1
    -DRC_HASH_NO_ZIP=1
)

while IFS= read -r src; do
    obj="$BUILD_DIR/$(basename "$src" .c).o"
    if [[ ! -f "$obj" || "$src" -nt "$obj" ]]; then
        gcc -O2 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter \
            -Wno-missing-field-initializers -Wno-format-truncation \
            "${RC_DEFS[@]}" \
            -I"$REPO_ROOT/components/rcheevos/include" \
            -I"$REPO_ROOT/components/rcheevos/src" \
            -c "$src" -o "$obj"
    fi
done < <(find "$REPO_ROOT/components/rcheevos/src" -name '*.c' | sort)

g++ -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter \
    -DGEMOS_RA_HOST_TEST -DGEM_OS_VERSION="\"${VER}\"" \
    "${RC_DEFS[@]}" \
    -I"$REPO_ROOT/tools/ui_harness/stubs" \
    -I"$REPO_ROOT/components/rcheevos/include" \
    -I"$REPO_ROOT/components/rcheevos/src" \
    -I"$REPO_ROOT/main" \
    "$REPO_ROOT/main/net/ra_mem.cpp" \
    "$REPO_ROOT/main/net/ra_client.cpp" \
    "$SCRIPT_DIR/test_ra.cpp" \
    "$BUILD_DIR"/*.o \
    -o "$BUILD_DIR/test_ra" -lpthread

"$BUILD_DIR/test_ra"

# Differential trigger fidelity test: prove 100.0% bit-for-bit identical evaluation between
# stock rcheevos and RC_COMPACT_CONDITIONS (20-byte packed conditions + trailing ext_hits).
SIM_DIR="/tmp/gemos_ra_sram_sim_build"
mkdir -p "$SIM_DIR"
SIM_DEFS=("${RC_DEFS[@]}" -DRC_TEST_MEM_CAP=1)

while IFS= read -r src; do
    obj="$SIM_DIR/$(basename "$src" .c).o"
    if [[ ! -f "$obj" || "$src" -nt "$obj" ]]; then
        gcc -O2 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter \
            -Wno-missing-field-initializers -Wno-format-truncation \
            "${SIM_DEFS[@]}" \
            -I"$REPO_ROOT/components/rcheevos/include" \
            -I"$REPO_ROOT/components/rcheevos/src" \
            -c "$src" -o "$obj"
    fi
done < <(find "$REPO_ROOT/components/rcheevos/src" -name '*.c' | sort)

echo "[DIFF] Running stock vs RC_COMPACT_CONDITIONS differential trigger fidelity test..."
g++ -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter \
    "${RC_DEFS[@]}" \
    -I"$REPO_ROOT/components/rcheevos/include" \
    -I"$REPO_ROOT/components/rcheevos/src" \
    "$SCRIPT_DIR/test_diff_triggers.cpp" "$BUILD_DIR"/*.o \
    -o "$BUILD_DIR/test_diff_stock" -lm
g++ -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter \
    "${SIM_DEFS[@]}" \
    -I"$REPO_ROOT/components/rcheevos/include" \
    -I"$REPO_ROOT/components/rcheevos/src" \
    "$SCRIPT_DIR/test_diff_triggers.cpp" "$SIM_DIR"/*.o \
    -o "$SIM_DIR/test_diff_compact" -lm
"$BUILD_DIR/test_diff_stock" > "$BUILD_DIR/diff_stock.out"
"$SIM_DIR/test_diff_compact" > "$SIM_DIR/diff_compact.out"
diff -u "$BUILD_DIR/diff_stock.out" "$SIM_DIR/diff_compact.out"
echo "[DIFF] PASS: $(wc -l < "$BUILD_DIR/diff_stock.out") trace lines 100.0% bit-for-bit identical!"

# Option 1: Verify SD-paged CheatEngine catalog (0 B RAM when 0 cheats enabled)
echo "[CHEATS] Running Option 1 SD-paged CheatEngine unit test..."
g++ -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
    -DGEM_OS_VERSION="\"${VER}\"" \
    -I"$SCRIPT_DIR/cheat_stubs" \
    -I"$REPO_ROOT/tools/ui_harness/stubs" \
    -I"$REPO_ROOT/main" \
    "$REPO_ROOT/main/core/cheats.cpp" \
    "$REPO_ROOT/main/net/paged_inflate.cpp" \
    "$REPO_ROOT/main/ui/i18n.cpp" \
    "$SCRIPT_DIR/test_cheats_paged.cpp" \
    -o "$BUILD_DIR/test_cheats_paged"
"$BUILD_DIR/test_cheats_paged"

# Also run the capped ESP32-S3 internal SRAM heap simulator (with -DRC_TEST_MEM_CAP
# and link-time malloc/calloc/realloc/free interception) to prevent SRAM regression.
g++ -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter \
    -DGEMOS_RA_HOST_TEST -DGEM_OS_VERSION="\"${VER}\"" \
    "${SIM_DEFS[@]}" \
    -I"$REPO_ROOT/tools/ui_harness/stubs" \
    -I"$REPO_ROOT/components/rcheevos/include" \
    -I"$REPO_ROOT/components/rcheevos/src" \
    -I"$REPO_ROOT/main" \
    "$REPO_ROOT/main/net/ra_mem.cpp" \
    "$REPO_ROOT/main/net/ra_client.cpp" \
    "$SCRIPT_DIR/test_sram_sim.cpp" \
    "$SIM_DIR"/*.o \
    -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free \
    -o "$SIM_DIR/test_sram_sim" -lpthread

exec "$SIM_DIR/test_sram_sim"
