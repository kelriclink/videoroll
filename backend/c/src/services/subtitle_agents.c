#include "videoroll/subtitle_agents.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define AGENT_UTC(column) \
    "to_char(" column " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN extract(microseconds from " column ")::bigint%1000000=0 THEN 'Z'" \
    " WHEN extract(microseconds from " column ")::bigint%1000=0 THEN" \
    " to_char(" column " AT TIME ZONE 'UTC','.MS\"Z\"') ELSE" \
    " to_char(" column " AT TIME ZONE 'UTC','.US\"Z\"') END"

/* No checkpoint, lease, normalized_term or internal event metadata in DTO.
 * Hydrate only the empty/not-array steps; preserve existing nonempty arrays,
 * and filter event payloads to objects in original chronological/id order.
 * Build one ID set per page/tree. The one-time EXISTS guard also skips
 * scanning the event table on complete pages without an index. */
#define HYDRATE(summary) \
    ", missing AS MATERIALIZED (SELECT id FROM selected WHERE NOT " summary \
    " AND (jsonb_typeof(steps) IS DISTINCT FROM 'array' OR steps='[]'::jsonb))," \
    " hydrated AS (SELECT e.run_id,jsonb_agg(e.event ORDER BY e.created_at,e.id) AS steps" \
    " FROM translation_agent_events e WHERE EXISTS(SELECT 1 FROM missing)" \
    " AND e.run_id=ANY(ARRAY(SELECT id FROM missing))" \
    " AND jsonb_typeof(e.event)='object' GROUP BY e.run_id) "
#define RUNS_FROM " FROM selected r LEFT JOIN hydrated h ON h.run_id=r.id"
#define AGENT_DTO(summary) \
    "jsonb_build_object('id',r.id,'agent_type',r.agent_type,'status',r.status," \
    "'term',r.term,'domain',r.domain,'target_lang',r.target_lang,'task_id',r.task_id," \
    "'subtitle_job_id',r.subtitle_job_id,'subtitle_job_status'," \
    "(SELECT j.status::text FROM subtitle_jobs j WHERE j.id=r.subtitle_job_id)," \
    "'query',r.query,'steps',CASE WHEN " summary " THEN '[]'::jsonb" \
    " WHEN jsonb_typeof(r.steps)='array' AND r.steps<>'[]'::jsonb THEN r.steps" \
    " ELSE COALESCE(h.steps,'[]'::jsonb) END," \
    "'result',CASE WHEN " summary " OR jsonb_typeof(r.result)<>'object' THEN '{}'::jsonb ELSE r.result END," \
    "'error',r.error,'knowledge_item_id',r.knowledge_item_id,'parent_agent_run_id',r.parent_agent_run_id," \
    "'started_at'," AGENT_UTC("r.started_at") ",'finished_at'," AGENT_UTC("r.finished_at") "," \
    "'created_at'," AGENT_UTC("r.created_at") ",'updated_at'," AGENT_UTC("r.updated_at") ")"

int vr_subtitle_agent_runs(vr_db_pool *db,const char *const filters[6],
                          bool descendants,const char *id,char **response,
                          const char **detail,vr_error *error) {
    static const char list_sql[]=
        "WITH selected AS MATERIALIZED (SELECT id,agent_type,status,term,domain,target_lang,task_id,subtitle_job_id,"
        "query,CASE WHEN $6::boolean THEN '[]'::jsonb ELSE steps END AS steps,"
        "CASE WHEN $6::boolean THEN '{}'::jsonb ELSE result END AS result,error,knowledge_item_id,"
        "parent_agent_run_id,started_at,finished_at,created_at,updated_at FROM translation_agent_runs WHERE ($1::text IS NULL OR status=$1)"
        " AND ($3::uuid IS NULL OR task_id=$3) AND (NOT $4::boolean OR task_id IS NULL)"
        " ORDER BY updated_at DESC,started_at DESC,id DESC LIMIT $2::bigint OFFSET $5::bigint)"
        HYDRATE("$6::boolean")
        "SELECT COALESCE(jsonb_agg(" AGENT_DTO("$6::boolean")
        " ORDER BY r.updated_at DESC,r.started_at DESC,r.id DESC),'[]'::jsonb)::text" RUNS_FROM;
    static const char tree_sql[]=
        "WITH RECURSIVE roots AS (SELECT id FROM translation_agent_runs WHERE parent_agent_run_id IS NULL"
        " AND ($1::text IS NULL OR status=$1) ORDER BY updated_at DESC,started_at DESC LIMIT $2::bigint),"
        " selected AS (SELECT r.* FROM translation_agent_runs r JOIN roots ON roots.id=r.id"
        " UNION ALL SELECT child.* FROM translation_agent_runs child JOIN selected parent ON child.parent_agent_run_id=parent.id)"
        HYDRATE("false") "SELECT COALESCE(jsonb_agg(" AGENT_DTO("false")
        " ORDER BY r.updated_at DESC,r.started_at DESC),'[]'::jsonb)::text" RUNS_FROM;
    static const char detail_sql[]=
        "WITH selected AS (SELECT * FROM translation_agent_runs WHERE id=$1::uuid)"
        HYDRATE("false") "SELECT " AGENT_DTO("false") "::text" RUNS_FROM;
    vr_db_result *result=NULL;
    *response=NULL;
    *detail="internal server error";
    if (!vr_db_query_params(db,id?detail_sql:descendants?tree_sql:list_sql,
                            id?1:descendants?2:6,id?&id:filters,&result,error)) return 500;
    if (id && !vr_db_result_rows(result)) {
        vr_db_result_free(result);
        *detail="resource not found: agent run not found";
        return 404;
    }
    size_t length=0;
    const char *value=vr_db_result_rows(result)>0?vr_db_result_value(result,0,0,&length):NULL;
    if (value) {
        *response=malloc(length+1);
        if (*response) memcpy(*response,value,length+1);
    }
    vr_db_result_free(result);
    if (!*response) {
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"agent history projection unavailable");
        return 500;
    }
    return 200;
}

