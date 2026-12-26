#define _POSIX_C_SOURCE 200809L
#include "videoroll/v2_rag_catalog_draft.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/rag_lexical_score.h"
#include "videoroll/rag_synthetic_rank.h"
#include "yyjson.h"
#include <curl/curl.h>
#include <float.h>
#include <math.h>
#include <fenv.h>
#include <locale.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define RESPONSE_CAP (8U*1024U*1024U)
/* These are the Rust-scoped compatibility views from migration32, not
 * V1 subtitle knowledge rows or a second corpus. SQL field order and casts
 * follow KnowledgeItem and AgentRun's actual serde shape. Use json for
 * typed float4 textual projection rather than letting jsonb coerce spelling. */
#define UTC_US(f) "to_char(" f " AT TIME ZONE 'UTC','US')"
#define UTC(f) "(to_char(" f " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')|| CASE WHEN " UTC_US(f) "='000000' THEN '' WHEN right(" UTC_US(f) ",3)='000' THEN '.'||left(" UTC_US(f) ",3) ELSE '.'||" UTC_US(f) " END||'Z')"
#define DATE_INVALID(f) "(NOT isfinite(" f ") OR extract(year FROM " f " AT TIME ZONE 'UTC')>262142)"
#define DATE_HELD(f) "(extract(year FROM " f " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999)"
/* Conservative Value qualification identical to existing event read lane.
 * Distinguish impossible serde numeric from an unqualified bounded value. */
#define VALUE_INVALID(f) "jsonb_path_exists(" f ",'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))')"
#define VALUE_HELD(f) "(octet_length(" f "::text)>524288 OR jsonb_path_exists(" f ",'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')" \
    " OR EXISTS(SELECT 1 FROM jsonb_path_query(" f ",'strict $.** ? (@.type() == \"number\")') n(v)" \
    " WHERE NOT CASE WHEN n.v::text ~ '^(0|-?[1-9][0-9]*)$' THEN n.v::numeric BETWEEN -9223372036854775808::numeric AND 18446744073709551615::numeric" \
    " ELSE n.v::text ~ '^-?[0-9]+[.][0-9]+$' AND length(translate(n.v::text,'-.',''))<=15 END))"
/* Native NewKnowledge's only extra Value qualification: an array that
 * exactly equals PostgreSQL's own f32->f64 JSONB number widening. Never
 * relax VALUE_HELD for keywords, agents, scalar/object embedding, generic
 * decimals, excessive arrays, out-of-range or nested historical values.
 * Explicit CASE order protects numeric casts on arbitrary legacy JSONB. */
#define EMBEDDING_GENERATED(f) "(CASE WHEN jsonb_typeof(" f ")='array' THEN CASE WHEN jsonb_array_length(" f ") BETWEEN 16 AND 4096" \
    " AND octet_length(" f "::text)<=524288 AND current_setting('extra_float_digits')::int>=1 THEN" \
    " NOT EXISTS(SELECT 1 FROM jsonb_array_elements(" f ") a(v) WHERE NOT CASE WHEN jsonb_typeof(v)='number' THEN" \
    " CASE WHEN abs((v #>> '{}')::numeric)<=1000 AND ((v #>> '{}')::numeric=0 OR abs((v #>> '{}')::numeric)>=1e-45::numeric)" \
    " THEN v=to_jsonb((v #>> '{}')::real::float8) ELSE false END ELSE false END)" \
    " AND EXISTS(SELECT 1 FROM jsonb_array_elements(" f ") a(v) WHERE CASE WHEN jsonb_typeof(v)='number'" \
    " THEN abs((v #>> '{}')::numeric)>0.00000011920928955078125::numeric ELSE false END)" \
    " ELSE false END ELSE false END)"
#define KNOWLEDGE_QUALIFIED \
    " qualified AS MATERIALIZED (SELECT *,CASE WHEN id IS NULL OR collection IS NULL OR scope IS NULL OR kind IS NULL OR title IS NULL OR content IS NULL" \
    " OR language IS NULL OR keywords IS NULL OR confidence IS NULL OR created_at IS NULL OR updated_at IS NULL" \
    " OR " DATE_INVALID("created_at") " OR " DATE_INVALID("updated_at") " OR " DATE_INVALID("retain_until") \
    " OR " VALUE_INVALID("keywords") " OR " VALUE_INVALID("embedding") " THEN 2" \
    " WHEN " DATE_HELD("created_at") " OR " DATE_HELD("updated_at") " OR " DATE_HELD("retain_until") \
    " OR " VALUE_HELD("keywords") " OR (" VALUE_HELD("embedding") " AND NOT " EMBEDDING_GENERATED("embedding") ")" \
    " OR octet_length(title)>262144 OR octet_length(content)>524288 OR octet_length(source_ref)>262144" \
    " OR current_setting('extra_float_digits')::int<1 THEN 1 ELSE 0 END AS severity FROM selected)," \
    " projected AS MATERIALIZED (SELECT created_at,updated_at,severity,CASE WHEN severity=0 THEN json_build_object(" \
    " 'id',id,'collection',collection,'scope',scope,'task_id',task_id,'kind',kind,'source_ref',source_ref,'title',title,'content',content," \
    " 'language',language,'keywords',keywords,'embedding',embedding,'embedding_model',embedding_model," \
    " 'confidence',CASE WHEN confidence::text IN ('NaN','Infinity','-Infinity') THEN 'null'::json" \
    " WHEN confidence::text ~ '^-?[0-9]+$' THEN (confidence::text||'.0')::json ELSE confidence::text::json END," \
    " 'retain_until'," UTC("retain_until") ",'created_at'," UTC("created_at") ",'updated_at'," UTC("updated_at") ") END AS data FROM qualified)," \
    " bounds AS (SELECT count(*) n,COALESCE(max(severity),0) severity,COALESCE(sum(octet_length(data::text)),0)+count(*)*2+2 bytes FROM projected)"
static const char list_sql[]=
    "WITH selected AS MATERIALIZED (SELECT * FROM vr2_knowledge_items WHERE collection=$1"
    " AND (scope='global' OR task_id=$2::uuid) AND (retain_until IS NULL OR retain_until>now())"
    " ORDER BY created_at DESC LIMIT $3::bigint),"
    KNOWLEDGE_QUALIFIED
    " SELECT n::text,severity::text,CASE WHEN severity=0 AND bytes<=8388608 THEN"
    " (SELECT COALESCE(json_agg(data ORDER BY created_at DESC),'[]'::json)::text FROM projected) END FROM bounds";
static const char get_sql[]=
    "WITH selected AS MATERIALIZED (SELECT * FROM vr2_knowledge_items WHERE id=$1::uuid),"
    KNOWLEDGE_QUALIFIED
    " SELECT n::text,severity::text,CASE WHEN n=1 AND severity=0 AND bytes<=8388608 THEN"
    " (SELECT data::text FROM projected) END FROM bounds";
