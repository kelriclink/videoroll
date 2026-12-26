/* Fixed H1 read-only query identities, derived from bilibili_recommend_trusted.c
 * at 781abe5b and exact cookie projection from bilibili_auth.c.
 * No request SQL enters PostgreSQL. */
#define SELECTED_CTE \
    "WITH c AS (SELECT COALESCE((SELECT value_json FROM public.app_settings WHERE key COLLATE pg_catalog.\"C\"='subtitle.model_providers'),'{}'::pg_catalog.jsonb) j)," \
    " a AS (SELECT CASE WHEN pg_catalog.jsonb_typeof(j->'providers')='array' THEN j->'providers' ELSE '[]'::pg_catalog.jsonb END arr FROM c)," \
    " e AS (SELECT p.j FROM a CROSS JOIN LATERAL pg_catalog.jsonb_array_elements(arr) WITH ORDINALITY p(j,ord)" \
    " WHERE pg_catalog.jsonb_typeof(p.j->'id')='string' AND (p.j->>'id') COLLATE pg_catalog.\"C\"=$1 ORDER BY p.ord LIMIT 1)," \
    " m AS (SELECT x.j FROM e CROSS JOIN LATERAL pg_catalog.jsonb_array_elements(CASE WHEN pg_catalog.jsonb_typeof(e.j->'models')='array' THEN e.j->'models' ELSE '[]'::pg_catalog.jsonb END)" \
    " WITH ORDINALITY x(j,ord) WHERE pg_catalog.jsonb_typeof(x.j->'id')='string' AND (x.j->>'id') COLLATE pg_catalog.\"C\"=$2 ORDER BY x.ord LIMIT 1)"
static const char rec_cookie_sql[]=
    "WITH raw AS (SELECT COALESCE((SELECT value_json FROM public.app_settings WHERE key COLLATE pg_catalog.\"C\"='bilibili.auth'),'{}'::pg_catalog.jsonb) v)"
    " SELECT CASE WHEN pg_catalog.current_setting('server_encoding')='UTF8' AND pg_catalog.current_setting('client_encoding')='UTF8'"
    " AND pg_catalog.octet_length(v::pg_catalog.text)<=2097152 AND NOT pg_catalog.jsonb_path_exists(v,'lax $.**.\"$serde_json::private::RawValue\"')"
    " AND NOT pg_catalog.jsonb_path_exists(v,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
    " AND NOT pg_catalog.jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')"
    " AND (pg_catalog.jsonb_typeof(v->'cookie_enc') IS DISTINCT FROM 'string' OR pg_catalog.octet_length(v->>'cookie_enc')<=65536)"
    " AND (pg_catalog.jsonb_typeof(v->'sessdata_enc') IS DISTINCT FROM 'string' OR pg_catalog.octet_length(v->>'sessdata_enc')<=65536)"
    " AND (pg_catalog.jsonb_typeof(v->'bili_jct_enc') IS DISTINCT FROM 'string' OR pg_catalog.octet_length(v->>'bili_jct_enc')<=65536)"
    " THEN pg_catalog.jsonb_build_object('cookie_enc',CASE WHEN pg_catalog.jsonb_typeof(v->'cookie_enc')='string' THEN v->'cookie_enc' END,"
    " 'sessdata_enc',CASE WHEN pg_catalog.jsonb_typeof(v->'sessdata_enc')='string' THEN v->'sessdata_enc' END,"
    " 'bili_jct_enc',CASE WHEN pg_catalog.jsonb_typeof(v->'bili_jct_enc')='string' THEN v->'bili_jct_enc' END)::pg_catalog.text END FROM raw";
static const char rec_bounds_sql[]="WITH raw AS MATERIALIZED (SELECT value_json v FROM public.app_settings WHERE key COLLATE pg_catalog.\"C\" IN"
       " ('subtitle.auto_profile','subtitle.translate','subtitle.model_providers') OR key COLLATE pg_catalog.\"C\"=$1)"
       " SELECT pg_catalog.current_setting('server_encoding')='UTF8' AND pg_catalog.current_setting('client_encoding')='UTF8' AND NOT EXISTS(SELECT 1 FROM raw WHERE pg_catalog.octet_length(v::pg_catalog.text)>2097152"
       " OR pg_catalog.jsonb_path_exists(v,'lax $.**.\"$serde_json::private::RawValue\"')"
       " OR pg_catalog.jsonb_path_exists(v,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
       " OR pg_catalog.jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))'))";
