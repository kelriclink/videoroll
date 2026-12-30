#!/bin/sh
# Prepare a local SDK from Debian 13 amd64 packages without a system install.
set -eu

version=1.11.3-2
arch=amd64
dev=libzip-dev_${version}_${arch}.deb
runtime=libzip5_${version}_${arch}.deb

if [ "$#" -gt 1 ]; then
    printf 'Usage: sh %s [directory containing Debian packages]\n' "$0" >&2
    exit 2
fi
if [ "$(dpkg --print-architecture)" != "$arch" ]; then
    printf 'This script requires an amd64 Debian build environment.\n' >&2
    exit 2
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
output="$script_dir/../.deps"
mkdir -p "$output"
work=$(mktemp -d "$output/libzip-$version.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM
mkdir "$work/packages" "$work/sdk"

system_lib=/usr/lib/x86_64-linux-gnu/libzip.so.5
installed=$(dpkg-query -W -f='${db:Status-Status} ${Version}' "libzip5:$arch" 2>/dev/null || :)
if [ "$#" -eq 1 ]; then
    packages=$1
    cp -- "$packages/$dev" "$work/packages/"
    if [ -f "$packages/$runtime" ]; then
        cp -- "$packages/$runtime" "$work/packages/"
    fi
else
    set -- "libzip-dev:$arch=$version"
    if [ "$installed" != "installed $version" ] || [ ! -f "$system_lib" ]; then
        set -- "$@" "libzip5:$arch=$version"
    fi
    (cd "$work/packages" && apt-get -o Acquire::Retries=0 -o Acquire::http::Timeout=15 \
        -o Acquire::https::Timeout=15 download "$@") >&2
fi

(
    cd "$work/packages"
    printf '%s  %s\n' 7c56c8e81aa92e4acecbbb6c885f858f594080375cd74fac436098d95670d6c9 "$dev" |
        sha256sum --check --strict >&2
    if [ -f "$runtime" ]; then
        printf '%s  %s\n' efaa26f7a0fd7575427f44cd97d8b72eadd7e0852f0621e29a22685da487c204 "$runtime" |
            sha256sum --check --strict >&2
        dpkg-deb --extract "$runtime" "$work/sdk"
    elif [ "$installed" != "installed $version" ] || [ ! -f "$system_lib" ]; then
        printf 'Missing matching runtime. Supply %s alongside %s.\n' "$runtime" "$dev" >&2
        exit 1
    fi
    dpkg-deb --extract "$dev" "$work/sdk"
    if [ ! -f "$runtime" ]; then
        ln -sf -- "$system_lib" "$work/sdk/usr/lib/x86_64-linux-gnu/libzip.so"
    fi
)

test -f "$work/sdk/usr/include/zip.h"
test -e "$work/sdk/usr/lib/x86_64-linux-gnu/libzip.so"
rm -rf -- "$work/packages"
trap - EXIT
printf '%s\n' "$(CDPATH= cd -- "$work/sdk/usr" && pwd)"
