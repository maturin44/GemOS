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

# Also run the capped 153 KiB ESP32-S3 internal SRAM heap simulator (with -DRC_TEST_MEM_CAP
# and link-time malloc/calloc/realloc/free interception) to prevent SRAM regression.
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