static const char rec_profile_sql[]="WITH v AS (SELECT COALESCE((SELECT value_json FROM public.app_settings WHERE key COLLATE pg_catalog.\"C\"='subtitle.auto_profile'),'{}'::pg_catalog.jsonb) p,"
       " COALESCE((SELECT value_json FROM public.app_settings WHERE key COLLATE pg_catalog.\"C\"='subtitle.translate'),'{}'::pg_catalog.jsonb) t)"
       " SELECT pg_catalog.jsonb_build_object('translate_provider',CASE WHEN pg_catalog.jsonb_typeof(p->'translate_provider')='string' THEN p->'translate_provider' END,"
       " 'translate_model_provider_id',CASE WHEN pg_catalog.jsonb_typeof(p->'translate_model_provider_id')='string' THEN p->'translate_model_provider_id' END,"
       " 'translate_model_id',CASE WHEN pg_catalog.jsonb_typeof(p->'translate_model_id')='string' THEN p->'translate_model_id' END)::pg_catalog.text,"
       " pg_catalog.jsonb_build_object('default_provider',CASE WHEN pg_catalog.jsonb_typeof(t->'default_provider')='string' THEN t->'default_provider' END)::pg_catalog.text FROM v";
static const char rec_selection_sql[]=SELECTED_CTE
       " SELECT (SELECT pg_catalog.jsonb_array_length(arr) FROM a)::pg_catalog.text, EXISTS(SELECT 1 FROM e)::pg_catalog.text,"
       " EXISTS(SELECT 1 FROM m)::pg_catalog.text, (SELECT CASE WHEN pg_catalog.jsonb_typeof(j->'base_url')='string' THEN (j->>'base_url') COLLATE pg_catalog.\"C\" IN ($3,$4) ELSE false END FROM e)::pg_catalog.text";
static const char rec_credential_sql[]=SELECTED_CTE
       " SELECT pg_catalog.jsonb_build_object('providers',pg_catalog.jsonb_build_array(pg_catalog.jsonb_build_object("
       " 'id',e.j->'id','base_url',e.j->'base_url',"
       " 'api_type',CASE WHEN pg_catalog.jsonb_typeof(e.j->'api_type')='string' THEN e.j->'api_type' END,"
       " 'api_key_enc',CASE WHEN pg_catalog.jsonb_typeof(e.j->'api_key_enc')='string' THEN e.j->'api_key_enc' END,"
       " 'timeout_seconds',CASE WHEN pg_catalog.jsonb_typeof(e.j->'timeout_seconds')='number' THEN e.j->'timeout_seconds' END,"
       " 'max_retries',CASE WHEN pg_catalog.jsonb_typeof(e.j->'max_retries')='number' THEN e.j->'max_retries' END,"
       " 'models',pg_catalog.jsonb_build_array(pg_catalog.jsonb_build_object('id',m.j->'id',"
       " 'context_window',CASE WHEN pg_catalog.jsonb_typeof(m.j->'context_window') IN ('number','string') THEN m.j->'context_window' END,"
       " 'max_output_tokens',CASE WHEN pg_catalog.jsonb_typeof(m.j->'max_output_tokens') IN ('number','string') THEN m.j->'max_output_tokens' END,"
       " 'temperature',CASE WHEN pg_catalog.jsonb_typeof(m.j->'temperature')='number' THEN m.j->'temperature' END,"
       " 'enable_thinking',CASE WHEN pg_catalog.jsonb_typeof(m.j->'enable_thinking')='boolean' THEN m.j->'enable_thinking' END,"
       " 'fast_mode',CASE WHEN pg_catalog.jsonb_typeof(m.j->'fast_mode')='boolean' THEN m.j->'fast_mode' END,"
       " 'openai_reasoning_effort',CASE WHEN pg_catalog.jsonb_typeof(m.j->'openai_reasoning_effort')='string' THEN m.j->'openai_reasoning_effort' END,"
       " 'agent_stream',CASE WHEN pg_catalog.jsonb_typeof(m.j->'agent_stream')='boolean' THEN m.j->'agent_stream' END)))))::pg_catalog.text"
       " FROM e CROSS JOIN m WHERE pg_catalog.jsonb_typeof(e.j->'base_url')='string' AND (e.j->>'base_url') COLLATE pg_catalog.\"C\" IN ($3,$4)"
       " AND (e.j->'api_key_enc' IS NULL OR pg_catalog.jsonb_typeof(e.j->'api_key_enc') IN ('string','null'))"
       " AND COALESCE(pg_catalog.octet_length(e.j->>'api_key_enc'),0)<=65536";
static const char rec_summary_sql[]="SELECT CASE WHEN pg_catalog.jsonb_typeof(value_json->'summary')='string' AND pg_catalog.octet_length(value_json->>'summary')<=2097152 THEN NULLIF(pg_catalog.btrim(value_json->>'summary'),'') END,"
           " (value_json->'summary' IS NULL OR pg_catalog.jsonb_typeof(value_json->'summary')='null' OR"
           " (pg_catalog.jsonb_typeof(value_json->'summary')='string' AND pg_catalog.octet_length(value_json->>'summary')<=2097152)) FROM public.app_settings WHERE key COLLATE pg_catalog.\"C\"=$1";
#undef SELECTED_CTE
