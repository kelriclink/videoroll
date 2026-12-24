#include "videoroll/subtitle_knowledge.h"

#include <stdlib.h>
#include <string.h>

/* GET Knowledge DTO: Chrono's UTC AutoSi fractional precision and
 * serde's f64 JSON number/null semantics. Keep raw timestamp columns for
 * ORDER BY; opaque aliases/sources are not recursively rewritten. */
#define KNOWLEDGE_UTC_US(column) "to_char((" column ") AT TIME ZONE 'UTC','US')"
#define KNOWLEDGE_UTC_TIMESTAMP(column) \
    "(to_char((" column ") AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS') ||" \
    " CASE WHEN " KNOWLEDGE_UTC_US(column) "='000000' THEN ''" \
    " WHEN right(" KNOWLEDGE_UTC_US(column) ",3)='000' THEN '.'||left(" KNOWLEDGE_UTC_US(column) ",3)" \
    " ELSE '.'||" KNOWLEDGE_UTC_US(column) " END ||'Z')"
#define KNOWLEDGE_DATE_OK(column) \
    "(COALESCE(isfinite(" column ") AND extract(year FROM (" column ") AT TIME ZONE 'UTC') BETWEEN 1 AND 9999,false))"
#define KNOWLEDGE_CONFIDENCE_OK \
    "(COALESCE(CASE WHEN row.confidence::text IN ('NaN','Infinity','-Infinity') THEN true" \
    " ELSE current_setting('extra_float_digits')::int>=1 AND abs(row.confidence)<=1e308::float8" \
    " AND (row.confidence=0 OR abs(row.confidence)>=1e-308::float8) END,false))"
#define KNOWLEDGE_READ_OK \
    "(" KNOWLEDGE_DATE_OK("row.created_at") " AND " KNOWLEDGE_DATE_OK("row.updated_at") \
    " AND (row.last_verified_at IS NULL OR " KNOWLEDGE_DATE_OK("row.last_verified_at") ")" \
    " AND " KNOWLEDGE_CONFIDENCE_OK ")"
#define KNOWLEDGE_CONFIDENCE \
    "(CASE WHEN row.confidence::text IN ('NaN','Infinity','-Infinity') THEN 'null'::json" \
    " WHEN row.confidence::text ~ '^-?[0-9]+$' THEN (row.confidence::text||'.0')::json" \
    " ELSE row.confidence::text::json END)"
/* json rather than jsonb keeps the typed float lexical form (including
 * ordinary integral values and negative zero). These are exactly the
 * original nineteen public fields, never embedding vectors/hashes. */
#define KNOWLEDGE_READ_FIELDS \
    "'id',row.id,'item_type',row.item_type,'term',row.term,'translation',row.translation," \
    "'target_lang',row.target_lang,'domain',row.domain,'aliases',row.aliases," \
    "'title',row.title,'content',row.content,'description',row.description,'sources',row.sources," \
    "'confidence'," KNOWLEDGE_CONFIDENCE ",'status',row.status,'created_by',row.created_by," \
    "'usage_count',row.usage_count,'embedding_model',row.embedding_model," \
    "'last_verified_at'," KNOWLEDGE_UTC_TIMESTAMP("row.last_verified_at") \
    ",'created_at'," KNOWLEDGE_UTC_TIMESTAMP("row.created_at") \
    ",'updated_at'," KNOWLEDGE_UTC_TIMESTAMP("row.updated_at")

bool vr_knowledge_list(vr_db_pool *db,const char *const filters[6],
                       char **response,vr_error *error) {
    static const char sql[]=
        "SELECT CASE WHEN COALESCE(bool_and(" KNOWLEDGE_READ_OK "),true) THEN"
        " COALESCE(json_agg(json_build_object(" KNOWLEDGE_READ_FIELDS ") ORDER BY row.updated_at DESC,row.created_at DESC)"
        " FILTER (WHERE " KNOWLEDGE_READ_OK "),'[]'::json)::text END"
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
    if (!value) {
        vr_db_result_free(result);
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"knowledge read contains an unqualified typed value");
        return false;
    }
    *response=malloc(length+1);
    if (*response) memcpy(*response,value,length+1);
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
