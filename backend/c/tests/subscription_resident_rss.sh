#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d /tmp/vr-subscription-rss-resident.XXXXXXXX)
case "$tmp" in /tmp/vr-subscription-rss-resident.????????) ;; *) exit 1 ;; esac
cleanup() {
    rm -f -- "${tmp:?}/check" "$tmp/trusted.crt" "$tmp/trusted.key"
    rmdir -- "$tmp"
}
trap cleanup EXIT
flags=$(pkg-config --cflags --libs libpq libcurl openssl expat)
fixture=-DVR_SUBSCRIPTION_RESIDENT_RSS_FIXTURE_ONLY=1
for build in base "$fixture"; do
    if [ "$build" = base ]; then build=; fi
    cc -std=c11 -Wall -Wextra -Werror $build -Iinclude -Ithird_party/yyjson/src \
        -c src/services/subscription_resident.c -o /dev/null
done
cc -std=c11 -O1 -ffunction-sections -fdata-sections $fixture \
    -DVR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY=1 \
    -Iinclude -Ithird_party/yyjson/src tests/subscription_resident_rss.c \
    src/services/subscription_resident.c src/services/subscription_rss_provider.c \
    src/services/settings_youtube.c src/services/youtube_sources.c src/services/youtube_source_provider_result.c \
    src/services/download_progress.c src/services/agent_verification.c \
    src/infra/db/postgres.c src/infra/net/curl_runtime.c src/infra/crypto/openssl.c src/infra/crypto/secret_compat.c \
    src/infra/json.c src/app/error.c third_party/yyjson/src/yyjson.c \
    -Wl,--gc-sections -pthread -lm $flags -o "$tmp/check"
openssl req -new -x509 -newkey rsa:2048 -nodes -days 1 -sha256 -subj /CN=www.youtube.com \
    -addext subjectAltName=DNS:www.youtube.com -keyout "$tmp/trusted.key" -out "$tmp/trusted.crt" >/dev/null 2>&1
ca=$(curl-config --ca)
[ -n "$ca" ] && [ -f "$ca" ]
parent_net=$(readlink /proc/self/ns/net)
parent_mnt=$(readlink /proc/self/ns/mnt)
unshare -mn -- sh -eu -c \
    '[ "$(readlink /proc/self/ns/net)" != "$3" ]
     [ "$(readlink /proc/self/ns/mnt)" != "$4" ]
     mount --make-rprivate /
     mount --bind "$1/trusted.crt" "$2"
     exec env -i PATH=/usr/bin:/bin LC_ALL=C python3 -Bu tests/subscription_resident_rss.py "$1" "$3" "$4"' \
    isolate "$tmp" "$ca" "$parent_net" "$parent_mnt"