static const char agents_sql[]=
    "WITH selected AS MATERIALIZED (SELECT id,workflow_id,task_id,stage,state,plan,evidence,result,error,attempts,token_budget,started_at,finished_at,created_at"
    " FROM vr2_rag_agent_runs WHERE workflow_id=$1::uuid ORDER BY created_at LIMIT 513),"
    " qualified AS MATERIALIZED (SELECT *,CASE WHEN id IS NULL OR workflow_id IS NULL OR task_id IS NULL OR stage IS NULL OR state IS NULL"
    " OR plan IS NULL OR evidence IS NULL OR result IS NULL OR attempts IS NULL OR token_budget IS NULL"
    " OR " DATE_INVALID("started_at") " OR " DATE_INVALID("finished_at")
    " OR " VALUE_INVALID("plan") " OR " VALUE_INVALID("evidence") " OR " VALUE_INVALID("result") " THEN 2"
    " WHEN " DATE_HELD("started_at") " OR " DATE_HELD("finished_at")
    " OR " VALUE_HELD("plan") " OR " VALUE_HELD("evidence") " OR " VALUE_HELD("result")
    " OR octet_length(error)>262144 THEN 1 ELSE 0 END AS severity FROM selected),"
    " projected AS MATERIALIZED (SELECT created_at,severity,CASE WHEN severity=0 THEN json_build_object("
    " 'id',id,'workflow_id',workflow_id,'task_id',task_id,'stage',stage,'state',state,'plan',plan,'evidence',evidence,'result',result,"
    " 'error',error,'attempts',attempts,'token_budget',token_budget,'started_at'," UTC("started_at") ",'finished_at'," UTC("finished_at") ") END data FROM qualified),"
    " bounds AS (SELECT count(*) n,COALESCE(max(severity),0) severity,COALESCE(sum(octet_length(data::text)),0)+count(*)*2+2 bytes FROM projected)"
    " SELECT n::text,severity::text,CASE WHEN n<=512 AND severity=0 AND bytes<=8388608 THEN"
    " (SELECT COALESCE(json_agg(data ORDER BY created_at),'[]'::json)::text FROM projected) END FROM bounds";

typedef enum {RAG_LIST,RAG_GET,RAG_AGENTS,RAG_DELETE,RAG_CREATE,RAG_SEARCH} catalog_operation;
struct vr_v2_rag_catalog_owner {
    vr_db_pool *db;
    catalog_operation operation;
    /* All fields are immutable and owner lifetime retained until confirmed
     * handoff/reconciliation. Exact canonical typed id from qualified ingress. */
    char id[37];
    bool has_collection,has_task,has_limit;
    char collection[4097];size_t collection_len;
    char task[37];int64_t limit;
    /* Private synthetic DB attestation; no native owner/marker mint exists. */
    char database[64],role[64],system_id[21],marker[65];
    const char *create_frame;size_t create_length;
    const char *search_frame;size_t search_length;
    /* Created UUID retained for unknown/acknowledged-held reconciliation;
     * acknowledged body retained privately if handoff cannot complete. */
    char created_id[37];char *created_body;size_t created_body_len;
    atomic_bool consumed,tainted,delete_acknowledged,create_acknowledged; /* initialize false at future mint */
};
/* No authenticated raw ingress minted this owner. Not a compile flag or
 * caller boolean. Hard false before access, including read-only routes. */
