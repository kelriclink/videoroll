#ifndef VR_SAU_IMPORT_OWNED_QUERIES_PRIVATE_H
#define VR_SAU_IMPORT_OWNED_QUERIES_PRIVATE_H
/* Same original operations, separately qualified for the owned transaction.
 * No session-selected application relation, enum, operator/function/type
 * or collation name. search_path is catalog only, with pg_temp explicitly
 * last; all durable relations and the original application enum are public.
 * Legacy literals remain unchanged in sau_import_queries.h. */
#define SAU_C " COLLATE pg_catalog.\"C\" "
#define SAU_TS(f) "pg_catalog.to_char(" f " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')" \
 "||CASE WHEN pg_catalog.to_char(" f " AT TIME ZONE 'UTC','US')=" "'000000' THEN ''" \
 " WHEN pg_catalog.right(pg_catalog.to_char(" f " AT TIME ZONE 'UTC','US'),3)='000' THEN '.'||pg_catalog.to_char(" f " AT TIME ZONE 'UTC','MS')" \
 " ELSE '.'||pg_catalog.to_char(" f " AT TIME ZONE 'UTC','US') END||'Z'"
#define SAU_SEV(f) "CASE WHEN " f " IS NULL THEN 0 WHEN NOT pg_catalog.isfinite(" f ") THEN 2" \
 " WHEN extract(year FROM " f " AT TIME ZONE 'UTC')>262142 THEN 2" \
 " WHEN extract(year FROM " f " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 1 ELSE 0 END"
#define SAU_OWNED_BUSY_LOGIN "SELECT EXISTS(SELECT 1 FROM public.operation_inbox o JOIN public.accounts a ON a.id=$1::pg_catalog.uuid " \
 "WHERE o.runtime_engine" SAU_C "='rust-sau-login' AND o.status" SAU_C "IN ('pending','processing') " \
 "AND (o.request_json->>'platform')" SAU_C "=a.platform::pg_catalog.text AND (o.request_json->>'account_name')" SAU_C "=a.name::pg_catalog.text)"
#define SAU_OWNED_BUSY_PUBLISH "SELECT EXISTS(SELECT 1 FROM public.publish_jobs WHERE account_id=$1::pg_catalog.uuid AND state::pg_catalog.text" SAU_C "='submitting')"
#define SAU_OWNED_PENDING "SELECT id::pg_catalog.text FROM public.operation_inbox WHERE runtime_engine" SAU_C "='rust-sau-check' AND status" SAU_C "='pending' " \
 "AND (request_json->>'account_id')" SAU_C "=$1::pg_catalog.text ORDER BY created_at DESC LIMIT 1"
#define SAU_OWNED_ENQUEUE "WITH fresh AS MATERIALIZED (SELECT pg_catalog.gen_random_uuid() AS id) " \
 "INSERT INTO public.operation_inbox(id,operation_key,runtime_engine,status,request_json) SELECT id,'sau-account-check:'||$1::pg_catalog.text||':'||id::pg_catalog.text," \
 "'rust-sau-check','pending',pg_catalog.jsonb_build_object('account_id',$1::pg_catalog.text) FROM fresh RETURNING id::pg_catalog.text"
#define SAU_OWNED_RECEIPT "WITH a AS MATERIALIZED (SELECT *,GREATEST(" SAU_SEV("last_checked_at") "," SAU_SEV("rotated_at") ") severity FROM public.accounts WHERE id=$1::pg_catalog.uuid) " \
 "SELECT CASE WHEN severity=0 THEN pg_catalog.jsonb_build_object('account',pg_catalog.jsonb_build_object('id',id,'platform',platform::pg_catalog.text,'name',name," \
 "'is_active',is_active,'check_state',check_state,'last_checked_at'," SAU_TS("last_checked_at") ",'last_check_message',last_check_message," \
 "'rotated_at'," SAU_TS("rotated_at") "),'check_job_id',$2::pg_catalog.text)::pg_catalog.text END FROM a"
#define SAU_OWNED_LOGGING_IN "SELECT EXISTS(SELECT 1 FROM public.operation_inbox WHERE runtime_engine" SAU_C "='rust-sau-login' AND status" SAU_C "IN ('pending','processing') " \
 "AND (request_json->>'platform')" SAU_C "=$1::pg_catalog.text AND (request_json->>'account_name')" SAU_C "=$2::pg_catalog.text)"
#define SAU_OWNED_LOCK "SELECT pg_catalog.pg_advisory_xact_lock(pg_catalog.hashtextextended($1::pg_catalog.text,0::pg_catalog.int8))"
#define SAU_OWNED_INSERT "INSERT INTO public.accounts(id,platform,name,secrets_encrypted,is_active,check_state) " \
 "VALUES(pg_catalog.gen_random_uuid(),$1::public.platform,$2::pg_catalog.text,'',false,'unchecked') ON CONFLICT(platform,name) DO NOTHING"
#define SAU_OWNED_ROW "SELECT id::pg_catalog.text,check_state,is_active,(secrets_encrypted" SAU_C ")=$3::pg_catalog.text" SAU_C "FROM public.accounts " \
 "WHERE platform::pg_catalog.text" SAU_C "=$1::pg_catalog.text AND name::pg_catalog.text" SAU_C "=$2::pg_catalog.text FOR UPDATE"
#define SAU_OWNED_SUPERSEDE "UPDATE public.operation_inbox SET status='completed',result_json='{\"status\":\"superseded\"}'::pg_catalog.jsonb," \
 "completed_at=pg_catalog.now(),updated_at=pg_catalog.now() WHERE runtime_engine" SAU_C "='rust-sau-check' AND status" SAU_C "='pending' AND (request_json->>'account_id')" SAU_C "=$1::pg_catalog.text"
#define SAU_OWNED_ROTATE "UPDATE public.accounts SET secrets_encrypted=$2::pg_catalog.text,rotated_at=pg_catalog.now(),is_active=true,check_state='queued',last_checked_at=NULL,last_check_message=NULL WHERE id=$1::pg_catalog.uuid"
#endif
