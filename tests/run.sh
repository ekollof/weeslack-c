#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
build_dir=$(mktemp -d)
trap 'rm -rf "$build_dir"' EXIT
read -r -a pkg_cflags <<< "$(pkg-config --cflags weechat json-c openssl libcurl lmdb)"
read -r -a pkg_libs <<< "$(pkg-config --libs json-c openssl libcurl lmdb)"
for test_name in http_queue ws_writes workspace_identity cache_format; do
    "${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE \
        -Wall -Wextra -Werror -pedantic -ffunction-sections -fdata-sections \
        "${pkg_cflags[@]}" "tests/$test_name.c" -Wl,--gc-sections \
        -L. -l:weeslack.so "-Wl,-rpath,$PWD" "${pkg_libs[@]}" \
        -o "$build_dir/$test_name"
    "$build_dir/$test_name"
done