static bool authority(const vr_v2_rag_catalog_owner *o){(void)o;return false;}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char s[37]){
    if(!s||s[36])return false;
    for(size_t i=0;i<36;i++){
        bool sep=i==8||i==13||i==18||i==23;
        if(sep?s[i]!='-':!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    }
    return true;
}
static bool valid_operation(catalog_operation op){
    switch(op){case RAG_LIST:case RAG_GET:case RAG_AGENTS:case RAG_DELETE:case RAG_CREATE:case RAG_SEARCH:return true;default:return false;}
}
static bool empty(const vr_v2_rag_result *r){return r&&r->state==VR_V2_RAG_HELD&&!r->status&&!r->body&&!r->length;}
static bool shape(vr_db_result *r,size_t rows,size_t cols){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==rows&&vr_db_result_columns(r)==cols;
}
static bool digits(const char *p,size_t cap){
    const char *end=memchr(p,0,cap);if(!end||end==p)return false;
    for(const char *q=p;q<end;q++)if(*q<'0'||*q>'9')return false;
    return true;
}
static bool lower_hex(const char marker[65]){
    if(marker[64])return false;
    for(size_t i=0;i<64;i++)if(!marker[i]||!strchr("0123456789abcdef",marker[i]))return false;
    return true;
}
static bool private_name(const char name[64]){
    const char *end=memchr(name,0,64);if(!end||end-name<=8||memcmp(name,"vr_b211_",8))return false;
    for(const char *q=name;q<end;q++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",*q))return false;
    return true;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *error){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,error);vr_db_result_free(r);return ok;
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,bool readonly,vr_error *error){
    if(!vr_db_transaction_begin(db,tx,error))return false;
    return (!readonly||command(*tx,"SET TRANSACTION READ ONLY",error))&&
        command(*tx,"SET LOCAL statement_timeout='3s'",error)&&command(*tx,"SET LOCAL lock_timeout='250ms'",error);
}
/* Independent isolated-fixture identity inside every transaction.
 * Marker is a future externally provisioned random app_settings key/value.
 * Clear PG's activity snapshot before each sole-client recheck. No read or
 * write on any database with different system/role/marker/socket/client. */
static bool fence(vr_db_transaction *tx,const vr_v2_rag_catalog_owner *o,vr_db_pool *db,vr_error *e){
    if(!authority(o)||o->db!=db||atomic_load(&o->tainted))return false;
    if(!command(tx,"SELECT pg_stat_clear_snapshot()",e))return false;
    char key[96];int n=snprintf(key,sizeof(key),"fixture.v2_rag.%s",o->marker);
    if(n<=0||(size_t)n>=sizeof(key))return false;
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,
        "SELECT current_database()=$1::text AND current_user=$2::text AND session_user=$2::text"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$3::text"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key=$4 AND value_json=to_jsonb($5::text))"
        " AND (SELECT count(*) FROM pg_stat_activity WHERE backend_type='client backend')=1"
        " AND EXISTS(SELECT 1 FROM pg_stat_activity WHERE pid=pg_backend_pid() AND backend_type='client backend'"
        " AND datname=current_database() AND usename=current_user)",
        5,(const char *const[]){o->database,o->role,o->system_id,key,o->marker},&r,e)&&shape(r,1,1);
    const char *proof=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=proof&&!strcmp(proof,"t");
    vr_db_result_free(r);return ok;
}
static bool commit(vr_v2_rag_catalog_owner *o,vr_db_transaction **tx,vr_error *e){
    bool ok=vr_db_transaction_commit(*tx,e);*tx=NULL;
    if(!ok)atomic_store(&o->tainted,true);
    return ok;
}
static void rollback(vr_v2_rag_catalog_owner *o,vr_db_transaction *tx){
    if(tx){atomic_store(&o->tainted,true);vr_db_transaction_rollback(tx);}
}
static void not_found(vr_v2_rag_result *out,vr_error *e){
    out->state=VR_V2_RAG_NOT_FOUND;out->status=404;
    vr_error_set(e,VR_ERROR_NOT_FOUND,"knowledge item not found");
}
static bool read_catalog(vr_v2_rag_catalog_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_v2_rag_result *out,vr_error *error){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,missing=false;
    char *copy=NULL;size_t length=0;
    if(!begin(db,&tx,true,error)||!alive(cancelled)||!fence(tx,o,db,error))goto done;
    if(o->operation==RAG_LIST){
        int64_t requested=o->has_limit?o->limit:50;requested=requested<1?1:requested>200?200:requested;
        char limit[16];snprintf(limit,sizeof(limit),"%" PRId64,requested);
        const char *p[]={o->has_collection?o->collection:"translation",o->has_task?o->task:NULL,limit};
        if(!vr_db_transaction_query(tx,list_sql,3,p,&r,error))goto done;
    }else if(!vr_db_transaction_query(tx,o->operation==RAG_GET?get_sql:agents_sql,1,
        (const char *const[]){o->id},&r,error))goto done;
    if(!shape(r,1,3))goto done;
    const char *n=vr_db_result_value(r,0,0,NULL),*severity=vr_db_result_value(r,0,1,NULL);
    if(!n||!severity)goto done;
    if(!strcmp(severity,"2")){vr_error_set(error,VR_ERROR_INTERNAL,"invalid native RAG typed data");goto done;}
    if(strcmp(severity,"0")){vr_error_set(error,VR_ERROR_UNAVAILABLE,"native RAG data outside qualified bounds");goto done;}
    if(o->operation==RAG_GET&&!strcmp(n,"0"))missing=true;
    else{
        if(o->operation==RAG_GET&&strcmp(n,"1"))goto done;
        const char *raw=vr_db_result_value(r,0,2,&length);
        if(!raw||!length||length>RESPONSE_CAP||memchr(raw,0,length))goto done;
        copy=malloc(length+1);if(!copy)goto done;memcpy(copy,raw,length);copy[length]=0;
    }
    if(!alive(cancelled)||!fence(tx,o,db,error))goto done;
    ok=commit(o,&tx,error);
    if(ok&&alive(cancelled)&&authority(o)&&o->db==db){
        if(missing)not_found(out,error);
        else{out->state=VR_V2_RAG_READ;out->status=200;out->body=copy;out->length=length;copy=NULL;}
    }else ok=false;
done:
    vr_db_result_free(r);rollback(o,tx);free(copy);
    return ok;
}
static bool delete_catalog(vr_v2_rag_catalog_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_v2_rag_result *out,vr_error *error){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool attempted=false,ok=false,absent=false;
    const char *p[]={o->id};unsigned long count=0;
    if(!begin(db,&tx,false,error)||!alive(cancelled)||!fence(tx,o,db,error)||
       !vr_db_transaction_query(tx,"SELECT id FROM vr2_knowledge_items WHERE id=$1::uuid FOR UPDATE",1,p,&r,error)||
       vr_db_result_type(r)!=VR_DB_RESULT_ROWS||vr_db_result_columns(r)!=1||vr_db_result_rows(r)>1)goto done;
    absent=vr_db_result_rows(r)==0;vr_db_result_free(r);r=NULL;
    if(!alive(cancelled)||!fence(tx,o,db,error))goto done;
    if(absent){
        ok=commit(o,&tx,error);
        if(ok&&alive(cancelled)&&authority(o)&&o->db==db){not_found(out,error);return true;}
        ok=false;goto done;
    }
    /* Check same exact physical native owner under the view's row lock
     * before applying DELETE. No row outside the original native view may
     * be mutated. Physical readback is only the same exact UUID. */
    if(!vr_db_transaction_query(tx,"SELECT id FROM translation_knowledge_items WHERE id=$1::uuid"
        " AND created_by='rust-v2' AND native_scope IS NOT NULL FOR UPDATE",1,p,&r,error)||!shape(r,1,1))goto done;
    const char *physical=vr_db_result_value(r,0,0,NULL);if(!physical||strcmp(physical,o->id))goto done;
    vr_db_result_free(r);r=NULL;
    if(!alive(cancelled)||!fence(tx,o,db,error))goto done;
    attempted=true;
    if(!vr_db_transaction_query(tx,"DELETE FROM vr2_knowledge_items WHERE id=$1::uuid",1,p,&r,error)||
       !vr_db_result_affected_rows(r,&count)||count!=1)goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,
        "SELECT NOT EXISTS(SELECT 1 FROM vr2_knowledge_items WHERE id=$1::uuid)"
        " AND NOT EXISTS(SELECT 1 FROM translation_knowledge_items WHERE id=$1::uuid)",1,p,&r,error)||!shape(r,1,1))goto done;
    const char *proof=vr_db_result_value(r,0,0,NULL);if(!proof||strcmp(proof,"t"))goto done;
    if(!alive(cancelled)||!fence(tx,o,db,error))goto done;
    ok=commit(o,&tx,error);
    if(ok){
        atomic_store(&o->delete_acknowledged,true);
        if(alive(cancelled)&&authority(o)&&o->db==db){out->state=VR_V2_RAG_DELETED;out->status=204;}
        else{out->state=VR_V2_RAG_DELETE_ACK_HELD;ok=false;}
    }
done:
    vr_db_result_free(r);rollback(o,tx);
    /* Void rollback is not proof of no effect. Even suppressed/zero write
     * after an eligible lock is unknown, never translate it into 404.
     * Acknowledged commit remains confirmed evidence even on late revoke. */
    if(!ok&&attempted&&!atomic_load(&o->delete_acknowledged))out->state=VR_V2_RAG_DELETE_UNKNOWN;
    return ok;
}
/* B216 NewKnowledge exact typed extraction and business validation.
 * Caller-supplied embeddings only: serde Value widens every f32 to f64
 * without arbitrary_precision; no call to embed() or external URL.
 * Decimal-to-f32 double rounding and serde Ryu/PG spelling boundary
 * remain unqualified; no raw transport or route admission is minted. */
#define CREATE_CAP (2U*1024U*1024U)
#define VECTOR_MAX 4096U
typedef struct {const char *p;size_t n;} text;
typedef struct {
    text collection,scope,task,kind,source,title,content,language,model;
    size_t keyword_count;bool keyword_too_long,embedding_present;
    vr_json_value keywords;
    size_t vector_count;
    float vector[VECTOR_MAX],confidence;
} knowledge_create;
static bool equal_text(text t,const char *s){return t.p&&t.n==strlen(s)&&!memcmp(t.p,s,t.n);}
static text literal(const char *s){return (text){s,strlen(s)};}
static bool string_field(vr_json_document *d,const char *key,const char *fallback,bool optional,text *out){
    vr_json_value v=vr_json_object_get_value(d,vr_json_root_value(d),key);
    if(!v){
        if(fallback){*out=literal(fallback);return true;}
        return optional;
    }
    if(optional&&vr_json_value_is_null(d,v))return true;
    return vr_json_value_is_string(d,v,&out->p,&out->n);
}
static float to_f32(double n){
    if(n>(double)FLT_MAX)return INFINITY;
    if(n<-(double)FLT_MAX)return -INFINITY;
    return (float)n;
}
static bool keyword_visit(const vr_json_document *d,vr_json_value v,size_t i,void *ctx){
    (void)i;knowledge_create *k=ctx;const char *s=NULL;size_t n=0;
    if(!vr_json_value_is_string(d,v,&s,&n))return false;
    if(n>100)k->keyword_too_long=true;
    return true;
}
static bool vector_visit(const vr_json_document *d,vr_json_value v,size_t i,void *ctx){
    knowledge_create *k=ctx;double n=0;
    if(!vr_json_value_number(d,v,&n))return false;
    if(i<VECTOR_MAX)k->vector[i]=to_f32(n);
    return true;
}
/* Conservative raw depth bound before yyjson, then typed carrier checks.
 * Raw Axum extractor status/line/body parity remains unqualified; never
 * turn malformed/duplicate known fields into a semantic 400. */
