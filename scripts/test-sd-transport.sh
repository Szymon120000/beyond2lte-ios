#!/usr/bin/env bash
# Host tests for the SD card path: the data path against a model of the
# DesignWare host, then the two-disk BSD adapter. No device is accessed.
set -euo pipefail
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build_dir="${BUILD_DIR:-$repo_root/out/tests}"
mkdir -p "$build_dir"
"${CC:-clang}" -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
  -I"$repo_root/xnu-overlay/bsd/dev" "$repo_root/tests/sd_protocol_test.c" \
  -o "$build_dir/sd_protocol_test"
"$build_dir/sd_protocol_test"
python3 "$repo_root/tests/test_ufs_disk.py" "${XNU_PATH:-$repo_root/xnu}" --overlay
