#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_diagnostic_route.h"
#include "videoroll/config.h"
#include <stdlib.h>
/* No private registered provider or process owner. Hard false even if
 * all experimental flags manually defined; before input/DB/secret/IO. */
static bool route_authority(void){return false;}
#if defined(VR_WITH_UNQUALIFIED_DIAGNOSTIC_ROUTE) && VR_WITH_UNQUALIFIED_DIAGNOSTIC_ROUTE == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
#include "videoroll/subtitle_diagnostic_execution.h"
#include "videoroll/subtitle_asr_execution.h"
#include "videoroll/subtitle_asr_settings.h"
#include "videoroll/local_native_binding.h"
#include "videoroll/management.h"
#include "videoroll/crypto.h"
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <math.h>
#include <time.h>
#include <yyjson.h>
#define DOC_CAP 65536U
#define KEY_CAP 16384U
static unsigned char owner_marker;
struct vr_diagnostic_route_owner {
    const unsigned char *marker;
    vr_diagnostic_route_kind kind;
    vr_db_pool *db;pthread_mutex_t *lane;
    const char *mode,*provider_id,*model,*base_url,*api_type,*account,*model_dir,*device;
    bool immutable_config_epoch,credential_scope,local_process_scope;
};
typedef struct {yyjson_doc *doc;char *data;size_t cap;} owned_json;
typedef struct {vr_db_transaction *tx;pthread_mutex_t *lane;bool locked,uncertain;} snapshot;
static bool live(int64_t deadline,const atomic_bool *cancel){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return false;
    int64_t n=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    return n>=0&&n<deadline&&(!cancel||!atomic_load(cancel));
}
/* Existing execution cores bound their own requests, not worker's
 * absolute deadline. Require conservative remaining envelope before
 * starting any transport/process. Blocking syscall/DB interrupt held. */
static bool remaining(int64_t deadline,const atomic_bool *cancel,uint64_t minimum_ms){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return false;
    int64_t now=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    return now>=0&&deadline>now&&(uint64_t)(deadline-now)>=minimum_ms&&(!cancel||!atomic_load(cancel));
}
static void clear_json(owned_json *j){
    yyjson_doc_free(j->doc);if(j->data){vr_crypto_clear(j->data,j->cap);free(j->data);}
    *j=(owned_json){0};
}
static yyjson_val *root(owned_json *j){return j->doc?yyjson_doc_get_root(j->doc):NULL;}
static bool parse_owned(const char *raw,size_t n,size_t max,owned_json *j){
    if(j->doc||j->data||!raw||n>max||memchr(raw,0,n))return false;
    j->cap=n+YYJSON_PADDING_SIZE;j->data=calloc(1U,j->cap);if(!j->data)return false;
    memcpy(j->data,raw,n);j->doc=yyjson_read_opts(j->data,n,YYJSON_READ_INSITU,NULL,NULL);
    if(!j->doc){clear_json(j);return false;}return true;
}
static bool begin(snapshot *s,vr_db_pool *db,pthread_mutex_t *lane,int64_t deadline,const atomic_bool *cancel){
    if(!db||!lane)return false;
    s->lane=lane;struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return false;
    int64_t now=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    int64_t lock_end=deadline<now+3000?deadline:now+3000;
    while(live(lock_end,cancel)){
        int rc=pthread_mutex_trylock(lane);
        if(!rc){s->locked=true;break;}
        if(rc!=EBUSY)return false;
        struct timespec sleep={.tv_nsec=20000000L};(void)nanosleep(&sleep,NULL);
    }
    if(!s->locked||!live(deadline,cancel))return false;
    vr_error e={0};vr_db_result *r=NULL;
    bool ok=vr_db_transaction_begin(db,&s->tx,&e)&&
        vr_db_transaction_query(s->tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY",0,NULL,&r,&e);
    vr_db_result_free(r);r=NULL;
    if(ok)ok=vr_db_transaction_query(s->tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&r,&e);
    vr_db_result_free(r);return ok;
}
static bool end(snapshot *s){
    if(s->tx){vr_db_transaction_rollback(s->tx);s->tx=NULL;}
    if(s->locked){
        s->locked=false;if(pthread_mutex_unlock(s->lane)!=0)s->uncertain=true;
    }
    return !s->uncertain;
}
static bool projection(snapshot *s,const char *sql,size_t params,const char *const *values,
    int64_t deadline,const atomic_bool *cancel,owned_json *out){
    if(!s->tx||!live(deadline,cancel))return false;
    vr_db_result *r=NULL;vr_error e={0};bool ok=false;
    if(vr_db_transaction_query(s->tx,sql,params,values,&r,&e)&&live(deadline,cancel)&&
       vr_db_result_rows(r)==1U&&vr_db_result_columns(r)==1U&&!vr_db_result_is_null(r,0,0)){
        size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);
        ok=parse_owned(v,n,DOC_CAP,out);
    }
    vr_db_result_free(r);return ok;
}
/* Existing stored Value qualification envelope; SQL returns selected scalar
 * objects only, not raw settings/catalog. NULL/oversized -> hold. */
