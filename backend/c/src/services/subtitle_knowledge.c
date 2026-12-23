#include "videoroll/subtitle_knowledge.h"

#include <stdlib.h>
#include <string.h>

/* Chrono DateTime<Utc> uses Z and 0/3/6 fractional digits for PG microseconds.
 * Format only typed DTO columns; never rewrite timestamps embedded in JSON.
 * Keep the unformatted timestamptz values for the original chronological order. */
#define KNOWLEDGE_UTC_TIMESTAMP(column) \
    "to_char(" column " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN extract(microseconds from " column ")::bigint%1000000=0 THEN 'Z'" \
    " WHEN extract(microseconds from " column ")::bigint%1000=0 THEN" \
    " to_char(" column " AT TIME ZONE 'UTC','.MS\"Z\"') ELSE" \
    " to_char(" column " AT TIME ZONE 'UTC','.US\"Z\"') END"

bool vr_knowledge_list(vr_db_pool *db,const char *const filters[6],
                       char **response,vr_error *error) {
    static const char sql[]=
        "SELECT COALESCE(jsonb_agg((to_jsonb(row)||jsonb_build_object("
        "'created_at'," KNOWLEDGE_UTC_TIMESTAMP("row.created_at")
        ",'updated_at'," KNOWLEDGE_UTC_TIMESTAMP("row.updated_at")
        ",'last_verified_at'," KNOWLEDGE_UTC_TIMESTAMP("row.last_verified_at")
        ")) ORDER BY row.updated_at DESC,row.created_at DESC),'[]'::jsonb)::text"
        " FROM (SELECT id,item_type,term,translation,target_lang,domain,"
        " CASE WHEN jsonb_typeof(aliases)='array' THEN aliases ELSE '[]'::jsonb END AS aliases,"
        "title,content,description,"
        " CASE WHEN jsonb_typeof(sources)='array' THEN sources ELSE '[]'::jsonb END AS sources,"
        "confidence,status,created_by,usage_count,embedding_model,last_verified_at,created_at,updated_at"
        " FROM translation_knowledge_items WHERE"
        " ($1::text IS NULL OR item_type=$1) AND ($2::text IS NULL OR status=$2)"
        " AND ($3::text IS NULL OR term ILIKE ('%'||$3||'%') OR translation ILIKE ('%'||$3||'%')"
        " OR title ILIKE ('%'||$3||'%') OR description ILIKE ('%'||$3||'%')"
        " OR content ILIKE ('%'||$3||'%') OR domain ILIKE ('%'||$3||'%'))"
        " AND ($4::text IS NULL OR domain ILIKE ('%'||$4||'%'))"
        " ORDER BY updated_at DESC,created_at DESC LIMIT $5::bigint OFFSET $6::bigint) row";
    vr_db_result *result=NULL;
    *response=NULL;
    if (!vr_db_query_params(db,sql,6,filters,&result,error)) return false;
    size_t length=0;
    const char *value=vr_db_result_rows(result)>0?vr_db_result_value(result,0,0,&length):NULL;
    if (value) {
        *response=malloc(length+1);
        if (*response) memcpy(*response,value,length+1);
    }
    vr_db_result_free(result);
    if (!*response) {
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"knowledge projection unavailable");
        return false;
    }
    return true;
}

int vr_knowledge_delete(vr_db_pool *db,const char *id,const char **detail,
                         vr_error *error) {
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if (!gate || (strcmp(gate,"true") && strcmp(gate,"1"))) {
        *detail="conflict: V1 knowledge deletion disabled";
        return 409;
    }
    *detail="internal server error";
    vr_db_result *result=NULL;
    unsigned long changed=0;
    /* Original FK ON DELETE SET NULL preserves existing agent runs and
     * translation term matches. Do not delete tasks or other history. */
    if (!vr_db_query_params(db,"DELETE FROM translation_knowledge_items WHERE id=$1::uuid",
                           1,&id,&result,error)) return 500;
    bool okay=vr_db_result_affected_rows(result,&changed);
    vr_db_result_free(result);
    if (!okay) return 500;
    if (!changed) {
        *detail="resource not found: knowledge item not found";
        return 404;
    }
    return 200;
}
