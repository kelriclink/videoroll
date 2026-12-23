#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_embedding_runtime.h"
#include "videoroll/subtitle_translate_settings.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>

#define RUNTIME_LIMIT (4U*1024U*1024U)
static char *trimmed(const vr_json_document *doc,const char *key) {
    const char *s;size_t n;
    if (!vr_json_object_string(doc,key,&s,&n)) return strdup("");
    size_t start=0,len=0;
    if (!vr_management_trim_unicode_space(s,n,&start,&len)) return NULL;
    return strndup(s+start,len);
}
static bool set_string(vr_json_document *out,const char *key,const char *value,vr_error *e) {
    return vr_json_object_set_string(out,key,value,strlen(value),e);
}
static bool set_public_config(vr_json_document *out,const vr_json_document *base,char **model,
                              int64_t *dims,vr_error *e) {
    char *provider=trimmed(base,"rag_embedding_provider"),*device=trimmed(base,"rag_embedding_device");
    *model=trimmed(base,"rag_embedding_model");
    *dims=1;
    (void)vr_json_object_i64(base,"rag_embedding_dimensions",dims);
    if (*dims<1) *dims=1;
    bool okay=provider && device && *model &&
        set_string(out,"provider",provider,e) && set_string(out,"device",device,e) &&
        set_string(out,"model",*model,e) && vr_json_object_set_i64(out,"configured_dimensions",*dims,e);
    free(provider);free(device);return okay;
}
bool vr_subtitle_embedding_runtime_read(vr_db_pool *db,char **response,vr_error *e) {
    /* Same original settings and one read-only transaction with bounded local
     * SQL. Use normal read committed statements (like the Rust queries).
     * All work is dispatched off the event loop by the HTTP DB lane. */
    static const char initial[]=
        "{\"provider\":\"\",\"model\":\"\",\"device\":\"\",\"configured_dimensions\":1,"
        "\"supported\":false,\"pgvector_version\":\"\",\"column_type\":\"\","
        "\"total_embeddings\":0,\"active_embeddings\":0,\"buckets\":[],"
        "\"hnsw_index_present\":false,\"hnsw_usable_for_current_query\":false,"
        "\"search_mode\":\"unavailable\",\"detail\":\"\"}";
    static const char meta_sql[]=
        "SELECT COALESCE((SELECT extversion FROM pg_extension WHERE extname='vector'),'')::text,"
        " COALESCE((SELECT format_type(a.atttypid,a.atttypmod) FROM pg_attribute a"
        " JOIN pg_class t ON t.oid=a.attrelid JOIN pg_namespace n ON n.oid=t.relnamespace"
        " WHERE n.nspname=current_schema() AND t.relname='translation_knowledge_items'"
        " AND a.attname='embedding' AND NOT a.attisdropped),'')::text,"
        " EXISTS(SELECT 1 FROM pg_class t JOIN pg_namespace n ON n.oid=t.relnamespace"
        " WHERE n.nspname=current_schema() AND t.relname='translation_knowledge_items')::text";
    static const char buckets_sql[]=
        "WITH buckets AS (SELECT COALESCE(embedding_model,'') AS embedding_model,vector_dims(embedding) AS dimensions,"
        " COUNT(*)::bigint AS count FROM translation_knowledge_items WHERE embedding IS NOT NULL GROUP BY 1,2)"
        " SELECT jsonb_build_object('buckets',COALESCE(jsonb_agg(to_jsonb(buckets) ORDER BY count DESC,embedding_model,dimensions),'[]'::jsonb),"
        " 'total_embeddings',COALESCE(SUM(count),0)::bigint,"
        " 'active_embeddings',COALESCE(SUM(count) FILTER (WHERE dimensions=$1::bigint AND"
        " ($2::text='' OR embedding_model=$2 OR right(embedding_model,char_length($2)+1)=':'||$2)),0)::bigint,"
        " 'hnsw_index_present',EXISTS(SELECT 1 FROM pg_indexes WHERE schemaname=current_schema()"
        " AND tablename='translation_knowledge_items' AND lower(indexdef) LIKE '% using hnsw %'))::text FROM buckets";
    vr_db_transaction *tx=NULL;
    vr_db_result *r=NULL;vr_json_document *base=NULL,*out=NULL,*metrics=NULL;
    char *base_json=NULL,*model=NULL,*version=NULL,*column=NULL;
    *response=NULL;int64_t dims;
    bool okay=false;size_t n=0;
    const char *diagnostic="embedding runtime diagnostics unavailable";
    if (!vr_db_transaction_begin(db,&tx,e) ||
        !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&r,e)) goto done;
    vr_db_result_free(r);r=NULL;
    if (!vr_db_transaction_query(tx,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'null'::jsonb)::text",
                                 0,NULL,&r,e)) goto done;
    const char *s=vr_db_result_value(r,0,0,&n);
    if (!s || !vr_subtitle_translate_base_view_json(s,n,&base_json,e) ||
        !vr_json_parse(base_json,strlen(base_json),RUNTIME_LIMIT,&base,e) ||
        !vr_json_parse(initial,strlen(initial),RUNTIME_LIMIT,&out,e) ||
        !set_public_config(out,base,&model,&dims,e)) goto done;
    vr_db_result_free(r);r=NULL;
    if (!vr_db_transaction_query(tx,meta_sql,0,NULL,&r,e)) goto unavailable;
    s=vr_db_result_value(r,0,0,&n);version=s?strndup(s,n):NULL;
    s=vr_db_result_value(r,0,1,&n);column=s?strndup(s,n):NULL;
    s=vr_db_result_value(r,0,2,&n);bool table_present=s && (!strcmp(s,"true") || !strcmp(s,"t"));
    vr_db_result_free(r);r=NULL;
    if (!version || !column) goto done;
    if (!*version) {
        okay=set_string(out,"column_type",column,e) &&
            set_string(out,"detail","pgvector extension is not installed",e);
        goto finish;
    }
    /* Common schema absence diagnostics are known static messages. Do not
     * return raw libpq error text (may reveal DB internals/SQL). */
    if (!table_present) {
        diagnostic="sqlx_core::error::Error: error returned from database: relation \"translation_knowledge_items\" does not exist";
        goto unavailable;
    }
    if (!*column) {
        diagnostic="sqlx_core::error::Error: error returned from database: column \"embedding\" does not exist";
        goto unavailable;
    }
    char dimensions[32];(void)snprintf(dimensions,sizeof(dimensions),"%lld",(long long)dims);
    if (!vr_db_transaction_query(tx,buckets_sql,2,(const char *const[]){dimensions,model},&r,e)) goto unavailable;
    s=vr_db_result_value(r,0,0,&n);
    if (!s || !vr_json_parse(s,n,RUNTIME_LIMIT,&metrics,e)) goto done;
    vr_db_result_free(r);r=NULL;
    bool hnsw=false;
    if (!vr_json_object_bool(metrics,"hnsw_index_present",&hnsw)) goto done;
    char expected[64];(void)snprintf(expected,sizeof(expected),"vector(%s)",dimensions);
    bool usable=hnsw && !strcasecmp(column,expected);
    const char *detail=usable?"":
        !strcasecmp(column,"vector")?"embedding column has variable dimensions; current raw-vector HNSW query is unavailable":
        hnsw?"HNSW index exists but does not match the configured vector dimension/query shape":
        "no usable HNSW index for the current embedding query";
    static const char *const fields[]={"buckets","total_embeddings","active_embeddings","hnsw_index_present"};
    vr_json_value root=vr_json_root_value(metrics);
    for (size_t i=0;i<sizeof(fields)/sizeof(*fields);i++)
        if (!vr_json_object_copy_value(out,fields[i],metrics,vr_json_object_get_value(metrics,root,fields[i]),e)) goto done;
    okay=set_string(out,"pgvector_version",version,e) && set_string(out,"column_type",column,e) &&
        vr_json_object_set_bool(out,"supported",true,e) && vr_json_object_set_bool(out,"hnsw_usable_for_current_query",usable,e) &&
        set_string(out,"search_mode",usable?"hnsw":"exact_scan",e) && set_string(out,"detail",detail,e);
    goto finish;
unavailable:
    okay=set_string(out,"detail",diagnostic,e);
finish:
    if (okay) okay=vr_json_write(out,response,&n,e);
done:
    vr_db_result_free(r);if (tx) vr_db_transaction_rollback(tx);
    vr_json_document_free(base);vr_json_document_free(out);vr_json_document_free(metrics);
    free(base_json);free(model);free(version);free(column);
    return okay;
}
