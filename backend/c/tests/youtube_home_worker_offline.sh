#!/usr/bin/env bash
set -euo pipefail

# Build youtube-home-offline first. No downloaded image, host PostgreSQL,
# TCP connection, real credential, or real provider is used.
fixture=${1:?usage: youtube_home_worker_offline.sh PATH_TO_YOUTUBE_HOME_OFFLINE}
fixture=$(realpath "$fixture")
[[ $(basename "$fixture") == youtube-home-offline && -x "$fixture" ]]
tmp=$(mktemp -d /tmp/vr-youtube-home.XXXXXXXX)
mkdir "$tmp/socket"
chmod 0777 "$tmp/socket"
container=
worker=
cleanup() {
    if [[ -n "$worker" ]]; then kill -TERM "$worker" 2>/dev/null || true; wait "$worker" || true; fi
    if [[ -n "$container" ]]; then docker rm -fv "$container" >/dev/null 2>&1 || true; fi
    [[ "$tmp" == /tmp/vr-youtube-home.* ]] && rm -rf -- "$tmp"
}
trap cleanup EXIT
container=$(docker run --detach --network none --pull never \
    --mount "type=bind,source=$tmp/socket,target=/var/run/postgresql" \
    -e POSTGRES_PASSWORD=offline-fixture-password -e POSTGRES_DB=home_fixture -e PGHOST=/var/run/postgresql \
    pgvector/pgvector:pg18 -c listen_addresses= -c unix_socket_directories=/var/run/postgresql)

sql() {
    docker exec "$container" psql -X -qAt -v ON_ERROR_STOP=1 -h /var/run/postgresql -U postgres -d home_fixture -c "$1"
}
for ((i=0; i<100; i++)); do
    [[ $(sql "SELECT 1" 2>/dev/null || true) == 1 ]] && break
    sleep 0.1
done
if [[ $(sql "SELECT 1" 2>/dev/null || true) != 1 ]]; then
    docker logs "$container" >&2
    exit 1
fi
sql "CREATE TABLE app_settings (key text PRIMARY KEY, value_json jsonb NOT NULL, version integer NOT NULL, updated_at timestamptz NOT NULL DEFAULT now())"
run() {
    exec env -i PATH="$PATH" LC_ALL=C \
        DATABASE_URL="host=$tmp/socket port=5432 dbname=home_fixture user=postgres gssencmode=disable" \
        VIDEOROLL_V2_INTERNAL_TOKEN=offline-fixture-never-a-real-token \
        VIDEOROLL_V2_STORAGE_ROOT="$tmp" "$fixture" "$@"
}
expect() {
    if [[ "$1" != "$2" ]]; then printf "FAIL [%s]: got %q, expected %q\n" "$3" "$1" "$2" >&2; exit 1; fi
}
settings() {
    sql "DELETE FROM app_settings WHERE key='youtube.settings'; INSERT INTO app_settings VALUES ('youtube.settings', ($1)::jsonb, 1)"
}
json_settings() { settings '$$'"$1"'$$'; }
current() { sql "SELECT $1 FROM app_settings WHERE key='youtube.settings'"; }
tick() ( run scan-youtube-home-due; )
skip() {
    expect "$(tick)" home_scan_run=false "$1"
    expect "$(current version)" 1 "$1 (no write)"
}

expect "$(tick)" home_scan_run=false "missing settings"
expect "$(sql "SELECT count(*) FROM app_settings")" 0 "missing row not inserted"
json_settings '{"home_scan_enabled":false}'
skip disabled
json_settings '{"home_scan_enabled":"true"}'
skip "non-boolean enabled"
json_settings '{"home_scan_enabled":true}'
sql "INSERT INTO app_settings VALUES ('workflow.global_pause', jsonb_build_object('paused', true), 1)"
skip paused
sql "DELETE FROM app_settings WHERE key='workflow.global_pause'"
json_settings '{"home_scan_enabled":true,"home_scan_lock_owner":"foreign","home_scan_lock_until":"2099-01-01T01:00:00+09:00"}'
skip "foreign active owner"
json_settings '{"home_scan_enabled":true,"home_scan_last_finished_at":"invalid","home_scan_last_started_at":"2099-01-01T00:00:00Z"}'
skip "invalid finish falls back to start"
settings "jsonb_build_object('home_scan_enabled',true,'home_scan_interval_minutes','1'::text,'home_scan_last_finished_at',to_char(timezone('UTC',now()-interval '10 minutes'),'YYYY-MM-DD')||'T'||to_char(timezone('UTC',now()-interval '10 minutes'),'HH24:MI:SS')||'Z')"
skip "noninteger interval defaults to 60"

# Finish takes precedence over a later start; the expired owner can be reclaimed.
good=' {"home_scan_enabled":true,"home_scan_last_finished_at":"2000-01-01T01:00:00+09:00","home_scan_last_started_at":"2099-01-01T00:00:00Z","home_scan_lock_owner":"expired","home_scan_lock_until":"2000-01-01T01:00:00+09:00","home_scan_limit":2,"home_scan_long_videos_only":true,"home_scan_min_duration_seconds":123,"home_scan_last_error":"old","cookies_txt_enc":"dbplain:v1:.youtube.invalid\tTRUE\t/\tTRUE\t0\tFOO\toffline-cookie"}'
json_settings "$good"
tick > "$tmp/tick1" & first=$!
tick > "$tmp/tick2" & second=$!
wait "$first"; wait "$second"
expect "$(sort "$tmp/tick1" "$tmp/tick2")" $'home_scan_run=false\nhome_scan_run=true' "one concurrent winner"
expect "$(current "version || ':' || (value_json->>'home_scan_last_candidate_count')")" 3:3 "successful history and only one start/finish"
expect "$(current "value_json ?| ARRAY['home_scan_lock_owner','home_scan_lock_until','home_scan_last_error']")" f "successful scan cleared lease and old error"

json_settings '{"home_scan_enabled":true,"home_scan_last_candidate_count":38,"home_scan_last_log_lines":["old"],"home_scan_last_finished_at":"bad","home_scan_last_started_at":"also bad"}'
status=0; tick > "$tmp/fail.out" 2> "$tmp/fail.err" || status=$?
expect "$status" 1 "failed scan status"
expect "$(current "version || ':' || (value_json->>'home_scan_last_candidate_count') || ':' || (value_json->>'home_scan_last_log_lines')")" "3:0:[]" "failed scan reset counters/logs"
expect "$(current "(NOT(value_json ? 'home_scan_lock_owner')) AND (value_json ? 'home_scan_last_error')")" t "failed scan released lease and recorded safe error"

json_settings "$good"
run youtube-home-worker > "$tmp/worker.out" 2> "$tmp/worker.err" & worker=$!
for ((i=0; i<50; i++)); do
    [[ $(current version) == 3 ]] && break
    sleep 0.1
done
expect "$(current version)" 3 "worker scans immediately without other feature switches"
kill -TERM "$worker"
wait "$worker"
worker=
printf "PASS: offline YouTube Home scheduled worker\n"