#define QUAL \
    " WHEN octet_length(v::text)>4194304 THEN NULL" \
    " WHEN jsonb_path_exists(v,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')" \
    " OR jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ >= 1e309 || @ <= -1e309))') THEN NULL" \
    " WHEN jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN NULL"
#define STORE(k) "WITH raw AS MATERIALIZED (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='" k "'),'null'::jsonb) AS v)"
/* The only nested objects/arrays exported are the explicitly constructed
 * selected containers; any object/array in a selected scalar field holds
 * in SQL before libpq receives it. */
#define NESTED(v) "jsonb_path_exists(" v ",'strict $.* ? (@.type() == \"array\" || @.type() == \"object\")')"
#define SELECT_OBJ(fields,guard) ", projected AS (SELECT CASE" QUAL " ELSE jsonb_build_object(" fields ") END AS p FROM raw)" \
    " SELECT CASE WHEN octet_length(p::text)<=65536 AND NOT (" guard ") THEN p::text ELSE NULL END FROM projected"
#define SECTION_GUARD(key) NESTED("(p-'" key "')") " OR " NESTED("(p->'" key "')")
static const char trans_query[]=STORE("subtitle.translate") SELECT_OBJ(
    "'default_provider',v->'default_provider','index_max_tokens',v->'index_max_tokens',"
    "'index_temperature',v->'index_temperature','index_timeout_seconds',v->'index_timeout_seconds'",NESTED("p"));
static const char profile_query[]=STORE("subtitle.auto_profile") SELECT_OBJ(
    "'translate_provider',v->'translate_provider','translate_model_provider_id',v->'translate_model_provider_id',"
    "'translate_model_id',v->'translate_model_id'",NESTED("p"));
/* First matching provider/model exactly as resolver, bounded full catalog.
 * No unselected row, URL or key leaves DB; compare base/model/API before
 * separate same-snapshot selected cipher projection. */
#define SELECTED_CTE STORE("subtitle.model_providers") \
    ", qualified AS MATERIALIZED (SELECT CASE" QUAL " ELSE v END AS v FROM raw)" \
    ", rows AS MATERIALIZED (SELECT CASE WHEN jsonb_typeof(v->'providers')='array' THEN" \
    " CASE WHEN jsonb_array_length(v->'providers')<=200 THEN v->'providers' ELSE '[]'::jsonb END ELSE '[]'::jsonb END AS a FROM qualified)" \
    ", provider AS MATERIALIZED (SELECT e AS p FROM rows CROSS JOIN LATERAL jsonb_array_elements(a) WITH ORDINALITY AS x(e,ord)" \
    " WHERE jsonb_typeof(e->'id')='string' AND e->>'id'=$1 ORDER BY ord LIMIT 1)" \
    ", selected AS MATERIALIZED (SELECT p,e AS m FROM provider CROSS JOIN LATERAL jsonb_array_elements(" \
    "CASE WHEN jsonb_typeof(p->'models')='array' THEN p->'models' ELSE '[]'::jsonb END) WITH ORDINALITY AS x(e,ord)" \
    " WHERE jsonb_typeof(e->'id')='string' AND e->>'id'=$2 ORDER BY ord LIMIT 1)"
