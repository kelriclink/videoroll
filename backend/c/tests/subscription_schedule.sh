#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d /tmp/vr-subscription-schedule.XXXXXXXX)
trap 'rm -f -- "$tmp/check"; rmdir -- "$tmp"' EXIT
export TMPDIR="$tmp"
cc -std=c11 -O1 -ffunction-sections -fdata-sections -Iinclude -Ithird_party/yyjson/src \
    tests/subscription_schedule.c src/app/error.c -Wl,--gc-sections -o "$tmp/check"
"$tmp/check"