static bool frame_depth(const char *p,size_t n){
    unsigned depth=0;bool quoted=false,escape=false;
    for(size_t i=0;i<n;i++){
        char c=p[i];if(quoted){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quoted=false;continue;}
        if(c=='"')quoted=true;else if(c=='{'||c=='['){if(++depth>127)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !depth&&!quoted&&!escape;
}
static bool parse_create(vr_json_document *d,knowledge_create *k){
    static const char *const fields[]={"collection","scope","task_id","kind","source_ref","title","content","language","keywords","confidence","embedding","embedding_model"};
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);i++)if(vr_json_object_key_count(d,fields[i])>1)return false;
    if(!string_field(d,"collection","translation",false,&k->collection)||!string_field(d,"scope","global",false,&k->scope)||
       !string_field(d,"task_id",NULL,true,&k->task)||!string_field(d,"kind","passage",false,&k->kind)||
       !string_field(d,"source_ref",NULL,true,&k->source)||!string_field(d,"title","",false,&k->title)||
       !string_field(d,"content",NULL,false,&k->content)||!string_field(d,"language","en",false,&k->language)||
       !string_field(d,"embedding_model",NULL,true,&k->model))return false;
    if(k->task.p&&(k->task.n!=36||!uuid(k->task.p)))return false;
    vr_json_value root=vr_json_root_value(d),v=vr_json_object_get_value(d,root,"keywords");
    if(v){
        if(!vr_json_value_is_array(d,v))return false;
        k->keywords=v;k->keyword_count=vr_json_value_size(d,v);
        if(k->keyword_count>65536||!vr_json_array_visit(d,v,keyword_visit,k))return false;
    }
    k->confidence=1.0f;v=vr_json_object_get_value(d,root,"confidence");
    if(v&&!vr_json_value_is_null(d,v)){
        double n=0;if(!vr_json_value_number(d,v,&n))return false;k->confidence=to_f32(n);
    }
    v=vr_json_object_get_value(d,root,"embedding");
    if(v&&!vr_json_value_is_null(d,v)){
        if(!vr_json_value_is_array(d,v))return false;
        k->embedding_present=true;k->vector_count=vr_json_value_size(d,v);
        if(k->vector_count>65536||!vr_json_array_visit(d,v,vector_visit,k))return false;
    }
    return true;
}
static void invalid_create(vr_v2_rag_result *out,vr_error *error,const char *detail){
    out->state=VR_V2_RAG_INVALID;out->status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"%s",detail);
}
typedef enum {URL_HELD,URL_HTTPS,URL_NONHTTPS} url_state;
/* Curl URL parser is not Rust url::Url. Only qualify the ordinary
 * lowercase ASCII DNS-host subset. No credentials, escaped/IDNA/numeric
 * hosts, IPv6, noncanonical ports, or normalization-sensitive path forms.
 * Unsupported forms are held, not declared invalid; original URL bytes
 * remain unchanged and no transfer or resolver is called. */
