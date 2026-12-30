#!/bin/sh
set -eu
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
root=$(CDPATH= cd -- "${TMPDIR:-/tmp}" && pwd -P)
tmp=$(mktemp -d "$root/vr-intake.XXXXXXXX")
case "$tmp" in "$root"/vr-intake.????????) ;; *) exit 1 ;; esac
trap 'rm -f -- "$tmp/clock"; rmdir -- "$tmp"' EXIT
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -Werror \
    -I"$dir/../../src/services" "$dir/clock.c" -Wl,--wrap=clock_gettime -o "$tmp/clock"
"$tmp/clock"
