#!/usr/bin/env bash
set -euo pipefail
[[ "${VIDEOROLL_ALLOW_LEGACY_RUST:-}" == 1 ]] || {
  echo 'Rust backend retired; use deploy/c. Archived assembly requires VIDEOROLL_ALLOW_LEGACY_RUST=1.' >&2
  exit 2
}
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
cp -a "$repo/rust/resources/agent-skills" "$out/share/agent-skills"
cp -a "$repo/src/web/dist" "$out/web"
cp -a "$repo/deploy/rust-native/." "$out/deploy/rust-native/"
# Keep each bridge and its sibling imports together in the release.
runtime_files=(
  cuda_asr.py cuda_asr_requirements.txt gpu_cooperative.py
  youdub_bridge.py voxcpm_batch.py demucs_ensemble.py
  moss_tts_batch.py moss_fp16_cache.py moss_reference_cache.py
  index_echo_bridge.py index_echo_serve.py
)
for script in "${runtime_files[@]}"; do
  install -p -m "$(stat -c '%a' "$repo/scripts/native/$script")" \
    "$repo/scripts/native/$script" "$out/scripts/native/$script"
done
# Runtime code must not include developer-owned Python caches.
mkdir -p "$out/vendor/youdub_webui"
(cd "$repo/vendor/youdub_webui" && tar --exclude=__pycache__ --exclude='*.pyc' --exclude='*.pyo' -cf - .) | (cd "$out/vendor/youdub_webui" && tar -xf -)
# Ensure the service account can traverse/read all staged sources.
chmod -R a+rX "$out/vendor/youdub_webui"
install -m 0644 "$repo/alembic.ini" "$out/alembic.ini"
(cd "$repo" && tar --exclude=__pycache__ --exclude='*.pyc' -cf - migrations) | (cd "$out" && tar -xf -)
git -C "$repo" rev-parse HEAD > "$out/SOURCE_REVISION"
(cd "$out"; find alembic.ini migrations bin web deploy scripts vendor share -type f -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS)
echo "staged release: $out (not installed or started)"
