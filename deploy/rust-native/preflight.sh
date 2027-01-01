#!/usr/bin/env bash
set -euo pipefail
[[ "${VIDEOROLL_ALLOW_LEGACY_RUST:-}" == 1 ]] || {
  echo 'Rust backend retired; use deploy/c. Rollback requires VIDEOROLL_ALLOW_LEGACY_RUST=1.' >&2
  exit 2
}
systemctl=${SYSTEMCTL_PATH:-systemctl}
# Refuse coexistence with the known old application roles; never stop them
# automatically. A manually launched broker consumer still requires operator
# confirmation. ffplayout is deliberately not a conflict.
for unit in videoroll-c-api.service videoroll-c-bilibili-publisher.service videoroll-c-egress.service videoroll-c-social-publisher.service videoroll-c-subtitle-service.service videoroll-c-youtube-ingest.service videoroll-c-download-worker.service videoroll-c-subtitle-worker.service videoroll-c-render-worker.service videoroll-c-dubbing-worker.service videoroll-c-publish-worker.service videoroll.target videoroll@orchestrator.service videoroll@outbox-dispatcher.service videoroll@workflow-api.service videoroll@workflow-worker.service videoroll@subtitle-workflow-worker.service videoroll@subtitle-control-worker.service videoroll@publish-worker.service videoroll@render-worker.service videoroll@youtube-ingest.service videoroll@subtitle-service.service videoroll@bilibili-publisher.service videoroll@egress-gateway.service videoroll-social@api.service videoroll-social@worker.service videoroll-social@scheduler.service videoroll-web.service; do
  state=$("$systemctl" show "$unit" -p ActiveState --value)
  case "$state" in active|activating|reloading|deactivating) echo "old application role still active: $unit" >&2; exit 1;; esac
done
# Fail deployment rather than serve a settings UI whose save actions return 409.
# Old application roles were checked above; this is the exclusive native profile.
for setting in VIDEOROLL_V2_ALLOW_V1_PROVIDER_WRITES VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES; do
  case "${!setting:-}" in true|1) ;; *) echo "required native settings write gate not enabled: $setting" >&2; exit 1;; esac
done
: "${VIDEOROLL_V2_STORAGE_ROOT:?explicit storage root required}"
test -d "$VIDEOROLL_V2_STORAGE_ROOT" && test -r "$VIDEOROLL_V2_STORAGE_ROOT" && test -w "$VIDEOROLL_V2_STORAGE_ROOT"
for executable in "${VIDEOROLL_V2_FFMPEG:-ffmpeg}" "${VIDEOROLL_V2_FFPROBE:-ffprobe}" "${VIDEOROLL_V2_YT_DLP:-yt-dlp}"; do
  command -v "$executable" >/dev/null
done
exec "${VIDEOROLL_RELEASE_ROOT:-/opt/videoroll-rust/current}/bin/videoroll-v2" standalone-preflight --startup