bool vr_subtitle_agent_videos(vr_db_pool *db,const char *search,int64_t limit,int64_t offset,
                               char **response,vr_error *error) {
    /* Exact original AGENT_VIDEO_GROUP_SQL. The timestamp belongs to a
     * PostgreSQL JSONB object (not a Rust typed Chrono DTO); retain +00:00. */
    static const char sql[]=
        "WITH grouped AS ("
        " SELECT r.task_id,count(*) AS total,max(r.updated_at) AS updated_at,"
        " count(*) FILTER(WHERE r.status='running' AND r.finished_at IS NULL"
        " AND (r.subtitle_job_id IS NULL OR j.status IS NULL OR j.status::text='running')) AS running,"
        " count(*) FILTER(WHERE r.status='succeeded') AS succeeded,"
        " count(*) FILTER(WHERE r.status IN ('failed','interrupted','error','canceled','cancelled','skipped','partial')"
        " OR (r.status='running' AND (r.finished_at IS NOT NULL OR (r.subtitle_job_id IS NOT NULL AND j.status IS NOT NULL AND j.status::text<>'running')))) AS issues"
        " FROM translation_agent_runs r LEFT JOIN subtitle_jobs j ON j.id=r.subtitle_job_id GROUP BY r.task_id"
        "), named AS ("
        " SELECT g.*,t.source_url,"
        " COALESCE(NULLIF(trim(a.value_json->>'translated_title'),''),"
        " NULLIF(trim(a.value_json->>'source_title'),''),NULLIF(trim(t.publish_meta_json->>'title'),''),"
        " NULLIF(trim(t.publish_meta_json#>>'{meta,title}'),''),"
        " t.source_url,CASE WHEN g.task_id IS NULL THEN '独立调用' ELSE '任务 '||left(g.task_id::text,8) END) AS title"
        " FROM grouped g LEFT JOIN tasks t ON t.id=g.task_id LEFT JOIN app_settings a ON a.key='task.title.'||g.task_id::text"
        "), filtered AS ("
        " SELECT * FROM named WHERE $1::text IS NULL OR strpos(lower(title),lower($1))>0"
        " OR strpos(lower(COALESCE(source_url,'')),lower($1))>0"
        " OR strpos(COALESCE(task_id::text,''),lower($1))>0"
        "), projection AS ("
        " SELECT jsonb_build_object('total',(SELECT count(*) FROM filtered),"
        " 'videos',COALESCE((SELECT jsonb_agg(to_jsonb(v) ORDER BY v.updated_at DESC,v.task_id NULLS LAST)"
        " FROM (SELECT * FROM filtered ORDER BY updated_at DESC,task_id NULLS LAST LIMIT $2::bigint OFFSET $3::bigint) v),'[]'::jsonb))::text AS body"
        ") SELECT CASE WHEN octet_length(body)<=4194304 THEN body ELSE NULL END FROM projection";
    vr_db_transaction *tx=NULL;
    vr_db_result *set=NULL,*result=NULL;
    char l[32],o[32];
    *response=NULL;
    if(limit<1||limit>50||offset<0||offset>100000||(search&&strlen(search)>512U)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid grouped agent video query");return false;
    }
    (void)snprintf(l,sizeof(l),"%lld",(long long)limit);
    (void)snprintf(o,sizeof(o),"%lld",(long long)offset);
    const char *params[]={search,l,o};
    /* Off-loop caller uses existing bounded DB lane. Read-only transaction
     * scope avoids changing global session settings or business rows. */
    if(!vr_db_transaction_begin(db,&tx,error))return false;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&set,error))goto done;
    if(!vr_db_transaction_query(tx,sql,3,params,&result,error))goto done;
    size_t n=0;
    const char *body=vr_db_result_rows(result)==1?vr_db_result_value(result,0,0,&n):NULL;
    if(body&&n<=4194304U){
        *response=malloc(n+1U);
        if(*response)memcpy(*response,body,n+1U);
    }
    if(!*response)vr_error_set(error,VR_ERROR_INTERNAL,"grouped agent video projection unavailable");
done:
    vr_db_result_free(set);vr_db_result_free(result);
    vr_db_transaction_rollback(tx);
    return *response!=NULL;
}