static bool lower_alpha(char c){return c>='a'&&c<='z';}
static bool ascii_digit(char c){return c>='0'&&c<='9';}
static bool url_label(const char *p,size_t n){
    if(!n||n>63||p[0]=='-'||p[n-1]=='-'||(n>=4&&!memcmp(p,"xn--",4)))return false;
    for(size_t i=0;i<n;i++)if(!lower_alpha(p[i])&&!ascii_digit(p[i])&&p[i]!='-')return false;
    return true;
}
static bool unreserved(char c){
    return lower_alpha(c)||(c>='A'&&c<='Z')||ascii_digit(c)||c=='-'||c=='.'||c=='_'||c=='~';
}
static url_state source_url(text t){
    if(!t.p||!t.n||t.n>2048||memchr(t.p,0,t.n))return URL_HELD;
    bool https=t.n>=8&&!memcmp(t.p,"https://",8);
    bool http=t.n>=7&&!memcmp(t.p,"http://",7);
    if(!https&&!http)return URL_HELD;
    size_t begin=https?8:7,end=begin;
    while(end<t.n&&t.p[end]!=':'&&t.p[end]!='/'&&t.p[end]!='?'&&t.p[end]!='#')++end;
    size_t host_len=end-begin,label=begin;
    if(!host_len||host_len>253)return URL_HELD;
    for(size_t i=begin;i<end;i++)if(t.p[i]=='.'){
        if(!url_label(t.p+label,i-label))return URL_HELD;
        label=i+1;
    }
    /* Special-scheme WHATWG numeric-host parsing uses the final label;
     * require a conventional alphabetic TLD, not a numeric/hex candidate. */
    if(label==begin||end-label<2||!url_label(t.p+label,end-label))return URL_HELD;
    for(size_t i=label;i<end;i++)if(!lower_alpha(t.p[i]))return URL_HELD;
    size_t port_begin=0,port_len=0;
    if(end<t.n&&t.p[end]==':'){
        port_begin=++end;unsigned value=0;
        while(end<t.n&&ascii_digit(t.p[end])){
            if(end-port_begin>=5)return URL_HELD;
            value=value*10U+(unsigned)(t.p[end++]-'0');
        }
        port_len=end-port_begin;
        if(!port_len||!value||value>65535U||t.p[port_begin]=='0')return URL_HELD;
    }
    if(end<t.n&&t.p[end]!='/'&&t.p[end]!='?'&&t.p[end]!='#')return URL_HELD;
    /* Limit pathname to unreserved segments; reject dot-segment and
     * percent/backslash normalization. Query/fragment are also narrow. */
    size_t segment=end;bool path=true,fragment=false;
    for(size_t i=end;i<=t.n;++i){
        char c=i<t.n?t.p[i]:'\0';
        if(path&&(c=='/'||c=='?'||c=='#'||i==t.n)){
            size_t n=i-segment;
            if((n==1&&t.p[segment]=='.')||(n==2&&!memcmp(t.p+segment,"..",2)))return URL_HELD;
            segment=i+1;
        }
        if(i==t.n)break;
        if(c=='#'){
            if(fragment)return URL_HELD;
            fragment=true;path=false;continue;
        }
        if(c=='?'&&path){path=false;continue;}
        if(!unreserved(c)&&c!='/'&&(path||(c!='&'&&c!='='&&c!='?')))return URL_HELD;
    }
    CURLU *u=curl_url();char *scheme=NULL,*host=NULL,*port=NULL;url_state answer=URL_HELD;
    if(u&&!curl_url_set(u,CURLUPART_URL,t.p,0)&&!curl_url_get(u,CURLUPART_SCHEME,&scheme,0)&&
       !curl_url_get(u,CURLUPART_HOST,&host,0)&&host&&strlen(host)==host_len&&!memcmp(host,t.p+begin,host_len)&&scheme){
        CURLUcode port_result=curl_url_get(u,CURLUPART_PORT,&port,0);
        bool port_matches=port_len?(!port_result&&port&&strlen(port)==port_len&&!memcmp(port,t.p+port_begin,port_len)):
            port_result==CURLUE_NO_PORT;
        if(port_matches&&https&&!strcmp(scheme,"https"))answer=URL_HTTPS;
        else if(port_matches&&http&&!strcmp(scheme,"http"))answer=URL_NONHTTPS;
    }
    curl_free(scheme);curl_free(host);curl_free(port);if(u)curl_url_cleanup(u);return answer;
}
static bool no_nul(text t){return !t.p||!memchr(t.p,0,t.n);}
static bool validate_create(const knowledge_create *k,vr_v2_rag_result *out,vr_error *e){
    size_t start=0,trimmed=0;
#define INVALID(msg) do{invalid_create(out,e,msg);return false;}while(0)
    if(!vr_management_trim_unicode_space(k->content.p,k->content.n,&start,&trimmed))return false;
    if(!trimmed||k->content.n>20000)INVALID("knowledge content length must be 1..20000 bytes");
    if(!k->collection.n||k->collection.n>96)INVALID("knowledge collection name invalid");
    for(size_t i=0;i<k->collection.n;i++){
        unsigned char c=(unsigned char)k->collection.p[i];
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'||c=='_'))INVALID("knowledge collection name invalid");
    }
    bool task=equal_text(k->scope,"task");
    if((!task&&!equal_text(k->scope,"global"))||task!=(k->task.p!=NULL))INVALID("task knowledge requires a task owner");
    if(!equal_text(k->kind,"term")&&!equal_text(k->kind,"passage")&&!equal_text(k->kind,"research"))INVALID("knowledge kind invalid");
    if(k->title.n>500||k->language.n>16||k->keyword_count>30||k->keyword_too_long)INVALID("knowledge metadata exceeds limits");
    if(!isfinite(k->confidence)||k->confidence<0.0f||k->confidence>1.0f)INVALID("knowledge confidence outside 0..1");
    if(k->embedding_present){
        if(k->vector_count<16||k->vector_count>VECTOR_MAX)INVALID("embedding dimension or values invalid");
        bool nonzero=false;
        for(size_t i=0;i<k->vector_count;i++){
            if(!isfinite(k->vector[i])||fabsf(k->vector[i])>1000.0f)INVALID("embedding dimension or values invalid");
            if(fabsf(k->vector[i])>FLT_EPSILON)nonzero=true;
        }
        if(!nonzero)INVALID("embedding cannot be a zero vector");
        if(!k->model.p||!k->model.n)INVALID("embedded knowledge must identify its embedding model");
    }
    if(k->source.p){
        if(k->source.n>2048)INVALID("source reference too long");
        url_state url=source_url(k->source);
        if(url==URL_NONHTTPS)INVALID("knowledge source URL must use HTTPS");
        if(url!=URL_HTTPS)return false;
    }
#undef INVALID
    return no_nul(k->collection)&&no_nul(k->scope)&&no_nul(k->kind)&&no_nul(k->title)&&no_nul(k->content)&&
        no_nul(k->language)&&no_nul(k->source)&&no_nul(k->model);
}
static bool format_vector(const knowledge_create *k,char **embedding,char confidence[64]){
    locale_t numeric=newlocale(LC_NUMERIC_MASK,"C",(locale_t)0);if(!numeric)return false;
    locale_t previous=uselocale(numeric);if(!previous){freelocale(numeric);return false;}
    bool ok=false;char *buffer=NULL;
    int n=snprintf(confidence,64,"%.9g",(double)k->confidence);
    if(n<=0||n>=64)goto done;
    if(k->embedding_present){
        size_t cap=k->vector_count*32U+3U;buffer=malloc(cap);if(!buffer)goto done;
        size_t used=0;buffer[used++]='[';
        for(size_t i=0;i<k->vector_count;i++){
            if(i)buffer[used++]=',';
            n=snprintf(buffer+used,cap-used,"%.17g",(double)k->vector[i]);
            if(n<=0||(size_t)n>=cap-used)goto done;
            used+=(size_t)n;
        }
        buffer[used++]=']';buffer[used]=0;
    }
    ok=true;
done:
    /* Do not release a locale still installed on this thread on uncertain
     * restoration. No DB write may start unless restoration is confirmed. */
    if(!uselocale(previous)){free(buffer);return false;}
    freelocale(numeric);
    if(ok)*embedding=buffer;else free(buffer);
    return ok;
}
/* serde_json::Value widens f32->f64. PostgreSQL receives round-trip f64
 * decimal inputs, then JSONB builds each value as float8 in original order.
 * extra_float_digits>=1 required; exact Ryu decimal boundary proof held. */
#define NATIVE_VECTOR "(CASE WHEN $11::jsonb IS NULL THEN NULL ELSE (SELECT jsonb_agg((v #>> '{}')::float8 ORDER BY ordinal) FROM jsonb_array_elements($11::jsonb) WITH ORDINALITY a(v,ordinal)) END)"
static const char create_insert[]=
    "INSERT INTO translation_knowledge_items(id,created_by,item_type,native_collection,native_scope,native_task_id,"
    " native_kind,native_source_ref,title,content,native_language,native_keywords,native_embedding_json,embedding_model,confidence)"
    " VALUES($1::uuid,'rust-v2','document',$2,$3,$4::uuid,$5,$6,$7,$8,$9,$10::jsonb," NATIVE_VECTOR ",COALESCE($12::text,''),$13::real)";
static const char create_readback[]=
    "SELECT json_build_object('id',k.id,'collection',k.collection,'scope',k.scope,'task_id',k.task_id,'kind',k.kind,'source_ref',k.source_ref,"
    " 'title',k.title,'content',k.content,'language',k.language,'keywords',k.keywords,'embedding',k.embedding,'embedding_model',k.embedding_model,"
    " 'confidence',CASE WHEN k.confidence::text ~ '^-?[0-9]+$' THEN (k.confidence::text||'.0')::json ELSE k.confidence::text::json END,"
    " 'retain_until'," UTC("k.retain_until") ",'created_at'," UTC("k.created_at") ",'updated_at'," UTC("k.updated_at") ")::text"
    " FROM vr2_knowledge_items k JOIN translation_knowledge_items p ON p.id=k.id WHERE k.id=$1::uuid"
    " AND p.created_by='rust-v2' AND p.item_type='document' AND p.embedding IS NULL AND p.native_retain_until IS NULL"
    " AND k.collection=$2 AND k.scope=$3 AND k.task_id IS NOT DISTINCT FROM $4::uuid AND k.kind=$5"
    " AND k.source_ref IS NOT DISTINCT FROM $6::text AND k.title=$7 AND k.content=$8 AND k.language=$9"
    " AND k.keywords=$10::jsonb AND k.embedding IS NOT DISTINCT FROM " NATIVE_VECTOR
    " AND p.embedding_model=COALESCE($12::text,'') AND k.embedding_model IS NOT DISTINCT FROM NULLIF($12::text,'')"
    " AND k.confidence=$13::real AND k.retain_until IS NULL AND k.created_at IS NOT NULL AND k.updated_at IS NOT NULL"
    " AND NOT " DATE_INVALID("k.created_at") " AND NOT " DATE_INVALID("k.updated_at")
    " AND NOT " DATE_HELD("k.created_at") " AND NOT " DATE_HELD("k.updated_at")
    " AND current_setting('extra_float_digits')::int>=1";