static const char provider_meta_query[]=SELECTED_CTE
    ", projected AS (SELECT jsonb_build_object('base_url',p->'base_url','api_type',p->'api_type') AS q FROM selected)"
    " SELECT CASE WHEN octet_length(q::text)<=8192 AND NOT " NESTED("q") " THEN q::text ELSE NULL END FROM projected";
static const char provider_key_query[]=SELECTED_CTE
    ", projected AS (SELECT jsonb_build_object('providers',jsonb_build_array(jsonb_build_object("
    "'id',p->'id','base_url',p->'base_url','api_type',p->'api_type','api_key_enc',p->'api_key_enc',"
    "'timeout_seconds',p->'timeout_seconds','max_retries',p->'max_retries','models',jsonb_build_array(jsonb_build_object("
    "'id',m->'id','context_window',m->'context_window','max_output_tokens',m->'max_output_tokens',"
    "'temperature',m->'temperature','enable_thinking',m->'enable_thinking','fast_mode',m->'fast_mode',"
    "'agent_stream',m->'agent_stream','openai_reasoning_effort',m->'openai_reasoning_effort'))))) AS q FROM selected)"
    " SELECT CASE WHEN octet_length(q::text)<=65536 AND NOT ("
    NESTED("((q->'providers'->0)-'models')") " OR " NESTED("(q->'providers'->0->'models'->0)")
    ") THEN q::text ELSE NULL END FROM projected";
#define EMBED_FIELDS "'rag_embedding_provider',v->'rag_embedding_provider','rag_embedding_model',v->'rag_embedding_model'," \
    "'rag_embedding_model_dir',v->'rag_embedding_model_dir','rag_embedding_device',v->'rag_embedding_device'," \
    "'rag_embedding_dimensions',v->'rag_embedding_dimensions','rag_embedding_timeout_seconds',v->'rag_embedding_timeout_seconds',"
#define EMBED_NEST "'base_url',v->'rag_embedding_openai'->'base_url','timeout_seconds',v->'rag_embedding_openai'->'timeout_seconds'"
static const char embed_meta_query[]=STORE("subtitle.translate") SELECT_OBJ(
    EMBED_FIELDS "'rag_embedding_openai',jsonb_build_object(" EMBED_NEST ")",SECTION_GUARD("rag_embedding_openai"));
static const char embed_key_query[]=STORE("subtitle.translate") SELECT_OBJ(
    EMBED_FIELDS "'rag_embedding_openai',jsonb_build_object(" EMBED_NEST ",'api_key_enc',v->'rag_embedding_openai'->'api_key_enc')",SECTION_GUARD("rag_embedding_openai"));
static const char external_meta_query[]=STORE("subtitle.asr") SELECT_OBJ(
    "'external_whisper',jsonb_build_object('base_url',v->'external_whisper'->'base_url',"
    "'batch_size',v->'external_whisper'->'batch_size','vad_enabled',v->'external_whisper'->'vad_enabled',"
    "'vad_threshold',v->'external_whisper'->'vad_threshold','min_silence_ms',v->'external_whisper'->'min_silence_ms',"
    "'speech_pad_ms',v->'external_whisper'->'speech_pad_ms','condition_on_previous_text',v->'external_whisper'->'condition_on_previous_text')",SECTION_GUARD("external_whisper"));
static const char external_key_query[]=STORE("subtitle.asr") SELECT_OBJ(
    "'external_whisper',jsonb_build_object('api_key_enc',v->'external_whisper'->'api_key_enc')",SECTION_GUARD("external_whisper"));
static const char groq_key_query[]=STORE("subtitle.asr") SELECT_OBJ(
    "'groq_whisper',jsonb_build_object('api_key_enc',v->'groq_whisper'->'api_key_enc')",SECTION_GUARD("groq_whisper"));
static const char cf_key_query[]=STORE("subtitle.asr") SELECT_OBJ(
    "'cloudflare_workers_ai',jsonb_build_object('api_key_enc',v->'cloudflare_workers_ai'->'api_key_enc')",SECTION_GUARD("cloudflare_workers_ai"));
