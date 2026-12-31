#!/bin/sh
set -eu
bin=${1:?path to vr_subtitle_translation_trace_test}
root=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
name=vr-subtitle-trace-$$
docker run --rm -d --name "$name" -p 127.0.0.1::5432 -e POSTGRES_DB=videoroll_test -e POSTGRES_PASSWORD=fixture pgvector/pgvector:pg18 >/dev/null
trap 'docker stop -t 1 "$name" >/dev/null' EXIT
port=$(docker port "$name" 5432/tcp)
i=0
until docker exec "$name" pg_isready -h 127.0.0.1 -U postgres -d videoroll_test >/dev/null; do
    i=$((i+1)); [ "$i" -lt 60 ] || exit 1
    sleep 1
done
docker exec -i "$name" psql -X -q -v ON_ERROR_STOP=1 -U postgres -d videoroll_test <<'SQL'
CREATE EXTENSION vector;
CREATE TABLE pipeline_runs(id uuid PRIMARY KEY,task_id uuid,engine text,state text);
CREATE TABLE operation_inbox(id uuid PRIMARY KEY,task_id uuid,workflow_id uuid REFERENCES pipeline_runs(id),stage text,
    lease_token uuid,lease_until timestamptz,runtime_engine text,status text);
CREATE TABLE workflow_events(id uuid PRIMARY KEY,workflow_id uuid REFERENCES pipeline_runs(id),
    job_id uuid REFERENCES operation_inbox(id),kind text,details jsonb,created_at timestamptz DEFAULT now());
CREATE TABLE translation_knowledge_items(id uuid PRIMARY KEY);
CREATE TABLE app_settings(key text PRIMARY KEY,value_json jsonb);
CREATE TABLE ai_usage_events(id uuid,task_id uuid,provider text,model text,operation text,success boolean,status_code int,
    input_tokens int,output_tokens int,total_tokens int,latency_ms int,estimated_cost_microusd bigint,error_type text,error_message text);
INSERT INTO pipeline_runs VALUES('00000000-0000-4000-8000-000000000002','00000000-0000-4000-8000-000000000001','rust-v2','running');
INSERT INTO operation_inbox SELECT '00000000-0000-4000-8000-000000000003',task_id,id,'subtitle',
    '00000000-0000-4000-8000-000000000004',clock_timestamp()+interval '5 minutes','rust-v2','running' FROM pipeline_runs;
SQL
docker exec -i "$name" psql -X -q -v ON_ERROR_STOP=1 -U postgres -d videoroll_test \
    < "$root/rust/migrations/20261123000034_original_agent_history.sql"
"$bin" "${port##*:}"
