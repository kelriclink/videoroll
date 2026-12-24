#define _POSIX_C_SOURCE 200809L
#include "videoroll/knowledge_rebuild_noop_fixture.h"
#include "yyjson.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Rust str::trim White_Space, in UTF8 PostgreSQL. */
#define WS "chr(9)||chr(10)||chr(11)||chr(12)||chr(13)||chr(32)||chr(133)||chr(160)||chr(5760)||" \
    "chr(8192)||chr(8193)||chr(8194)||chr(8195)||chr(8196)||chr(8197)||chr(8198)||chr(8199)||" \
    "chr(8200)||chr(8201)||chr(8202)||chr(8232)||chr(8233)||chr(8239)||chr(8287)||chr(12288)"
#define SKIP(v) "right(rtrim(" v ",(SELECT chars FROM ws)),1) IN ('',':')"

#define EXPAND " CROSS JOIN LATERAL (SELECT a AS child FROM jsonb_array_elements(CASE WHEN jsonb_typeof(w.v)='array' THEN w.v ELSE '[]'::jsonb END) a" \
    " UNION ALL SELECT e.value FROM jsonb_each(CASE WHEN jsonb_typeof(w.v)='object' THEN w.v ELSE '{}'::jsonb END) e) t WHERE w.d<128"
#define VALUE_CHECK "count(*)<=32768 AND COALESCE(bool_and(" \
    "CASE jsonb_typeof(v) WHEN 'number' THEN length(v::text)<=128 AND v::text~'^-?[0-9]+([.][0-9]+)?$'" \
    " WHEN 'array' THEN d<128 WHEN 'object' THEN d<128 ELSE true END),true)"
/* Complete settings Value proof before projecting only local model and
 * dimensions. Never returns cipher, endpoint, model path or raw Value.
 * Other provider config is held before any model operation. */
static const char config_sql[]=
    "WITH RECURSIVE selected AS MATERIALIZED (SELECT value_json AS v FROM app_settings WHERE key='subtitle.translate'),"
    " bounded AS MATERIALIZED (SELECT v FROM selected WHERE octet_length(v::text)<=1048576),"
    " walk(v,d) AS (SELECT v,1 FROM bounded UNION ALL SELECT t.child,w.d+1 FROM walk w" EXPAND "),"
    " checked AS MATERIALIZED (SELECT " VALUE_CHECK " AS valid FROM (SELECT v,d FROM walk LIMIT 32769) nodes),"
    " admitted AS MATERIALIZED (SELECT v FROM bounded WHERE (SELECT valid FROM checked)"
    " AND jsonb_typeof(v->'rag_embedding_provider')='string' AND v->>'rag_embedding_provider'='local'"
    " AND (jsonb_typeof(v->'rag_embedding_model') IS DISTINCT FROM 'string' OR octet_length(v->>'rag_embedding_model')<=4096)"
    " AND current_setting('server_encoding')='UTF8' AND current_setting('client_encoding')='UTF8')"
    " SELECT 'local:'||btrim(CASE WHEN jsonb_typeof(v->'rag_embedding_model')='string'"
    " AND v->>'rag_embedding_model'<>'' THEN v->>'rag_embedding_model' ELSE 'text-embedding-3-small' END," WS "),"
    " CASE WHEN jsonb_typeof(v->'rag_embedding_dimensions')='number'"
    " AND (v->>'rag_embedding_dimensions')~'^-?[0-9]+$' THEN"
    " CASE WHEN (v->>'rag_embedding_dimensions')::numeric BETWEEN 1 AND 9223372036854775807"
    " THEN LEAST((v->>'rag_embedding_dimensions')::numeric,4096)::bigint ELSE 1536 END"
    " ELSE 1536 END::text FROM admitted";