#undef EMBED_FIELDS
#undef EMBED_NEST
#undef SELECTED_CTE
#undef SECTION_GUARD
#undef SELECT_OBJ
#undef NESTED
#undef STORE
#undef QUAL
static yyjson_val *last(yyjson_val *o,const char *k){
    yyjson_val *key,*v,*found=NULL;size_t i,n,len=strlen(k);
    if(yyjson_is_obj(o))yyjson_obj_foreach(o,i,n,key,v)if(yyjson_get_len(key)==len&&!memcmp(yyjson_get_str(key),k,len))found=v;
    return found;
}
static const char *str(yyjson_val *o,const char *key,const char *fallback,bool empty_default){
    yyjson_val *v=last(o,key);const char *p=yyjson_get_str(v);
    if(!p||(empty_default&&!yyjson_get_len(v)))return fallback;
    return strlen(p)==yyjson_get_len(v)?p:NULL;
}
static bool same(const char *a,const char *b){return a&&b&&!strcmp(a,b);}
static bool trimmed_same(const char *value,const char *expected,bool lower){
    if(!value||!expected)return false;
    size_t off=0,n=0;
    if(!vr_management_trim_unicode_space(value,strlen(value),&off,&n)||n!=strlen(expected))return false;
    return lower?!strncasecmp(value+off,expected,n):!memcmp(value+off,expected,n);
}
static bool public_https(const char *s){
    if(!s||strnlen(s,2049U)>2048U||strncmp(s,"https://",8U))return false;
    const unsigned char *p=(const unsigned char*)s;
    for(;*p;++p)if(*p<=32U||*p>=127U||*p=='\\'||*p=='?'||*p=='#'||*p=='@')return false;
    const char *host=s+8U;size_t n=strcspn(host,"/");
    if(!n||!memchr(host,'.',n)||host[n-1U]=='.')return false;
    bool alpha=false;
    /* Conservative DNS authority/default TLS port, no percent aliases
     * or alternate numeric/userinfo/port spelling. Actual public DNS/
     * socket proof is still B85/B92 transport responsibility. */
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)host[i];bool letter=(c>='a'&&c<='z')||(c>='A'&&c<='Z');
        if(letter)alpha=true;
        if(!letter&&!(c>='0'&&c<='9')&&c!='-'&&c!='.')return false;
    }
    return alpha;
}
static bool owner_ok(const vr_diagnostic_route_owner *o,vr_diagnostic_route_kind k,vr_db_pool *db,pthread_mutex_t *lane){
    return o&&o->marker==&owner_marker&&o->kind==k&&o->db==db&&o->lane==lane&&o->immutable_config_epoch&&
        o->mode&&*o->mode&&o->model&&*o->model;
}
static void set_status(vr_diagnostic_route_result *r,unsigned status){r->status=status;}
static bool no_cipher(yyjson_val *v){
    return !yyjson_is_str(v)||!yyjson_get_len(v);
}
/* Only selected scoped environment fallback; never inspect an unrelated
 * env or return key. Hold invalid/oversized rather than strip/change. */