static bool create_catalog(vr_v2_rag_catalog_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_v2_rag_result *out,vr_error *e){
    vr_json_document *doc=NULL;knowledge_create k={0};vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    char *keywords=NULL,*embedding=NULL,*body=NULL;size_t keywords_len=0,body_len=0;
    char confidence[64]={0};bool attempted=false,ok=false;
    if(!o->create_frame||!o->create_length||o->create_length>CREATE_CAP||fegetround()!=FE_TONEAREST||
       !frame_depth(o->create_frame,o->create_length)||!vr_json_parse(o->create_frame,o->create_length,CREATE_CAP,&doc,e)||
       !vr_json_root_is_object(doc)||!parse_create(doc,&k))goto done;
    if(!validate_create(&k,out,e)){ok=out->state==VR_V2_RAG_INVALID;goto done;}
    if(k.keywords){
        if(!vr_json_value_write(doc,k.keywords,CREATE_CAP,&keywords,&keywords_len,e))goto done;
        /* PostgreSQL JSONB rejects embedded NUL even in escaped keywords;
         * hold these rather than claiming exact extractor/DB errors. */
        for(size_t i=0;i<k.keyword_count;i++){
            const char *v=NULL;size_t n=0;
            if(!vr_json_value_is_string(doc,vr_json_array_get_value(doc,k.keywords,i),&v,&n)||memchr(v,0,n))goto done;
        }
    }else{keywords=malloc(3);if(!keywords)goto done;memcpy(keywords,"[]",3);keywords_len=2;}
    if(!format_vector(&k,&embedding,confidence)||!alive(cancelled)||!begin(db,&tx,false,e)||!fence(tx,o,db,e))goto done;
    if(k.task.p){
        /* Database::task decodes TaskInfo; no native-owner/status filter.
         * Stronger exact task lock protects the physical FK through insert. */
        if(!vr_db_transaction_query(tx,
            "SELECT source_type::text IS NOT NULL AND status::text IS NOT NULL AND priority IS NOT NULL"
            " AND created_at IS NOT NULL AND updated_at IS NOT NULL AND NOT " DATE_INVALID("created_at")
            " AND NOT " DATE_INVALID("updated_at") " AND NOT " DATE_HELD("created_at") " AND NOT " DATE_HELD("updated_at")
            " FROM tasks WHERE id=$1::uuid FOR KEY SHARE",1,(const char *const[]){k.task.p},&r,e)||
            vr_db_result_type(r)!=VR_DB_RESULT_ROWS||vr_db_result_columns(r)!=1||vr_db_result_rows(r)>1)goto done;
        if(!vr_db_result_rows(r)){
            if(!alive(cancelled)||!fence(tx,o,db,e)||!commit(o,&tx,e))goto done;
            if(!alive(cancelled)||!authority(o)||o->db!=db)goto done;
            out->state=VR_V2_RAG_NOT_FOUND;out->status=404;vr_error_set(e,VR_ERROR_NOT_FOUND,"task %s",k.task.p);ok=true;goto done;
        }
        const char *v=vr_db_result_value(r,0,0,NULL);if(!v||strcmp(v,"t"))goto done;
        vr_db_result_free(r);r=NULL;
    }
    if(!vr_db_transaction_query(tx,"SELECT gen_random_uuid()::text WHERE current_setting('extra_float_digits')::int>=1",0,NULL,&r,e)||!shape(r,1,1))goto done;
    const char *id=vr_db_result_value(r,0,0,NULL);
    if(!id||strlen(id)!=36||!uuid(id)||id[14]!='4'||!strchr("89ab",id[19]))goto done;
    memcpy(o->created_id,id,37);vr_db_result_free(r);r=NULL;
    const char *p[]={o->created_id,k.collection.p,k.scope.p,k.task.p,k.kind.p,k.source.p,k.title.p,k.content.p,k.language.p,keywords,embedding,k.model.p,confidence};
    if(!alive(cancelled)||!fence(tx,o,db,e))goto done;
    attempted=true;unsigned long affected=0;
    if(!vr_db_transaction_query(tx,create_insert,13,p,&r,e)||!vr_db_result_affected_rows(r,&affected)||affected!=1)goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,create_readback,13,p,&r,e)||!shape(r,1,1))goto done;
    const char *raw=vr_db_result_value(r,0,0,&body_len);
    if(!raw||!body_len||body_len>RESPONSE_CAP||memchr(raw,0,body_len))goto done;
    body=malloc(body_len+1);if(!body)goto done;memcpy(body,raw,body_len);body[body_len]=0;
    if(!alive(cancelled)||!fence(tx,o,db,e))goto done;
    if(!commit(o,&tx,e))goto done;
    atomic_store(&o->create_acknowledged,true);
    if(alive(cancelled)&&authority(o)&&o->db==db){
        out->state=VR_V2_RAG_CREATED;out->status=201;out->body=body;out->length=body_len;body=NULL;ok=true;
    }else{
        o->created_body=body;o->created_body_len=body_len;body=NULL;
        out->state=VR_V2_RAG_CREATE_ACK_HELD;
    }
done:
    vr_db_result_free(r);rollback(o,tx);
    if(!ok&&attempted&&!atomic_load(&o->create_acknowledged))out->state=VR_V2_RAG_CREATE_UNKNOWN;
    free(body);free(embedding);free(keywords);vr_json_document_free(doc);
    return ok;
}
/* B222 exact native candidate selection from the Rust compatibility view.
 * Fetch one additional row solely to detect ambiguous updated_at boundaries.
 * Neither a second corpus nor lexical/vector prefilter is allowed. */
static const char search_sql[]=
    "WITH candidates AS MATERIALIZED (SELECT * FROM vr2_knowledge_items WHERE collection=$1"
    " AND (scope='global' OR (scope='task' AND task_id=$2::uuid)) AND (retain_until IS NULL OR retain_until>now())"
    " ORDER BY updated_at DESC LIMIT 1501),"
    " selected AS MATERIALIZED (SELECT * FROM candidates ORDER BY updated_at DESC LIMIT 1500),"
    KNOWLEDGE_QUALIFIED
    " SELECT n::text,severity::text,CASE WHEN severity=0 AND bytes<=8388608"
    " AND (SELECT count(*)=count(DISTINCT updated_at) FROM candidates) THEN"
    " (SELECT COALESCE(json_agg(data ORDER BY updated_at DESC),'[]'::json)::text FROM projected) END FROM bounds";
