#!/usr/bin/env bash
set -euo pipefail
# Assemble only; no systemd installation, database changes or service start.
if (( $# != 4 )); then
  echo 'usage: stage-release.sh NEW_ABSOLUTE_DIRECTORY CARGO_BIN_DIRECTORY NGINX_BINARY MIME_TYPES' >&2
  exit 2
fi
out=$1
bins=$2
nginx=$3
mime=$4
repo=$(cd "$(dirname "$0")/../.." && pwd)
[[ "$out" == /* && ! -e "$out" && ! -L "$out" ]]
for bin in videoroll-v2 videoroll-egress videoroll-sau; do test -x "$bins/$bin"; done
test -x "$nginx"
test -f "$mime"
test -f "$repo/src/web/dist/index.html"
mkdir -m 0755 -- "$out"
mkdir -p "$out/bin" "$out/share/nginx" "$out/deploy/rust-native" "$out/scripts/native" "$out/vendor"
for bin in videoroll-v2 videoroll-egress videoroll-sau; do
  install -m 0755 "$bins/$bin" "$out/bin/$bin"
done
install -m 0755 "$nginx" "$out/bin/nginx"
install -m 0644 "$mime" "$out/share/nginx/mime.types"
cp -a "$repo/src/web/dist" "$out/web"
cp -a "$repo/deploy/rust-native/." "$out/deploy/rust-native/"
# Keep every native runtime/helper script in sync with the source revision.
# In particular, CUDA ASR and its GPU admission helper must ship with the
# Rust binary that invokes them; copying only the older YouDub bridges leaves
# production releases with a stale CUDA subprocess.
while IFS= read -r -d '' script; do
  relative=${script#"$repo/scripts/native/"}
  case "$relative" in
    __pycache__/*|*/__pycache__/*|*.pyc|*.pyo) continue ;;
  esac
  install -D -m "$(stat -c '%a' "$script")" "$script" "$out/scripts/native/$relative"
done < <(find "$repo/scripts/native" -type f -print0)
cp -a "$repo/vendor/youdub_webui" "$out/vendor/"
git -C "$repo" rev-parse HEAD > "$out/SOURCE_REVISION"
(cd "$out"; find bin web deploy scripts vendor share -type f -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS)
echo "staged release: $out (not installed or started)"
