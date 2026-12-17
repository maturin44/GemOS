#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BIN="$SCRIPT_DIR/harness"

VERSION_STR="1.1.9"
if [[ -f "$REPO_ROOT/VERSION" ]]; then
    VERSION_STR="$(head -n 1 "$REPO_ROOT/VERSION" | tr -d '[:space:]')"
fi

BUILD_ONLY=0
RUN_ARGS=()
HAS_OUT_ARG=0
for arg in "$@"; do
    if [[ "$arg" == "--build-only" ]]; then
        BUILD_ONLY=1
    else
        if [[ "$arg" == "--out" ]]; then
            HAS_OUT_ARG=1
        fi
        RUN_ARGS+=("$arg")
    fi
done

if [[ $HAS_OUT_ARG -eq 0 ]]; then
    RUN_ARGS+=(--out "$SCRIPT_DIR/out")
fi

compile_harness() {
    local tmp_bin="${BIN}.tmp.$$"
    local log_file="${SCRIPT_DIR}/.build.log.$$"
    local status=0

    g++ -std=gnu++20 -O2 -Wall -Wextra -Wno-missing-field-initializers \
        -DGEMOS_UI_HARNESS \
        -DGEMOS_RA_HOST_TEST \
        -DGEM_OS_VERSION="\"${VERSION_STR}\"" \
        -I"$SCRIPT_DIR/stubs" \
        -I"$REPO_ROOT/main" \
        "$REPO_ROOT/main/ui/menu_renderer.cpp" \
        "$REPO_ROOT/main/ui/i18n.cpp" \
        "$REPO_ROOT/main/ui/font_unicode.cpp" \
        "$REPO_ROOT/main/core/heatshrink.cpp" \
        "$SCRIPT_DIR/harness_main.cpp" \
        -lpng -lz \
        -o "$tmp_bin" 2>"$log_file" || status=$?

    if [[ $status -eq 0 ]]; then
        mv -f "$tmp_bin" "$BIN"
        if [[ -s "$log_file" ]]; then
            cat "$log_file" >&2
        fi
        rm -f "$log_file"
        return 0
    fi

    rm -f "$tmp_bin"
    cat "$log_file" >&2
    rm -f "$log_file"
    return $status
}

# Resilient build loop: if menu_renderer.cpp or i18n tables are mid-edit by another agent,
# wait briefly and retry up to 4 times before failing.
MAX_ATTEMPTS=4
attempt=1
while true; do
    echo "[ui_harness] Building host harness (GEM OS v${VERSION_STR}, attempt ${attempt}/${MAX_ATTEMPTS})..."
    if compile_harness; then
        echo "[ui_harness] Build OK -> $BIN"
        break
    fi
    if [[ $attempt -ge $MAX_ATTEMPTS ]]; then
        echo "[ui_harness] Build failed after ${MAX_ATTEMPTS} attempts." >&2
        exit 1
    fi
    echo "[ui_harness] Build hit an error (possibly concurrent edit in main/ui/); retrying in 3s..." >&2
    sleep 3
    attempt=$((attempt + 1))
done

if [[ $BUILD_ONLY -eq 1 ]]; then
    exit 0
fi

exec "$BIN" "${RUN_ARGS[@]}"
