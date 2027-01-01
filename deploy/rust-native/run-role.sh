#!/usr/bin/env bash
set -euo pipefail
# Archived rollback only. C is the sole production backend/queue implementation.
[[ "${VIDEOROLL_ALLOW_LEGACY_RUST:-}" == 1 ]] || {
  echo 'Rust backend retired; use deploy/c. Rollback requires VIDEOROLL_ALLOW_LEGACY_RUST=1 and quiesced C roles.' >&2
  exit 2
}
# Defaults remain internal; the web gateway is the only browser entry point.
root=${VIDEOROLL_RELEASE_ROOT:-/opt/videoroll-rust/current}
case "${1:-}" in
  api) export VIDEOROLL_V2_BIND=${VIDEOROLL_V2_API_BIND:-127.0.0.1:18080}; exec "$root/bin/videoroll-v2" api ;;
  worker) exec "$root/bin/videoroll-v2" worker ;;
  bilibili-publisher) export VIDEOROLL_V2_BIND=${VIDEOROLL_V2_BILIBILI_BIND:-127.0.0.1:18082}; exec "$root/bin/videoroll-v2" service bilibili-publisher ;;
  subtitle-service) export VIDEOROLL_V2_BIND=${VIDEOROLL_V2_SUBTITLE_BIND:-127.0.0.1:18083}; exec "$root/bin/videoroll-v2" service subtitle-service ;;
  youtube-ingest) export VIDEOROLL_V2_BIND=${VIDEOROLL_V2_YOUTUBE_BIND:-127.0.0.1:18084}; exec "$root/bin/videoroll-v2" service youtube-ingest ;;
  egress) export VIDEOROLL_V2_EGRESS_BIND=${VIDEOROLL_V2_EGRESS_BIND:-127.0.0.1:18086}; exec "$root/bin/videoroll-egress" ;;
  sau) export VIDEOROLL_V2_SAU_BIND=${VIDEOROLL_V2_SAU_BIND:-127.0.0.1:18087}; exec "$root/bin/videoroll-sau" ;;
  *) echo 'unsupported native role' >&2; exit 2 ;;
esac