typedef struct {
    text query,collection,task,model;
    vr_rag_rank_query rank;
    float vector[VECTOR_MAX];
    bool vector_invalid,vector_zero;
} knowledge_search;
typedef struct {
    text id,kind,title,source,content,scope;
    vr_rag_rank_row rank;
    double *embedding;
} search_row;
static bool request_scalar(const vr_json_document *d,vr_json_value v,float *out){
    double n=0;
    if(!vr_json_value_number(d,v,&n))return false;
    float f=to_f32(n);
    /* Hold raw-decimal extraction where binary32 can change even under
     * one adjacent binary64 rounding. Full serde raw number parity is
     * still unqualified at the ingress; do not claim it via this bound. */
    if(isfinite(f)&&(to_f32(nextafter(n,-INFINITY))!=f||to_f32(nextafter(n,INFINITY))!=f))return false;
    *out=f;return true;
}
static bool search_vector_visit(const vr_json_document *d,vr_json_value v,size_t i,void *ctx){
    knowledge_search *q=ctx;float f=0;
    if(!request_scalar(d,v,&f))return false;
    if(i<VECTOR_MAX)q->vector[i]=f;
    if(!isfinite(f)||fabsf(f)>1000.0f)q->vector_invalid=true;
    if(fabsf(f)>FLT_EPSILON)q->vector_zero=false;
    return true;
}
static bool parse_search(vr_json_document *d,knowledge_search *q){
    static const char *const fields[]={"query","collection","task_id","limit","embedding","embedding_model"};
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);++i)if(vr_json_object_key_count(d,fields[i])>1)return false;
    if(!string_field(d,"query",NULL,false,&q->query)||!string_field(d,"collection","translation",false,&q->collection)||
       !string_field(d,"task_id",NULL,true,&q->task)||!string_field(d,"embedding_model",NULL,true,&q->model))return false;
    if(q->task.p&&(q->task.n!=36||!uuid(q->task.p)))return false;
    vr_json_value root=vr_json_root_value(d),v=vr_json_object_get_value(d,root,"limit");
    if(v&&!vr_json_value_is_null(d,v)){
        uint64_t limit=0;if(!vr_json_value_u64(d,v,&limit)||limit>SIZE_MAX)return false;
        q->rank.has_limit=true;q->rank.limit=(size_t)limit;
    }
    q->rank.model=(vr_rag_rank_model){q->model.p,q->model.n};
    v=vr_json_object_get_value(d,root,"embedding");
    if(v&&!vr_json_value_is_null(d,v)){
        if(!vr_json_value_is_array(d,v))return false;
        q->rank.has_vector=true;q->rank.vector=q->vector;q->rank.count=vr_json_value_size(d,v);q->vector_zero=true;
        if(q->rank.count>65536||!vr_json_array_visit(d,v,search_vector_visit,q))return false;
    }
    return true;
}
static bool row_string(const vr_json_document *d,vr_json_value row,const char *key,bool optional,text *t){
    vr_json_value v=vr_json_object_get_value(d,row,key);
    return v&&((optional&&vr_json_value_is_null(d,v))||vr_json_value_is_string(d,v,&t->p,&t->n));
}
typedef struct {vr_rag_score_span *spans;} search_keyword_ctx;
static bool search_keyword_visit(const vr_json_document *d,vr_json_value v,size_t i,void *ctx){
    search_keyword_ctx *k=ctx;const char *s=NULL;size_t n=0;
    if(vr_json_value_is_string(d,v,&s,&n))k->spans[i]=(vr_rag_score_span){s,n};
    return true; /* Rust ignores any non-string keyword Value. */
}
typedef struct {double *data;bool valid;} stored_vector_ctx;
static bool stored_vector_visit(const vr_json_document *d,vr_json_value v,size_t i,void *ctx){
    stored_vector_ctx *s=ctx;double n=0;
    if(!vr_json_value_number(d,v,&n)||!isfinite(n)||fabs(n)>1000.0){s->valid=false;return true;}
    /* Narrow matching-vector qualification: native f32->f64 values only.
     * A historical f64 decimal can round differently at the Rust cast
     * boundary; never silently turn that uncertainty into lexical fallback. */
    if((double)to_f32(n)!=n)return false;
    s->data[i]=n;return true;
}
static bool decode_search_row(const vr_json_document *d,vr_json_value v,const knowledge_search *q,search_row *row){
    text model={0};double confidence=0;bool ok=false;
    vr_rag_score_span *keywords=NULL;char *document=NULL;
    if(!vr_json_value_is_object(d,v)||!row_string(d,v,"id",false,&row->id)||row->id.n!=36||!uuid(row->id.p)||
       !row_string(d,v,"kind",false,&row->kind)||!row_string(d,v,"title",false,&row->title)||
       !row_string(d,v,"source_ref",true,&row->source)||!row_string(d,v,"content",false,&row->content)||
       !row_string(d,v,"scope",false,&row->scope)||!row_string(d,v,"embedding_model",true,&model)||
       !vr_json_value_number(d,vr_json_object_get_value(d,v,"confidence"),&confidence)||!isfinite(confidence)||
       confidence<0.0||confidence>1.0||model.n>VR_RAG_RANK_MAX_MODEL_BYTES)goto done;
    row->rank.confidence=to_f32(confidence);row->rank.term=equal_text(row->kind,"term");
    row->rank.model=(vr_rag_rank_model){model.p,model.n};
    if(row->title.n>=VR_RAG_SCORE_MAX_INPUT||row->content.n>VR_RAG_SCORE_MAX_INPUT-row->title.n-1)goto done;
    size_t length=row->title.n+1+row->content.n;document=malloc(length+1);if(!document)goto done;
    memcpy(document,row->title.p,row->title.n);document[row->title.n]='\n';
    memcpy(document+row->title.n+1,row->content.p,row->content.n);document[length]=0;
    vr_json_value values=vr_json_object_get_value(d,v,"keywords");size_t count=0;
    if(!values)goto done;
    if(vr_json_value_is_array(d,values)){
        count=vr_json_value_size(d,values);if(count>VR_RAG_SCORE_MAX_KEYWORDS)goto done;
        if(count){keywords=calloc(count,sizeof(*keywords));if(!keywords)goto done;}
        search_keyword_ctx ctx={keywords};if(!vr_json_array_visit(d,values,search_keyword_visit,&ctx))goto done;
    }
    vr_rag_lexical_score_result lexical={0};
    if(!vr_rag_lexical_score((vr_rag_score_span){q->query.p,q->query.n},
        (vr_rag_score_span){document,length},keywords,count,&lexical))goto done;
    row->rank.lexical=lexical.score;
    values=vr_json_object_get_value(d,v,"embedding");if(!values)goto done;
    if(q->rank.has_vector&&vr_json_value_is_array(d,values)){
        count=vr_json_value_size(d,values);
        if(count>=16&&count<=VECTOR_MAX){
            row->embedding=calloc(count,sizeof(*row->embedding));if(!row->embedding)goto done;
            stored_vector_ctx ctx={row->embedding,true};
            if(!vr_json_array_visit(d,values,stored_vector_visit,&ctx))goto done;
            if(ctx.valid){row->rank.vector=row->embedding;row->rank.count=count;}
        }
    }
    ok=true;
done:
    free(document);free(keywords);return ok;
}
static bool hit_string(yyjson_mut_doc *doc,yyjson_mut_val *hit,const char *field,text value){
    return value.p?yyjson_mut_obj_add_strncpy(doc,hit,field,value.p,value.n):yyjson_mut_obj_add_null(doc,hit,field);
}
static bool search_body(const search_row *rows,const vr_rag_rank_result *rank,char **body,size_t *length){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);bool ok=false;
    yyjson_mut_val *array=doc?yyjson_mut_arr(doc):NULL;if(!array)goto done;
    yyjson_mut_doc_set_root(doc,array);
    for(size_t i=0;i<rank->count;i++){
        const search_row *row=&rows[rank->items[i].index];yyjson_mut_val *hit=yyjson_mut_obj(doc);
        if(!hit||!hit_string(doc,hit,"id",row->id)||!hit_string(doc,hit,"kind",row->kind)||
           !hit_string(doc,hit,"title",row->title)||!hit_string(doc,hit,"source_ref",row->source)||
           !hit_string(doc,hit,"content",row->content)||!yyjson_mut_obj_add_real(doc,hit,"score",rank->items[i].score)||
           !hit_string(doc,hit,"scope",row->scope)||!yyjson_mut_arr_append(array,hit))goto done;
    }
    /* Exact SearchHit field order and numeric score shape. Last-bit
     * libm/ICU version and serde_json Ryu vs yyjson wire parity remain
     * unqualified pending centralized isolated differential evidence. */
    *body=yyjson_mut_write(doc,0,length);ok=*body&&*length&&*length<=RESPONSE_CAP;
