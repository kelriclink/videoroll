#!/bin/sh
set -eu
bin=${1:?path to vr_agent_runtime_fixture}
name=vr-agent-runtime-$$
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
CREATE TABLE tasks(id uuid PRIMARY KEY, runtime_owner text, status text, stopped_status text);
CREATE TABLE pipeline_runs(id uuid PRIMARY KEY,task_id uuid,engine text,state text,current_stage text,generation bigint,
    research_run_id uuid UNIQUE,research_stage text,research_state text,research_plan jsonb,research_evidence jsonb,
    research_result jsonb,research_error text,research_attempts integer DEFAULT 0,research_started_at timestamptz,
    research_finished_at timestamptz,updated_at timestamptz);
CREATE VIEW vr2_rag_agent_runs AS SELECT research_run_id AS id,id AS workflow_id,task_id,
    research_stage AS stage,research_state AS state,research_plan AS plan,research_evidence AS evidence,
    research_result AS result,research_error AS error,research_finished_at AS finished_at,updated_at
    FROM pipeline_runs WHERE engine='rust-v2' AND research_state IS NOT NULL WITH LOCAL CHECK OPTION;
CREATE TABLE operation_inbox(id uuid PRIMARY KEY,task_id uuid,workflow_id uuid,generation bigint,stage text,
    lease_token uuid,lease_until timestamptz,runtime_engine text,status text);
CREATE TABLE translation_knowledge_items(id uuid DEFAULT gen_random_uuid(),created_by text,native_collection text,
    native_scope text,native_task_id uuid,native_retain_until timestamptz,status text,target_lang text,domain text,content text);
CREATE TABLE app_settings(key text PRIMARY KEY,value_json jsonb);
CREATE TABLE ai_usage_events(id uuid,task_id uuid,provider text,model text,operation text,success boolean,status_code int,
    input_tokens int,output_tokens int,total_tokens int,latency_ms int,estimated_cost_microusd bigint,error_type text,error_message text);
INSERT INTO app_settings VALUES('ai.usage.pricing','{"models":{"openai:model":{"input_per_million_usd":2,"output_per_million_usd":4}}}'),
    ('subtitle.translate','{"rag_agent_max_total_tokens":9000}');
INSERT INTO tasks VALUES('00000000-0000-4000-8000-000000000001','rust','downloaded',NULL);
INSERT INTO pipeline_runs(id,task_id,engine,state,current_stage,generation,research_run_id,research_state,research_plan)
    SELECT '00000000-0000-4000-8000-000000000002',id,'rust-v2','running','subtitle',1,'00000000-0000-4000-8000-000000000003','running',
    jsonb_build_object('fingerprint',repeat('a',64),'deadline_ms',(extract(epoch FROM clock_timestamp())*1000)::bigint+60000,'token_limit',100,'token_reserved',0) FROM tasks;
INSERT INTO operation_inbox SELECT '00000000-0000-4000-8000-000000000004',task_id,id,1,'subtitle',
    '00000000-0000-4000-8000-000000000005',clock_timestamp()+interval '5 minutes','rust-v2','running' FROM pipeline_runs;
SQL
"$bin" "${port##*:}"