static bool env_fallback(yyjson_val *encoded,const char *name,const vr_diagnostic_route_owner *o,char **key,size_t *n){
    if(!o->credential_scope)return false;
    if(!no_cipher(encoded))return true;
    const char *raw=getenv(name);if(!raw||!*raw)return true;
    size_t len=strnlen(raw,KEY_CAP+1U);if(len>KEY_CAP)return false;
    for(size_t i=0;i<len;++i){unsigned char c=(unsigned char)raw[i];if(c<0x20U||c>=0x7fU)return false;}
    *key=strndup(raw,len);if(!*key)return false;*n=len;return true;
}
static void clear_key(char *key,size_t n){if(key){vr_crypto_clear(key,n);free(key);}}
static unsigned err_status(const vr_error *e){
    if(e->code==VR_ERROR_INVALID_ARGUMENT)return 400;
    if(e->code==VR_ERROR_NOT_FOUND)return 404;
    if(e->code==VR_ERROR_OUT_OF_MEMORY||e->code==VR_ERROR_INTERNAL)return 500;
    return 503;
}
static bool dto(yyjson_mut_doc *d,vr_diagnostic_route_result *r){
    if(!d)return false;
    size_t n=0;char *out=yyjson_mut_write(d,0,&n);
    if(!out||n>DOC_CAP){free(out);return false;}
    r->body=out;r->status=200;return true;
}
static void translate_route(vr_db_pool *db,pthread_mutex_t *lane,const vr_diagnostic_route_owner *o,
    const char *body,size_t len,int64_t deadline,const atomic_bool *cancel,vr_diagnostic_route_result *r){
    vr_translate_test_input in={0};vr_error e={0};int rc=vr_translate_test_parse(body,len,&in,&e);
    if(rc!=200){r->status=(unsigned)rc;r->plain=rc==422||(rc==400&&
        strcmp(e.message,"text is required")&&strcmp(e.message,"text too long (max 2000 chars)")&&
        strcmp(e.message,"invalid translation test language or style"));
        vr_translate_test_input_clear(&in);return;}
    snapshot s={0};owned_json settings={0},profile={0},meta={0},catalog={0};
    char *provider=NULL,*model=NULL;yyjson_mut_doc *response=NULL;bool ready=false;
    if(!begin(&s,db,lane,deadline,cancel)||
       !projection(&s,trans_query,0,NULL,deadline,cancel,&settings)||
       !projection(&s,profile_query,0,NULL,deadline,cancel,&profile))goto release;
    const char *mode=str(root(&profile),"translate_provider","",false);
    if(!mode)goto release;
    if(!*mode)mode=str(root(&settings),"default_provider","openai",false);
    if(!same(mode,o->mode))goto release;
    if(same(mode,"index_translate")){
        if(!same(o->model,"Index-Translate-35B-A3B")||
           !same(o->base_url,"https://index-translate.bilibili.com/v1/chat/completions")||
           getenv("VIDEOROLL_V2_INDEX_ENDPOINT"))goto release; /* no override or local fallback */
        ready=true;goto release;
    }
    if(!same(mode,"openai")||!o->credential_scope||
       !vr_model_provider_select(root(&profile),"","",&provider,&model,&e)){
        if(e.code==VR_ERROR_INVALID_ARGUMENT)r->status=400;goto release;
    }
    if(!same(provider,o->provider_id)||!same(model,o->model))goto release;
    const char *args[]={provider,model};
    if(!projection(&s,provider_meta_query,2,args,deadline,cancel,&meta)||
       !same(str(root(&meta),"base_url",NULL,false),o->base_url)||!public_https(o->base_url)||
       !same(str(root(&meta),"api_type","openai",false),o->api_type))goto release;
    if(!projection(&s,provider_key_query,2,args,deadline,cancel,&catalog))goto release;
    ready=true;
release:
    if(!end(&s)){r->ownership_uncertain=true;ready=false;}
    if(ready&&remaining(deadline,cancel,305000U)){
        bool ok=vr_translate_test_execute_snapshot(db,lane,&in,root(&settings),root(&profile),
            root(&catalog),o->base_url,cancel,&response,&e);
        if(!ok)r->status=err_status(&e);else if(!dto(response,r))r->status=500;
    }
    yyjson_mut_doc_free(response);free(provider);free(model);clear_json(&settings);clear_json(&profile);
    clear_json(&meta);clear_json(&catalog);vr_translate_test_input_clear(&in);
}
static uint64_t embedding_budget(yyjson_val *raw,const vr_embedding_test_input *in,bool local){
    yyjson_val *v=last(last(raw,"rag_embedding_openai"),"timeout_seconds");
    double seconds=60.;
    if(yyjson_is_num(v))seconds=yyjson_get_num(v);
    else if(!v||yyjson_is_null(v)||(yyjson_is_str(v)&&!yyjson_get_len(v))){
        yyjson_val *top=last(raw,"rag_embedding_timeout_seconds");
        if(yyjson_is_num(top)&&yyjson_get_num(top)!=0.)seconds=yyjson_get_num(top);
    }
    if(!isfinite(seconds))return UINT64_MAX;
    seconds=seconds<5.?5.:seconds>600.?600.:seconds;
    if(in->has_timeout){
        if(!isfinite(in->timeout_seconds)||in->timeout_seconds<1.||in->timeout_seconds>600.)return UINT64_MAX;
        seconds=in->timeout_seconds;
    }
    uint64_t one=(uint64_t)ceil(seconds*1000.);
    return (local?one:one*3U)+5000U;
}
static bool embedding_selected(vr_db_pool *db,pthread_mutex_t *lane,const vr_diagnostic_route_owner *o,
    int64_t deadline,const atomic_bool *cancel,owned_json *meta,owned_json *secret,bool *local,bool *uncertain){
    snapshot s={0};bool ready=false;
    if(!begin(&s,db,lane,deadline,cancel)||!projection(&s,embed_meta_query,0,NULL,deadline,cancel,meta))goto release;
    yyjson_val *m=root(meta),*openai=last(m,"rag_embedding_openai");
    if(!trimmed_same(str(m,"rag_embedding_provider","openai",true),o->mode,true)||
       !trimmed_same(str(m,"rag_embedding_model","text-embedding-3-small",true),o->model,false))goto release;
    *local=same(o->mode,"local");
    if(*local){
        if(!o->local_process_scope||!same(str(m,"rag_embedding_model_dir",vr_config_embedding_model_root(),true),o->model_dir)||
           !same(str(m,"rag_embedding_device","openvino:CPU",true),o->device)||!vr_local_native_binding_ready())goto release;
        ready=true;goto release;
    }
    if(!same(o->mode,"openai")||!o->credential_scope||!public_https(o->base_url))goto release;
    const char *base=str(openai,"base_url","https://api.openai.com/v1",true);size_t off=0,n=0;
    if(!base||!vr_management_trim_unicode_space(base,strlen(base),&off,&n))goto release;
    if(!n)base="https://api.openai.com/v1";
    if(!trimmed_same(base,o->base_url,false)||!projection(&s,embed_key_query,0,NULL,deadline,cancel,secret))goto release;
    ready=true;
release:
    if(!end(&s)){*uncertain=true;ready=false;}
    return ready&&live(deadline,cancel);
}
static void embedding_route(vr_db_pool *db,pthread_mutex_t *lane,const vr_diagnostic_route_owner *o,
    const char *body,size_t len,int64_t deadline,const atomic_bool *cancel,vr_diagnostic_route_result *r){
    vr_embedding_test_input in={0};vr_error e={0};bool plain=false;char *preflight=NULL;
    int rc=vr_embedding_test_parse(body,len,cancel,&in,&preflight,&plain);
    if(rc!=200){r->status=(unsigned)rc;r->plain=plain;r->body=preflight;vr_embedding_test_input_clear(&in);return;}
    free(preflight);
    /* Identity-changing and explicit credential overrides held at this
     * adapter; timeout/dimensions retained for existing typed core. */
    if(in.provider||in.model||in.api_key||in.base_url||in.model_dir||in.device){vr_embedding_test_input_clear(&in);return;}
    owned_json meta={0},secret={0};char *env_key=NULL;size_t env_n=0;
    yyjson_mut_doc *response=NULL;bool local=false;
    if(embedding_selected(db,lane,o,deadline,cancel,&meta,&secret,&local,&r->ownership_uncertain)){
        yyjson_val *selected=local?root(&meta):root(&secret);
        if(remaining(deadline,cancel,embedding_budget(selected,&in,local))&&(local||env_fallback(last(last(selected,"rag_embedding_openai"),"api_key_enc"),
            "SUBTITLE_RAG_EMBEDDING_API_KEY",o,&env_key,&env_n))){
            bool ok=vr_embedding_test_execute_snapshot(&in,selected,env_key,cancel,&response,&e);
            if(!ok){r->status=err_status(&e);if(local)r->ownership_uncertain=true;} /* retained process may be internal B161 */
            else if(!dto(response,r))r->status=500;
        }
    }
    clear_key(env_key,env_n);yyjson_mut_doc_free(response);clear_json(&meta);clear_json(&secret);
    vr_embedding_test_input_clear(&in);
}
static void asr_route(vr_diagnostic_route_kind route,vr_db_pool *db,pthread_mutex_t *lane,const vr_diagnostic_route_owner *o,
    const char *body,size_t len,int64_t deadline,const atomic_bool *cancel,vr_diagnostic_route_result *r){
    vr_asr_test_kind kind=route==VR_DIAG_ROUTE_ASR_EXTERNAL?VR_ASR_TEST_EXTERNAL:
        route==VR_DIAG_ROUTE_ASR_GROQ?VR_ASR_TEST_GROQ:VR_ASR_TEST_CLOUDFLARE;
    bool qualified=false,plain=false;char *preflight=NULL;
    int rc=vr_subtitle_asr_test_qualify(kind,body,len,cancel,&preflight,&plain,&qualified);
    if(rc!=501||!qualified){r->status=(unsigned)rc;r->plain=plain;r->body=preflight;return;}
    free(preflight);if(!o->credential_scope)return;
    owned_json input={0},meta={0},projected={0},secret={0};snapshot s={0};
    char *view=NULL,*env_key=NULL;size_t env_n=0;vr_error error={0};bool ready=false;
    if(!parse_owned(body,len,2U*1024U*1024U,&input))goto done;
    yyjson_val *in=root(&input);
    /* B104 supports typed user key but this bound runtime only admits
     * selected stored/env key; do not route arbitrary supplied credentials. */
    if(!no_cipher(last(in,"api_key")))goto done;
    const char *section=kind==VR_ASR_TEST_EXTERNAL?"external_whisper":kind==VR_ASR_TEST_GROQ?"groq_whisper":"cloudflare_workers_ai";
    const char *fallback=kind==VR_ASR_TEST_EXTERNAL?"whisper-1":kind==VR_ASR_TEST_GROQ?"whisper-large-v3-turbo":"";
    if(!same(o->mode,section)||!trimmed_same(str(in,"model",fallback,false),o->model,false))goto done;
    if(kind==VR_ASR_TEST_EXTERNAL){
        if(!public_https(o->base_url)||!trimmed_same(str(in,"base_url","",false),o->base_url,false))goto done;
    }else if(kind==VR_ASR_TEST_GROQ){
        if(!same(o->base_url,"https://api.groq.com/openai/v1")||getenv("VIDEOROLL_V2_TEST_GROQ_BASE"))goto done;
    }else if(!same(o->base_url,"https://api.cloudflare.com")||
       !trimmed_same(str(in,"account_id","",false),o->account,false)||getenv("VIDEOROLL_V2_TEST_CLOUDFLARE_BASE"))goto done;
    if(!begin(&s,db,lane,deadline,cancel))goto release;
    if(kind==VR_ASR_TEST_EXTERNAL){
        if(!projection(&s,external_meta_query,0,NULL,deadline,cancel,&meta))goto release;
        /* Pure narrow view reuses original external scalar defaults and
         * URL normalizer. No other provider keys or env secret checks. */
        size_t n=0;char *serialized=yyjson_write(meta.doc,0,&n);
        if(!serialized)goto release;
        bool ok=vr_subtitle_asr_external_diagnostic_view(serialized,n,&view,&error);free(serialized);
        if(!ok||!parse_owned(view,strlen(view),DOC_CAP,&projected)||
           !same(str(root(&projected),"external_whisper_base_url",NULL,false),o->base_url))goto release;
    }
    if(!projection(&s,kind==VR_ASR_TEST_EXTERNAL?external_key_query:kind==VR_ASR_TEST_GROQ?groq_key_query:cf_key_query,
        0,NULL,deadline,cancel,&secret))goto release;
    ready=true;
release:
    if(!end(&s)){r->ownership_uncertain=true;ready=false;}
    if(ready&&remaining(deadline,cancel,65000U)){
        const char *env_name=kind==VR_ASR_TEST_EXTERNAL?"SUBTITLE_EXTERNAL_WHISPER_API_KEY":
            kind==VR_ASR_TEST_GROQ?"SUBTITLE_GROQ_WHISPER_API_KEY":"SUBTITLE_CLOUDFLARE_API_KEY";
        if(env_fallback(last(last(root(&secret),section),"api_key_enc"),env_name,o,&env_key,&env_n))
            r->status=(unsigned)vr_subtitle_asr_execute_snapshot(kind,body,len,root(&secret),root(&projected),
                env_key,NULL,cancel,&r->body,&r->plain);
    }
done:clear_key(env_key,env_n);free(view);clear_json(&input);clear_json(&meta);clear_json(&projected);clear_json(&secret);
}
#endif


