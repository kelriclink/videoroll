#!/usr/bin/env bash
set -euo pipefail
build=$(realpath "${1:?pass the default CMake build directory}")
out=$(mktemp -d /tmp/vr-bili-native-queue-build-XXXXXX)
trap '[[ "$out" == /tmp/vr-bili-native-queue-build-* && ! -L "$out" ]] && rm -f -- "$out/fixture" && rmdir -- "$out"' EXIT
read -r -a deps <<< "$(pkg-config --libs libpq libcurl openssl icu-uc expat libzip)"
"${CC:-cc}" -std=gnu17 -Wall -Wextra -Iinclude tests/bilibili_native_queue_fixture.c \
    -Wl,--wrap=curl_easy_perform -Wl,--start-group "$build"/libvr_*.a -Wl,--end-group \
    "${deps[@]}" -pthread -lm -o "$out/fixture"
export PYTHONDONTWRITEBYTECODE=1 VIDEOROLL_C_TEST_BINARY="$build/videoroll-c"
unshare -mn -- python3 tests/bilibili_native_queue_fixture.py "$out/fixture"