done:
    yyjson_mut_doc_free(doc);return ok;
}
static bool search_catalog(vr_v2_rag_catalog_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_v2_rag_result *out,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_json_document *req=NULL,*data=NULL;
    knowledge_search q={0};search_row *rows=NULL;vr_rag_rank_row *rank_rows=NULL;size_t count=0,length=0;char *body=NULL;bool ok=false;
    if(fegetround()!=FE_TONEAREST||!frame_depth(o->search_frame,o->search_length)||
       !vr_json_parse(o->search_frame,o->search_length,CREATE_CAP,&req,e)||!vr_json_root_is_object(req)||!parse_search(req,&q))goto done;
    size_t start=0,trimmed=0;
    if(!vr_management_trim_unicode_space(q.query.p,q.query.n,&start,&trimmed))goto done;
    if(!trimmed||q.query.n>6000||!q.collection.n||q.collection.n>96){
        invalid_create(out,e,"RAG query length/collection invalid");ok=true;goto done;
    }
    if(q.rank.has_vector){
        if(q.rank.count<16||q.rank.count>VECTOR_MAX||q.vector_invalid){
            invalid_create(out,e,"embedding dimension or values invalid");ok=true;goto done;
        }
        if(q.vector_zero){invalid_create(out,e,"embedding cannot be a zero vector");ok=true;goto done;}
    }
    if(!no_nul(q.collection)||q.model.n>VR_RAG_RANK_MAX_MODEL_BYTES||!alive(cancelled)||
       !begin(db,&tx,true,e)||!fence(tx,o,db,e))goto done;
    if(!vr_db_transaction_query(tx,search_sql,2,(const char *const[]){q.collection.p,q.task.p},&r,e)||!shape(r,1,3))goto done;
    const char *n=vr_db_result_value(r,0,0,NULL),*severity=vr_db_result_value(r,0,1,NULL);
    size_t bytes=0;const char *raw=vr_db_result_value(r,0,2,&bytes);
    if(!n||!severity||strcmp(severity,"0")||!raw||!bytes||bytes>RESPONSE_CAP||!frame_depth(raw,bytes)||
       !vr_json_parse(raw,bytes,RESPONSE_CAP,&data,e))goto done;
    vr_json_value root=vr_json_root_value(data);if(!vr_json_value_is_array(data,root))goto done;
    count=vr_json_value_size(data,root);if(count>VR_RAG_RANK_MAX_ROWS)goto done;
    char count_text[16];int written=snprintf(count_text,sizeof(count_text),"%zu",count);
    if(written<=0||(size_t)written>=sizeof(count_text)||strcmp(n,count_text))goto done;
    if(count){rows=calloc(count,sizeof(*rows));rank_rows=calloc(count,sizeof(*rank_rows));if(!rows||!rank_rows)goto done;}
    for(size_t i=0;i<count;i++){
        if(!alive(cancelled)||!decode_search_row(data,vr_json_array_get_value(data,root,i),&q,&rows[i]))goto done;
        rank_rows[i]=rows[i].rank;
    }
    vr_rag_rank_result rank={0};
    if(vr_rag_synthetic_rank(&q.rank,rank_rows,count,&rank)!=VR_RAG_RANK_OK||!search_body(rows,&rank,&body,&length)||
       !alive(cancelled)||!fence(tx,o,db,e)||!commit(o,&tx,e))goto done;
    if(alive(cancelled)&&authority(o)&&o->db==db){
        out->state=VR_V2_RAG_READ;out->status=200;out->body=body;out->length=length;body=NULL;ok=true;
    }
done:
    if(rows)for(size_t i=0;i<count;i++)free(rows[i].embedding);
    free(rows);free(rank_rows);free(body);vr_json_document_free(data);vr_json_document_free(req);
    vr_db_result_free(r);rollback(o,tx);return ok;
}
bool vr_v2_rag_catalog_run(vr_v2_rag_catalog_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_v2_rag_result *result,vr_error *error){
    if(!authority(o)){vr_error_set(error,VR_ERROR_UNAVAILABLE,"native RAG owner not qualified");return false;}
    if(!o||!db||db!=o->db||!empty(result)||!error||!alive(cancelled)||!valid_operation(o->operation)||
       atomic_load(&o->tainted)||atomic_load(&o->delete_acknowledged)||atomic_load(&o->create_acknowledged)||!private_name(o->database)||!private_name(o->role)||
       !digits(o->system_id,sizeof(o->system_id))||!lower_hex(o->marker)||
       (o->operation==RAG_LIST?
        ((o->has_collection&&(o->collection_len>4096||o->collection[o->collection_len]!=0||
            memchr(o->collection,0,o->collection_len)))||(o->has_task&&!uuid(o->task))):
        (o->operation==RAG_CREATE?(!o->create_frame||!o->create_length||o->create_length>CREATE_CAP):
         o->operation==RAG_SEARCH?(!o->search_frame||!o->search_length||o->search_length>CREATE_CAP):!uuid(o->id)))){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid native RAG request owner");return false;
    }
    bool unused=false;
    if(!atomic_compare_exchange_strong(&o->consumed,&unused,true)){
        vr_error_set(error,VR_ERROR_CONFLICT,"native RAG request owner already consumed");return false;
    }
    bool ok=o->operation==RAG_DELETE?delete_catalog(o,db,cancelled,result,error):
        o->operation==RAG_CREATE?create_catalog(o,db,cancelled,result,error):
        o->operation==RAG_SEARCH?search_catalog(o,db,cancelled,result,error):read_catalog(o,db,cancelled,result,error);
    if(!ok&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_UNAVAILABLE,"native RAG catalog held");
    return ok;
}
