#!/bin/sh
# Build the C API and its offline ZIP fixture without starting any services.
set -eu

if [ "$#" -gt 1 ]; then
    printf 'Usage: sh %s [build-directory]\n' "$0" >&2
    exit 2
fi

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build_dir=${1:-"$source_dir/.deps/cmake-backend"}
cmake -S "$source_dir" -B "$build_dir" -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DVR_WITH_BACKEND_LIBRARIES=ON \
    -DVR_WITH_SAU_CHECK_PROXY="${VR_WITH_SAU_CHECK_PROXY:-ON}" \
    -DVR_WITH_SAU_LOGIN_PROXY="${VR_WITH_SAU_LOGIN_PROXY:-ON}" \
    -DVR_WITH_ASR_PROVIDER_TESTS="${VR_WITH_ASR_PROVIDER_TESTS:-ON}" \
    -DVR_WITH_WHISPER_ZIP_FIXTURE_TEST=ON \
    -DVR_LIBZIP_ROOT:PATH="${VR_LIBZIP_ROOT:-}"
cmake --build "$build_dir" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
