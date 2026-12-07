#!/usr/bin/env bash
set -euo pipefail

ESP_IDF_VERSION="v6.1.1"
ESP_IDF_DIR="$HOME/esp/esp-idf"
ESP_IDF_ENV_FILE="$HOME/.esp-idf-env.sh"

# 1. Install missing Ubuntu build dependencies for ESP-IDF
missing_pkgs=()
for pkg in git wget flex bison gperf cmake ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0 python3-venv; do
  dpkg -s "$pkg" >/dev/null 2>&1 || missing_pkgs+=("$pkg")
done

if [ "${#missing_pkgs[@]}" -gt 0 ]; then
  sudo DEBIAN_FRONTEND=noninteractive apt-get update
  sudo DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "${missing_pkgs[@]}"
fi

# 2. Clone ESP-IDF if not already present
mkdir -p "$HOME/esp"
if [ ! -d "$ESP_IDF_DIR/.git" ]; then
  git clone -b "$ESP_IDF_VERSION" --depth 1 --recursive --shallow-submodules \
    https://github.com/espressif/esp-idf.git "$ESP_IDF_DIR"
fi

# 3. Install ESP32-S3 toolchain and Python environment using base Python
clean_path=$(printf '%s' "$PATH" | tr ':' '\n' | grep -v "^$HOME/\.espressif/" | paste -sd ':' -)
PATH="$clean_path" env -u IDF_PYTHON_ENV_PATH -u IDF_PATH -u ESP_IDF_VERSION \
  "$ESP_IDF_DIR/install.sh" esp32s3

# 4. Persist ESP-IDF environment for both interactive and non-interactive shells
sed -i '/case \$- in/,/esac/d' "$HOME/.bashrc" 2>/dev/null || true

idf_exports=$(
  PATH="$clean_path" env -u IDF_PYTHON_ENV_PATH -u ESP_IDF_VERSION -u OPENOCD_SCRIPTS -u ESP_ROM_ELF_DIR \
    IDF_PATH="$ESP_IDF_DIR" "$ESP_IDF_DIR/tools/idf_tools.py" export --format=shell \
    | sed 's/;export IDF_DEACTIVATE_FILE_PATH=[^;]*//'
)

cat > "$ESP_IDF_ENV_FILE" <<EOF
if [[ ":\$PATH:" != *":$ESP_IDF_DIR/tools:"* ]]; then
  export IDF_PATH="$ESP_IDF_DIR"
  export IDF_CCACHE_ENABLE=1
  $idf_exports
fi
EOF

bashrc_line='[ -f "$HOME/.esp-idf-env.sh" ] && source "$HOME/.esp-idf-env.sh"'
grep -qxF "$bashrc_line" "$HOME/.bashrc" || echo "$bashrc_line" >> "$HOME/.bashrc"
