#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d /tmp/vr-subscription-resident.XXXXXXXX)
trap 'rm -f -- "$tmp/check"; rmdir -- "$tmp"' EXIT
export TMPDIR="$tmp"
flags=$(pkg-config --cflags --libs libpq libcurl openssl expat)
# Intentionally serial; skip unrelated services and unused references.
cc -std=c11 -O1 -ffunction-sections -fdata-sections -DVR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY=1 \
    -Iinclude -Ithird_party/yyjson/src tests/subscription_resident.c \
    src/services/subscription_resident.c src/services/youtube_sources.c src/services/youtube_source_provider_result.c \
    src/services/download_progress.c src/services/agent_verification.c \
    src/infra/db/postgres.c src/infra/json.c src/infra/crypto/openssl.c \
    src/app/error.c third_party/yyjson/src/yyjson.c -Wl,--gc-sections -pthread -lm $flags -o "$tmp/check"
python3 tests/subscription_resident.py "$tmp/check"
