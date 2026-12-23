#include "videoroll/subtitle_agents.h"

#include <stdlib.h>
#include <string.h>

#define AGENT_UTC(column) \
    "to_char(" column " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN extract(microseconds from " column ")::bigint%1000000=0 THEN 'Z'" \
    " WHEN extract(microseconds from " column ")::bigint%1000=0 THEN" \
    " to_char(" column " AT TIME ZONE 'UTC','.MS\"Z\"') ELSE" \
    " to_char(" column " AT TIME ZONE 'UTC','.US\"Z\"') END"

/* No checkpoint, lease, normalized_term or internal event metadata in DTO.
 * Hydrate only the empty/not-array steps; preserve existing nonempty arrays,
 * and filter event payloads to objects in original chronological/id order. */
#define AGENT_DTO(summary) \
    "jsonb_build_object('id',r.id,'agent_type',r.agent_type,'status',r.status," \
    "'term',r.term,'domain',r.domain,'target_lang',r.target_lang,'task_id',r.task_id," \
    "'subtitle_job_id',r.subtitle_job_id,'subtitle_job_status'," \
    "(SELECT j.status::text FROM subtitle_jobs j WHERE j.id=r.subtitle_job_id)," \
    "'query',r.query,'steps',CASE WHEN " summary " THEN '[]'::jsonb" \
    " WHEN jsonb_typeof(r.steps)='array' THEN CASE WHEN r.steps<>'[]'::jsonb THEN r.steps" \
    " ELSE COALESCE((SELECT jsonb_agg(e.event ORDER BY e.created_at,e.id)" \
    " FROM translation_agent_events e WHERE e.run_id=r.id AND jsonb_typeof(e.event)='object'),'[]'::jsonb) END" \
    " ELSE COALESCE((SELECT jsonb_agg(e.event ORDER BY e.created_at,e.id)" \
    " FROM translation_agent_events e WHERE e.run_id=r.id AND jsonb_typeof(e.event)='object'),'[]'::jsonb) END," \
    "'result',CASE WHEN " summary " OR jsonb_typeof(r.result)<>'object' THEN '{}'::jsonb ELSE r.result END," \
    "'error',r.error,'knowledge_item_id',r.knowledge_item_id,'parent_agent_run_id',r.parent_agent_run_id," \
    "'started_at'," AGENT_UTC("r.started_at") ",'finished_at'," AGENT_UTC("r.finished_at") "," \
    "'created_at'," AGENT_UTC("r.created_at") ",'updated_at'," AGENT_UTC("r.updated_at") ")"

int vr_subtitle_agent_runs(vr_db_pool *db,const char *const filters[6],
                          bool descendants,const char *id,char **response,
                          const char **detail,vr_error *error) {
    static const char list_sql[]=
        "SELECT COALESCE(jsonb_agg(" AGENT_DTO("$6::boolean")
        " ORDER BY r.updated_at DESC,r.started_at DESC,r.id DESC),'[]'::jsonb)::text"
        " FROM (SELECT * FROM translation_agent_runs WHERE ($1::text IS NULL OR status=$1)"
        " AND ($3::uuid IS NULL OR task_id=$3) AND (NOT $4::boolean OR task_id IS NULL)"
        " ORDER BY updated_at DESC,started_at DESC,id DESC LIMIT $2::bigint OFFSET $5::bigint) r";
    static const char tree_sql[]=
        "WITH RECURSIVE roots AS (SELECT id FROM translation_agent_runs WHERE parent_agent_run_id IS NULL"
        " AND ($1::text IS NULL OR status=$1) ORDER BY updated_at DESC,started_at DESC LIMIT $2::bigint),"
        " agent_tree AS (SELECT r.* FROM translation_agent_runs r JOIN roots ON roots.id=r.id"
        " UNION ALL SELECT child.* FROM translation_agent_runs child JOIN agent_tree parent ON child.parent_agent_run_id=parent.id)"
        " SELECT COALESCE(jsonb_agg(" AGENT_DTO("false")
        " ORDER BY r.updated_at DESC,r.started_at DESC),'[]'::jsonb)::text FROM agent_tree r";
    static const char detail_sql[]=
        "SELECT " AGENT_DTO("false") "::text FROM translation_agent_runs r WHERE r.id=$1::uuid";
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
