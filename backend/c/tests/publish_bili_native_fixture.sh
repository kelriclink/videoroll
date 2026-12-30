#!/usr/bin/env bash
set -euo pipefail

# Run from backend/c with an existing native CMake build directory.
build=$(realpath "${1:?pass the existing CMake build directory}")
mode=${2:-wire}
[[ $# -le 2 && ( "$mode" == wire || "$mode" == --media ) ]]
out=$(mktemp -d /tmp/vr-bili-native-build-XXXXXX)
cleanup() {
    if [[ "$out" == /tmp/vr-bili-native-build-* && -d "$out" && ! -L "$out" ]]; then
        rm -f -- "$out/fixture" "$out/ordinary" "$out/bridge.o" "$out/native.o"
        rmdir -- "$out"
    fi
}
trap cleanup EXIT

cc=${CC:-cc}
common=(-g -std=gnu17 -Wall -Wno-misleading-indentation -Iinclude -Ithird_party/yyjson/src -Isrc/services)
qualified=(-DVR_ENABLE_QUALIFIED_BILI_WIRE_DRAFT=1 -DVR_ENABLE_QUALIFIED_BILI_OBSERVED_WORKER=1)
bridge=-DVR_ENABLE_QUALIFIED_BILI_WIRE_BRIDGE=1
test_only=-DVR_TEST_ONLY_PUBLISH_BILI_NATIVE=1
prerequisites=(src/services/bilibili_worker_observed_draft.c src/services/bilibili_wire_draft.c src/services/worker_failure.c)
libs=("$build"/libvr_*.a)
for lib in "${libs[@]}"; do test -f "$lib"; done
pkg=$(pkg-config --libs libpq libcurl openssl icu-uc expat)
read -r -a system_libs <<< "$pkg"
link=(-Wl,--wrap=vr_bili_worker_consume_credential,--wrap=vr_publish_review_ensure_approved,--wrap=curl_easy_perform
      -Wl,--start-group "${libs[@]}" -Wl,--end-group "${system_libs[@]}" -pthread -lm)

test_sources=(tests/publish_bili_native_fixture.c "${prerequisites[@]}")
"$cc" "${common[@]}" "${qualified[@]}" "$bridge" "$test_only" "${test_sources[@]}" src/services/publish_bili_native.c src/services/bilibili_worker_wire_bridge.c "${link[@]}" -o "$out/fixture"

# Even the legacy qualified flag cannot open the ordinary registry gate.
"$cc" "${common[@]}" "$bridge" -c src/services/bilibili_worker_wire_bridge.c -o "$out/bridge.o"
"$cc" "${common[@]}" -c src/services/publish_bili_native.c -o "$out/native.o"
nm -g "$out/bridge.o" "$out/native.o" | awk '/vr_bili_worker_wire_bridge_fixture|vr_bili_native_fixture_no_network/{bad=1} END{exit bad}'
"$cc" "${common[@]}" "${qualified[@]}" "$test_only" "${test_sources[@]}" "$out/bridge.o" "$out/native.o" "${link[@]}" -o "$out/ordinary"

export PYTHONDONTWRITEBYTECODE=1
if [[ "$mode" == --media ]]; then
    VIDEOROLL_C_TEST_BINARY="$build/videoroll-c" unshare -mn -- python3 tests/native_media_publish_fixture.py "$out/fixture" "$out/ordinary"
else
    unshare -mn -- python3 tests/publish_bili_native_fixture.py "$out/fixture"
    unshare -mn -- python3 tests/publish_bili_native_fixture.py "$out/ordinary" --ordinary
fi