#ifndef VR_WITH_KNOWLEDGE_WRITES
/* Knowledge owner is independent of a diagnostic test owner. Both have
 * no constructor; the shared route authority is hard false. */
bool vr_knowledge_snapshot_owner(const vr_diagnostic_route_owner *owner,vr_db_pool *db,pthread_mutex_t *lane){
    if(!route_authority())return false;
#if defined(VR_WITH_UNQUALIFIED_DIAGNOSTIC_ROUTE) && VR_WITH_UNQUALIFIED_DIAGNOSTIC_ROUTE == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1 && \
    defined(VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES) && VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES == 1
    return owner_ok(owner,VR_DIAG_ROUTE_KNOWLEDGE,db,lane);
#else
    (void)owner;(void)db;(void)lane;return false;
#endif
}
int vr_knowledge_snapshot_load(const vr_diagnostic_route_owner *owner,vr_db_pool *db,pthread_mutex_t *lane,
    int64_t deadline,const atomic_bool *cancel,vr_embedding_execution_snapshot **out,bool *uncertain,vr_error *e){
    if(!out||*out||!uncertain||*uncertain||!e)return 500;
    if(!vr_knowledge_snapshot_owner(owner,db,lane))return 501;
#if defined(VR_WITH_UNQUALIFIED_DIAGNOSTIC_ROUTE) && VR_WITH_UNQUALIFIED_DIAGNOSTIC_ROUTE == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    owned_json meta={0},secret={0};char *env_key=NULL;size_t env_n=0;bool local=false;int status=501;
    if(embedding_selected(db,lane,owner,deadline,cancel,&meta,&secret,&local,uncertain)){
        yyjson_val *selected=local?root(&meta):root(&secret);
        vr_embedding_test_input empty={0};
        if(remaining(deadline,cancel,embedding_budget(selected,&empty,local))&&
           (local||env_fallback(last(last(selected,"rag_embedding_openai"),"api_key_enc"),
              "SUBTITLE_RAG_EMBEDDING_API_KEY",owner,&env_key,&env_n))){
            if(vr_embedding_execution_open(selected,env_key,out,e))status=200;
            else status=e->code==VR_ERROR_INVALID_ARGUMENT?400:e->code==VR_ERROR_OUT_OF_MEMORY?500:501;
        }
    }
    clear_key(env_key,env_n);clear_json(&meta);clear_json(&secret);return status;
#else
    (void)deadline;(void)cancel;return 501;
#endif
}