/* Exact SELECT/filter/order/limit from original, then SQL-only predicates
 * on selected rows. A formatted label line is dropped iff trailing-trimmed
 * text is empty or ends ':'. For aliases use final nonblank string, since
 * joining previous strings cannot change suffix; qualify whole Value.
 * Cap <=512 selected rows, 1MiB per row text, 64KiB aliases and 32K total
 * JSON nodes (conservative fixture subset). No selected text leaves DB. */
static const char rows_sql[]=
    "WITH RECURSIVE ws AS MATERIALIZED (SELECT " WS " AS chars), selected AS MATERIALIZED ("
    " SELECT id,item_type,term,translation,domain,aliases,title,content,description"
    " FROM translation_knowledge_items WHERE ($1::text IS NULL OR item_type=$1)"
    " AND ($2::text IS NULL OR status=$2)"
    " ORDER BY CASE WHEN last_verified_at IS NULL THEN 0 ELSE 1 END,last_verified_at ASC,created_at ASC,id ASC LIMIT $3::bigint),"
    " bounded AS MATERIALIZED (SELECT * FROM selected WHERE (SELECT count(*) FROM selected)<=512"
    " AND id IS NOT NULL AND item_type IS NOT NULL AND term IS NOT NULL AND translation IS NOT NULL"
    " AND domain IS NOT NULL AND aliases IS NOT NULL AND title IS NOT NULL AND content IS NOT NULL AND description IS NOT NULL"
    " AND octet_length(aliases::text)<=65536"
    " AND octet_length(item_type)::bigint+octet_length(term)+octet_length(translation)+octet_length(domain)"
    " +octet_length(title)+octet_length(content)+octet_length(description)<=1048576),"
    " walk(v,d) AS (SELECT aliases,1 FROM bounded UNION ALL SELECT t.child,w.d+1 FROM walk w" EXPAND "),"
    " checked AS MATERIALIZED (SELECT " VALUE_CHECK " AS valid FROM (SELECT v,d FROM walk LIMIT 32769) nodes),"
    " classified AS MATERIALIZED (SELECT " SKIP("item_type") " AND " SKIP("term") " AND " SKIP("translation")
    " AND " SKIP("domain") " AND " SKIP("title") " AND " SKIP("content") " AND " SKIP("description")
    " AND COALESCE((SELECT " SKIP("a.value #>> '{}'") " FROM jsonb_array_elements("
    " CASE WHEN jsonb_typeof(b.aliases)='array' THEN b.aliases ELSE '[]'::jsonb END)"
    " WITH ORDINALITY a(value,ord) WHERE jsonb_typeof(a.value)='string' AND btrim(a.value #>> '{}',(SELECT chars FROM ws))<>''"
    " ORDER BY ord DESC LIMIT 1),true) AS skipped FROM bounded b)"
    " SELECT (SELECT count(*) FROM selected)::text,"
    " ((SELECT count(*) FROM selected)=(SELECT count(*) FROM bounded)"
    " AND (SELECT valid FROM checked) AND COALESCE((SELECT bool_and(skipped) FROM classified),true))::text";
