#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d /tmp/vr-rss-provider.XXXXXXXX)
case "$tmp" in /tmp/vr-rss-provider.????????) ;; *) exit 1 ;; esac
cleanup() {
    rm -f -- "${tmp:?}/check" "$tmp/bundle.crt" "$tmp/trusted.crt" "$tmp/trusted.key" \
        "$tmp/wrong-host.crt" "$tmp/wrong-host.key" "$tmp/untrusted.crt" "$tmp/untrusted.key"
    rmdir -- "$tmp"
}
trap cleanup EXIT
flags=$(pkg-config --cflags --libs libcurl expat)
cc -std=c11 -O1 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    -Iinclude $(pkg-config --cflags libcurl) -c src/services/subscription_rss_provider.c -o /dev/null
# Deliberately omit the cookie crypto implementation from the linked fixture.
cc -std=c11 -O1 -ffunction-sections -fdata-sections \
    -Iinclude -Ithird_party/yyjson/src tests/subscription_rss_provider.c \
    src/services/subscription_rss_provider.c src/services/settings_youtube.c \
    src/services/youtube_source_provider_result.c src/infra/net/curl_runtime.c \
    src/infra/json.c src/app/error.c \
    third_party/yyjson/src/yyjson.c -Wl,--gc-sections -pthread -lm $flags -o "$tmp/check"
for mode in trusted wrong-host untrusted; do
    host=www.youtube.com
    if [ "$mode" = wrong-host ]; then host=wrong-host.invalid; fi
    openssl req -new -x509 -newkey rsa:2048 -nodes -days 1 -sha256 \
        -subj "/CN=$host" -addext "subjectAltName=DNS:$host" \
        -keyout "$tmp/$mode.key" -out "$tmp/$mode.crt" >/dev/null 2>&1
done
awk 1 "$tmp/trusted.crt" "$tmp/wrong-host.crt" > "$tmp/bundle.crt"
ca=$(curl-config --ca)
[ -n "$ca" ] && [ -f "$ca" ]
export PARENT_NET=$(readlink /proc/self/ns/net)
export PARENT_MNT=$(readlink /proc/self/ns/mnt)
unshare --user --map-root-user --mount --net --fork sh -eu -c '
    [ "$(readlink /proc/self/ns/net)" != "$PARENT_NET" ]
    [ "$(readlink /proc/self/ns/mnt)" != "$PARENT_MNT" ]
    mount --make-rprivate /
    mount --bind "$1/bundle.crt" "$2"
    ip link set lo up
    env -i PATH=/usr/bin:/bin python3 tests/subscription_rss_provider.py \
        "$1/check" "$1" "$PARENT_NET" "$PARENT_MNT"
' isolate "$tmp" "$ca"