#endif
void vr_subtitle_diagnostic_route_execute(vr_diagnostic_route_kind kind,vr_db_pool *db,pthread_mutex_t *lane,
    const vr_diagnostic_route_owner *owner,const char *body,size_t length,int64_t deadline,
    const atomic_bool *cancel,vr_diagnostic_route_result *r){
    if(!r||r->body||r->ownership_uncertain)return;
    *r=(vr_diagnostic_route_result){.status=501};
    if(!route_authority())return;
#if defined(VR_WITH_UNQUALIFIED_DIAGNOSTIC_ROUTE) && VR_WITH_UNQUALIFIED_DIAGNOSTIC_ROUTE == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    if(!owner_ok(owner,kind,db,lane)||!live(deadline,cancel))return;
    if(kind==VR_DIAG_ROUTE_TRANSLATE)translate_route(db,lane,owner,body,length,deadline,cancel,r);
    else if(kind==VR_DIAG_ROUTE_EMBEDDING)embedding_route(db,lane,owner,body,length,deadline,cancel,r);
    else if(kind==VR_DIAG_ROUTE_ASR_EXTERNAL||kind==VR_DIAG_ROUTE_ASR_GROQ||kind==VR_DIAG_ROUTE_ASR_CLOUDFLARE)
        asr_route(kind,db,lane,owner,body,length,deadline,cancel,r);
#else
    (void)kind;(void)db;(void)lane;(void)owner;(void)body;(void)length;(void)deadline;(void)cancel;
#endif
}