static bool active(const atomic_bool *cancelled){return !cancelled||!atomic_load(cancelled);}
static bool cmd(vr_db_transaction *tx,const char *sql,vr_error *error){
    vr_db_result *r=NULL;bool okay=vr_db_transaction_query(tx,sql,0,NULL,&r,error);vr_db_result_free(r);return okay;
}
static bool rows(const vr_db_result *r,size_t n,size_t cols){
    return vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==n&&vr_db_result_columns(r)==cols;
}
static bool exact(const vr_db_result *r,size_t col,const char *expected){
    size_t n;const char *v=vr_db_result_value(r,0,col,&n);return v&&n==strlen(expected)&&!memcmp(v,expected,n);
}
static bool number(const vr_db_result *r,size_t col,uint64_t max,uint64_t *value){
    size_t n;const char *v=vr_db_result_value(r,0,col,&n);
    if(!v||!n||n>10U)return false;
    uint64_t x=0;
    for(size_t i=0;i<n;++i){if(v[i]<'0'||v[i]>'9')return false;x=x*10U+(uint64_t)(v[i]-'0');if(x>max)return false;}
    *value=x;return true;
}
static bool marker_ok(const char *s){return s&&strlen(s)==32U&&strspn(s,"0123456789abcdef")==32U;}
static char *receipt(const char *model,uint64_t dims,uint64_t count){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return NULL;
    yyjson_mut_val *o=yyjson_mut_obj(d);char *body=NULL;
    if(o&&yyjson_mut_obj_add_uint(d,o,"total",count)&&yyjson_mut_obj_add_uint(d,o,"updated",0)&&
        yyjson_mut_obj_add_uint(d,o,"failed",0)&&yyjson_mut_obj_add_uint(d,o,"skipped",count)&&
        yyjson_mut_obj_add_str(d,o,"embedding_model",model)&&yyjson_mut_obj_add_uint(d,o,"dimensions",dims)&&
        yyjson_mut_obj_add_arr(d,o,"errors")){
        yyjson_mut_doc_set_root(d,o);body=yyjson_mut_write(d,0,NULL);
    }
    yyjson_mut_doc_free(d);return body;
}
int vr_knowledge_rebuild_noop_fixture(vr_db_pool *db,const char *marker,const char *item_type,
    const char *status,int64_t limit,const atomic_bool *cancelled,char **response,vr_error *error){
    if(!response||!error)return 500;
    *response=NULL;vr_error_clear(error);
    if(!db||!marker_ok(marker)||limit<1||limit>10000||
        (item_type&&strcmp(item_type,"term")&&strcmp(item_type,"document"))||(status&&strlen(status)>256U))return 400;
    if(!active(cancelled))return 503;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *model=NULL;int result=500;uint64_t dims=0,count=0;
    if(!vr_db_transaction_begin(db,&tx,error))return 500;
    if(!cmd(tx,"SET TRANSACTION READ ONLY",error)||!cmd(tx,"SET LOCAL statement_timeout='1000ms'",error)||
       !cmd(tx,"SET LOCAL lock_timeout='250ms'",error))goto done;
    if(!active(cancelled)){result=503;goto done;}
    if(!vr_db_transaction_query(tx,"SELECT (count(*)=1 AND COALESCE(bool_and(marker=$1),false)"
       " AND current_setting('transaction_read_only')='on')::text FROM vr_knowledge_rebuild_fixture",1,
       (const char*const[]){marker},&r,error)||!rows(r,1,1)||!exact(r,0,"true"))goto done;
    vr_db_result_free(r);r=NULL;
    if(!active(cancelled)){result=503;goto done;}
    if(!vr_db_transaction_query(tx,config_sql,0,NULL,&r,error))goto done;
    if(!rows(r,1,2)){result=501;goto done;}
    size_t n=0;const char *key=vr_db_result_value(r,0,0,&n);
    if(!key||n<6U||n>4102U||memcmp(key,"local:",6U)||!number(r,1,4096U,&dims)||!dims){result=501;goto done;}
    model=strndup(key,n);if(!model)goto done;
    vr_db_result_free(r);r=NULL;
    if(!active(cancelled)){result=503;goto done;}
    char max[32];int written=snprintf(max,sizeof(max),"%" PRId64,limit);
    if(written<=0||(size_t)written>=sizeof(max))goto done;
    if(!vr_db_transaction_query(tx,rows_sql,3,(const char*const[]){item_type,status&&*status?status:NULL,max},&r,error))goto done;
    if(!rows(r,1,2)||!number(r,0,512U,&count)||!exact(r,1,"true")){result=501;goto done;}
    if(!active(cancelled)){result=503;goto done;}
    result=200;
done:
    vr_db_result_free(r);
    if(result==200){if(!vr_db_transaction_commit(tx,error))result=500;}
    else vr_db_transaction_rollback(tx);
    if(result==200&&!active(cancelled))result=503;
    if(result==200){*response=receipt(model,dims,count);if(!*response)result=500;}
    free(model);return result;
}
