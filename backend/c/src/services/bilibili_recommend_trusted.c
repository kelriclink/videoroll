#define _GNU_SOURCE
#include "videoroll/bilibili_recommend_trusted.h"
#if defined(VR_BILI_RECOMMEND_H1_PRIVATE_VARIANT)
#include "h1_recommend_fixed_core.h"
#endif
#include <stdlib.h>
#include <string.h>

#include "videoroll/agent_verification.h"
#include "videoroll/json.h"
#include "videoroll/crypto.h"
#include <stdio.h>
#define SETTINGS_CAP (2U*1024U*1024U)
typedef struct {char *s;size_t n;} bytes;
typedef struct {char task[37];bytes text;} input;
static int fail(vr_error *e,int status,const char *detail){
    vr_error_set(e,status==400||status==422?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:
        status==409?VR_ERROR_CONFLICT:status>=501?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);
    return status;
}
static bool recommendation_uuid(const char *s,size_t n,char out[37]){
    unsigned char value[16];
    if(!vr_agent_uuid_parse(s,n,value))return false;
    return snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      value[0],value[1],value[2],value[3],value[4],value[5],value[6],value[7],
      value[8],value[9],value[10],value[11],value[12],value[13],value[14],value[15])==36;
}
static int parse_input(const char *body,size_t n,input *in,bool *plain,vr_error *e){
    vr_json_document *doc=NULL;int status=422;
    if(n>SETTINGS_CAP){*plain=true;return fail(e,413,"recommendation body too large");}
    if(!vr_json_parse(body,n,SETTINGS_CAP,&doc,e)){
        if(e->code==VR_ERROR_OUT_OF_MEMORY)return 500;
        *plain=true;return fail(e,400,"Failed to parse the request body as JSON");
    }
    /* Rust TypeRecommendRequest declares task_id: Option<Uuid>, then
     * text: Option<String>. Serde struct sequence requires exactly those
     * two positions; null is an explicit None. Object missing fields
     * remain optional and duplicate known keys stay a typed rejection. */
    vr_json_value root=vr_json_root_value(doc),task=NULL,text=NULL;
    if(vr_json_root_is_object(doc)){
        if(vr_json_object_key_count(doc,"task_id")>1U||
           vr_json_object_key_count(doc,"text")>1U)goto done;
        task=vr_json_object_get_value(doc,root,"task_id");
        text=vr_json_object_get_value(doc,root,"text");
    }else{
        size_t count=0U;
        if(!vr_json_array_size(doc,&count)||count!=2U)goto done;
        task=vr_json_array_get_value(doc,root,0U);
        text=vr_json_array_get_value(doc,root,1U);
        if(!task||!text)goto done;
    }
    if(task&&!vr_json_value_is_null(doc,task)){
        const char *s;size_t len;
        if(!vr_json_value_is_string(doc,task,&s,&len))goto done;
        if(!recommendation_uuid(s,len,in->task))goto done;
    }
    if(text&&!vr_json_value_is_null(doc,text)){
        const char *s;size_t len;
        if(!vr_json_value_is_string(doc,text,&s,&len))goto done;
        if(memchr(s,0,len)){status=501;goto done;}
        in->text.s=malloc(len+1U);if(!in->text.s){status=500;goto done;}
        memcpy(in->text.s,s,len);in->text.s[len]=0;in->text.n=len;
    }
    status=200;
done:
    vr_json_document_free(doc);
    if(status==422){*plain=true;return fail(e,422,"Failed to deserialize the JSON body into the target type");}
    if(status==501)return fail(e,501,"recommendation input exceeds qualified bounds");
    return status;
}
/* Pure typed body extraction, used only after the caller's auth/method/MIME
 * checks. Never loads DB, credential, settings or provider. */
#if !defined(VR_BILI_RECOMMEND_H1_PRIVATE_VARIANT)
int vr_bili_recommend_request_preflight(const char *body,size_t length,bool *plain_error,vr_error *error){
    if(!plain_error||!error)return 500;
    vr_error_clear(error);*plain_error=false;input in={0};
    int status=parse_input(body,length,&in,plain_error,error);
    if(in.text.s){vr_crypto_clear(in.text.s,in.text.n);free(in.text.s);}
    return status;
}
#include "bilibili_recommend_v1.inc"
#endif

/* No normal target enables this; no endpoint, provider ID or pin has a default.
 * The original model URL is not a trust authority. */
#undef VR_BILI_RECOMMEND_QUALIFIED_SOURCE
#if defined(VR_WITH_BILI_RECOMMEND_TRUSTED_TRANSPORT) && VR_WITH_BILI_RECOMMEND_TRUSTED_TRANSPORT == 1 && defined(VR_BILI_RECOMMEND_MODEL_BASE) && defined(VR_BILI_RECOMMEND_MODEL_ENDPOINT) && defined(VR_BILI_RECOMMEND_MODEL_PIN) && defined(VR_BILI_RECOMMEND_PARTITION_PIN) && defined(VR_BILI_RECOMMEND_PROVIDER_ID) && defined(VR_BILI_RECOMMEND_MODEL_ID)
#define VR_BILI_RECOMMEND_QUALIFIED_SOURCE 1
#include "videoroll/bilibili_auth.h"
#include "videoroll/db_recommend_read.h"
#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/bilibili_type.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/management.h"
#include "videoroll/model_provider.h"
#include "videoroll/model_client.h"
#include "videoroll/model_usage.h"
#include "videoroll/secret_compat.h"
#include "videoroll/json.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>
#define PARTITION_CAP (2U*1024U*1024U)
#define MODEL_CAP (128U*1024U)
#define COOKIE_CAP 16384U

typedef struct {const char *s;size_t n;} span;
typedef struct {bytes profile,translation,catalog,summary;} snapshot;
typedef struct {char host[254],resolve[300];struct in_addr pin;} pinned_origin;

static int status_for(const vr_error *e){
    return e->code==VR_ERROR_INVALID_ARGUMENT?400:e->code==VR_ERROR_NOT_FOUND?404:
        e->code==VR_ERROR_CONFLICT?409:e->code==VR_ERROR_UNAVAILABLE?502:500;
}
static void clear(bytes *v){vr_secret_compat_free(v->s,v->n);v->s=NULL;v->n=0;}
static void snapshot_clear(snapshot *s){clear(&s->profile);clear(&s->translation);clear(&s->catalog);clear(&s->summary);}
typedef struct {
    const atomic_bool *cancel,*stopping;
    int64_t deadline_ms;
} recommend_budget;
static int64_t monotonic_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0||t.tv_sec<0||
       (uint64_t)t.tv_sec>(uint64_t)(INT64_MAX-999)/1000U||t.tv_nsec<0||t.tv_nsec>=1000000000L)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static int64_t remaining_ms(const recommend_budget *b){
    if(!b||!b->cancel||!b->stopping||atomic_load(b->cancel)||atomic_load(b->stopping))return 0;
    int64_t now=monotonic_ms();
    return now>=0&&b->deadline_ms>now?b->deadline_ms-now:0;
}
static bool running(const recommend_budget *b){return remaining_ms(b)>0;}
static int interrupted(vr_error *e){return fail(e,503,"Bilibili recommendation locally interrupted");}


/* Strict public IPv4 pin; no DNS, localhost, private/link-local/CGNAT,
 * documentation, multicast, reserved or ambiguous address accepted. */
static bool public_pin(const char *raw,struct in_addr *out){
    if(!raw||inet_pton(AF_INET,raw,out)!=1)return false;
    uint32_t n=ntohl(out->s_addr);unsigned a=n>>24,b=(n>>16)&255U,c=(n>>8)&255U;
    return a!=0U&&a!=10U&&a!=127U&&a<224U&&
        !(a==100U&&b>=64U&&b<128U)&&!(a==169U&&b==254U)&&
        !(a==172U&&b>=16U&&b<=31U)&&!(a==192U&&b==168U)&&
        !(a==192U&&(b==0U||b==2U||(b==88U&&c==99U)))&&
        !(a==198U&&(b==18U||b==19U||(b==51U&&c==100U)))&&
        !(a==203U&&b==0U&&c==113U);
}
/* Only literal compile-qualified HTTPS DNS authority/443 and one exact
 * /v1[/chat/completions] path; no runtime URL interpretation or override. */
static bool origin_init(const char *host,size_t n,const char *pin,pinned_origin *out){
    if(!host||!n||n>253U||!public_pin(pin,&out->pin))return false;
    size_t label=0U;bool dot=false,alpha=false;
    for(size_t i=0;i<n;++i){unsigned char c=(unsigned char)host[i];
        if(c=='.'){if(!label||label>63U||host[i-1U]=='-')return false;label=0U;dot=true;}
        else{
            if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||(c=='-'&&label)))return false;
            if(c>='a'&&c<='z')alpha=true;
            if(++label>63U)return false;
        }
    }
    if(!dot||!alpha||!label||host[n-1U]=='-')return false;
    memcpy(out->host,host,n);out->host[n]=0;
    int written=snprintf(out->resolve,sizeof(out->resolve),"%s:443:%s",out->host,pin);
    return written>0&&(size_t)written<sizeof(out->resolve);
}
static bool fixed_origins(pinned_origin *partition,pinned_origin *model){
    static const char base[]=VR_BILI_RECOMMEND_MODEL_BASE;
    static const char endpoint[]=VR_BILI_RECOMMEND_MODEL_ENDPOINT;
    static const char scheme[]="https://",suffix[]="/v1",chat[]="/chat/completions";
    if(sizeof(base)<=sizeof(scheme)+sizeof(suffix)||
       strncmp(base,scheme,sizeof(scheme)-1U))return false;
    const char *host=base+sizeof(scheme)-1U,*path=strchr(host,'/');
    if(!path||strcmp(path,suffix)||strlen(endpoint)!=strlen(base)+sizeof(chat)-1U||
       memcmp(endpoint,base,strlen(base))||strcmp(endpoint+strlen(base),chat))return false;
    /* Never borrow anything from test-origin or generic provider URL. */
    return origin_init("member.bilibili.com",strlen("member.bilibili.com"),
            VR_BILI_RECOMMEND_PARTITION_PIN,partition)&&
        origin_init(host,(size_t)(path-host),VR_BILI_RECOMMEND_MODEL_PIN,model)&&
        strcmp(partition->host,model->host)!=0&&partition->pin.s_addr!=model->pin.s_addr&&
        strcmp(VR_BILI_RECOMMEND_PROVIDER_ID,"")&&strcmp(VR_BILI_RECOMMEND_MODEL_ID,"");
}
/* Legacy synchronous libpq path: server-side time budgets and phase checks
 * are useful defense in depth, but DO NOT prove cancellation of a blocked
 * pool acquire/socket. Owned path never calls this helper. */
static bool db_query(vr_db_transaction *tx,const char *sql,int n,const char *const params[],
                     vr_db_result **row,const recommend_budget *budget,vr_error *e){
    vr_db_result_free(*row);*row=NULL;
    int64_t remaining=remaining_ms(budget);
    if(!remaining){(void)interrupted(e);return false;}
    unsigned timeout=(unsigned)(remaining>3000?3000:remaining);
    char setting[80];vr_db_result *control=NULL;
    int len=snprintf(setting,sizeof(setting),"SET LOCAL statement_timeout='%ums'",timeout);
    if(len<0||(size_t)len>=sizeof(setting)||!vr_db_transaction_query(tx,setting,0,NULL,&control,e)){
        vr_db_result_free(control);return false;
    }
    vr_db_result_free(control);control=NULL;
    remaining=remaining_ms(budget);
    if(!remaining){(void)interrupted(e);return false;}
    timeout=(unsigned)(remaining>3000?3000:remaining);
    len=snprintf(setting,sizeof(setting),"SET LOCAL lock_timeout='%ums'",timeout);
    if(len<0||(size_t)len>=sizeof(setting)||!vr_db_transaction_query(tx,setting,0,NULL,&control,e)){
        vr_db_result_free(control);return false;
    }
    vr_db_result_free(control);
    if(!running(budget)){(void)interrupted(e);return false;}
    bool ok=vr_db_transaction_query(tx,sql,n,params,row,e);
    if(!running(budget)){vr_db_result_free(*row);*row=NULL;(void)interrupted(e);return false;}
    return ok;
}
/* Fixed-ID query in an owned read-only session; legacy SQL text is
 * exclusively used by the pre-existing optional synchronous path.
 * No caller-controlled SQL is passed into the owned primitive. */
static bool read_query(vr_db_transaction *tx,vr_db_recommend_read *owned,
    vr_db_recommend_read_id id,const char *legacy_sql,int n,const char *const params[],
    vr_db_result **row,const recommend_budget *budget,vr_error *e){
    if(!owned){
        if(!tx){fail(e,501,"recommendation read owner not qualified");return false;}
        return db_query(tx,legacy_sql,n,params,row,budget,e);
    }
    if(tx){fail(e,501,"recommendation read owner ambiguous");return false;}
    vr_db_result_free(*row);*row=NULL;
    if(!running(budget)){(void)interrupted(e);return false;}
    if(!vr_db_recommend_read_query(owned,id,n,params,row,e))return false;
    if(!running(budget)){vr_db_result_free(*row);*row=NULL;(void)interrupted(e);return false;}
    return true;
}
static bool cell(vr_db_result *r,size_t col,const char *s){
    size_t n=0;const char *raw=vr_db_result_value(r,0,col,&n);
    return raw&&n==strlen(s)&&!memcmp(raw,s,n);
}
static bool copy_cell(vr_db_result *r,size_t col,bytes *out,bool optional){
    size_t n=0;const char *raw=vr_db_result_value(r,0,col,&n);
    if(!raw)return optional;
    if(n>SETTINGS_CAP||memchr(raw,0,n))return false;
    out->s=malloc(n+1U);if(!out->s)return false;
    memcpy(out->s,raw,n);out->s[n]=0;out->n=n;return true;
}
/* Both original Cookie resolution points use the dedicated fixed-query
 * session with this same absolute deadline. Do not reuse a stale Cookie
 * from the earlier profile/summary phase. No unbounded legacy DB query. */
static int read_owned_cookie(vr_db_pool *db,const recommend_budget *budget,bytes *cookie,vr_error *e){
    vr_db_recommend_read *owned=NULL;vr_db_result *row=NULL;int status=501;
    if(!running(budget))return interrupted(e);
    if(!vr_db_recommend_read_begin(db,VR_DB_RECOMMEND_COOKIE,budget->deadline_ms,
        budget->cancel,budget->stopping,&owned,e))goto done;
    if(!vr_db_recommend_read_query(owned,VR_DB_RECOMMEND_READ_COOKIE,0,NULL,&row,e))goto done;
    size_t n=0;const char *raw=vr_db_result_value(row,0,0,&n);
    if(!raw||!n||!running(budget))goto done;
    if(!vr_bilibili_cookie_decode_owned_projection(raw,n,&cookie->s,&cookie->n,e)){
        status=e->code==VR_ERROR_UNAVAILABLE?501:status_for(e);goto done;
    }
    vr_db_result_free(row);row=NULL;
    if(!vr_db_recommend_read_finish(&owned,e)){status=501;goto done;}
    status=200;
done:
    vr_db_result_free(row);
    if(owned)vr_db_recommend_read_abort(&owned);
    if(!running(budget))status=interrupted(e);
    if(status!=200){clear(cookie);if(status==501)fail(e,501,"owned Bilibili Cookie read not qualified");}
    return status;
}
/* Only memory-contained dbplain/empty provider credentials; legacy
 * Fernet decoding may block on a key file outside the deadline owner. */
static bool owned_model_key(yyjson_val *catalog){
    yyjson_val *v=yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(catalog,"providers"),0),"api_key_enc");
    if(!v||yyjson_is_null(v))return true;
    const char *raw=yyjson_get_str(v);size_t n=yyjson_get_len(v),start=0,len=0;
    static const char prefix[]="dbplain:v1:";
    if(!raw||memchr(raw,0,n)||!vr_management_trim_unicode_space(raw,n,&start,&len))return false;
    return !len||(len>=sizeof(prefix)-1U&&!memcmp(raw+start,prefix,sizeof(prefix)-1U));
}
static yyjson_doc *secret_doc(const bytes *value,bytes *scratch){
    if(!value->s||!value->n||value->n>SETTINGS_CAP)return NULL;
    scratch->n=value->n+YYJSON_PADDING_SIZE;scratch->s=calloc(scratch->n,1U);
    if(!scratch->s){scratch->n=0;return NULL;}
    memcpy(scratch->s,value->s,value->n);
    return yyjson_read_opts(scratch->s,value->n,YYJSON_READ_INSITU,NULL,NULL);
}
static bool qualified(yyjson_val *v,unsigned depth){
    if(yyjson_is_real(v)){double n=yyjson_get_real(v);if(!isfinite(n)||fabs(n)>1e308)return false;}
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *key,*value;size_t i,n;
        yyjson_obj_foreach(v,i,n,key,value){(void)key;if(!qualified(value,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *value;size_t i,n;yyjson_arr_foreach(v,i,n,value)if(!qualified(value,depth+1U))return false;
    }
    return true;
}
/* Only selected row/model and exact already-approved base are allowed to
 * cross into credential decoding. Entire catalog is bounded in SQL, never
 * transferred. Preflight row ID/model/base before selecting encoded key. */
#define SELECTED_CTE \
    "WITH c AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),'{}'::jsonb) j)," \
    " a AS (SELECT CASE WHEN jsonb_typeof(j->'providers')='array' THEN j->'providers' ELSE '[]'::jsonb END arr FROM c)," \
    " e AS (SELECT p.j FROM a CROSS JOIN LATERAL jsonb_array_elements(arr) WITH ORDINALITY p(j,ord)" \
    " WHERE jsonb_typeof(p.j->'id')='string' AND p.j->>'id'=$1 ORDER BY p.ord LIMIT 1)," \
    " m AS (SELECT x.j FROM e CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(e.j->'models')='array' THEN e.j->'models' ELSE '[]'::jsonb END)" \
    " WITH ORDINALITY x(j,ord) WHERE jsonb_typeof(x.j->'id')='string' AND x.j->>'id'=$2 ORDER BY x.ord LIMIT 1)"
static int snapshot_read(vr_db_pool *db,const input *in,snapshot *s,vr_model_provider *provider,
    const recommend_budget *budget,bool bounded,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_recommend_read *owned=NULL;vr_db_result *row=NULL;
    yyjson_doc *profile=NULL,*selection=NULL,*catalog=NULL;bytes catalog_scratch={0};
    char *request=NULL,*pid=NULL,*mid=NULL;int status=500;
    if(!running(budget))return interrupted(e);
    if(bounded){
        if(!vr_db_recommend_read_begin(db,VR_DB_RECOMMEND_SNAPSHOT,budget->deadline_ms,
            budget->cancel,budget->stopping,&owned,e)){status=501;goto done;}
    }else{
        if(!vr_db_transaction_begin(db,&tx,e)||!running(budget))goto done;
        if(!vr_db_transaction_query(tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY",0,NULL,&row,e)||
           !db_query(tx,"SET LOCAL log_parameter_max_length=0",0,NULL,&row,budget,e)||
           !db_query(tx,"SET LOCAL log_parameter_max_length_on_error=0",0,NULL,&row,budget,e))goto done;
    }
    char task_key[64];const char *task_param=NULL;
    if(in->task[0]){(void)snprintf(task_key,sizeof(task_key),"bilibili.tags.%s",in->task);task_param=task_key;}
    if(!read_query(tx,owned,VR_DB_RECOMMEND_READ_BOUNDS,
       "WITH raw AS MATERIALIZED (SELECT value_json v FROM app_settings WHERE key IN"
       " ('subtitle.auto_profile','subtitle.translate','subtitle.model_providers') OR key=$1)"
       " SELECT NOT EXISTS(SELECT 1 FROM raw WHERE octet_length(v::text)>2097152"
       " OR jsonb_path_exists(v,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
       " OR jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))'))",
       1,&task_param,&row,budget,e)||vr_db_result_rows(row)!=1U||!cell(row,0,"t")){
        status=fail(e,501,"Bilibili stored settings exceed qualified bounds");goto done;
    }
    if(!read_query(tx,owned,VR_DB_RECOMMEND_READ_PROFILE,
       "WITH v AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}'::jsonb) p,"
       " COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'{}'::jsonb) t)"
       " SELECT jsonb_build_object('translate_provider',CASE WHEN jsonb_typeof(p->'translate_provider')='string' THEN p->'translate_provider' END,"
       " 'translate_model_provider_id',CASE WHEN jsonb_typeof(p->'translate_model_provider_id')='string' THEN p->'translate_model_provider_id' END,"
       " 'translate_model_id',CASE WHEN jsonb_typeof(p->'translate_model_id')='string' THEN p->'translate_model_id' END)::text,"
       " jsonb_build_object('default_provider',CASE WHEN jsonb_typeof(t->'default_provider')='string' THEN t->'default_provider' END)::text FROM v",
       0,NULL,&row,budget,e)||vr_db_result_rows(row)!=1U||!copy_cell(row,0,&s->profile,false)||!copy_cell(row,1,&s->translation,false))goto done;
    status=vr_bili_type_provider_request(s->profile.s,s->profile.n,s->translation.s,s->translation.n,&request,e);
    if(status!=200)goto done;
    status=500;
    profile=yyjson_read(s->profile.s,s->profile.n,0);
    selection=request?yyjson_read(request,strlen(request),0):NULL;
    const char *rp=selection?yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(selection),"provider_id")):NULL;
    const char *rm=selection?yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(selection),"model_id")):NULL;
    if(!profile||!selection||!rp||!rm)goto done;
    if(!vr_model_provider_select(yyjson_doc_get_root(profile),rp,rm,&pid,&mid,e)){status=status_for(e);goto done;}
    if(!strcmp(pid,"index_translate")){status=fail(e,400,"Index-Translate must use its own API adapter, not an OpenAI provider");goto done;}
    if(strcmp(pid,VR_BILI_RECOMMEND_PROVIDER_ID)||strcmp(mid,VR_BILI_RECOMMEND_MODEL_ID)){
        status=fail(e,501,"selected recommendation provider/model is not qualified");goto done;
    }
    const char *ps[]={pid,mid,VR_BILI_RECOMMEND_MODEL_BASE,VR_BILI_RECOMMEND_MODEL_ENDPOINT};
    if(!read_query(tx,owned,VR_DB_RECOMMEND_READ_SELECTION,SELECTED_CTE
       " SELECT (SELECT jsonb_array_length(arr) FROM a)::text, EXISTS(SELECT 1 FROM e)::text,"
       " EXISTS(SELECT 1 FROM m)::text, (SELECT CASE WHEN jsonb_typeof(j->'base_url')='string' THEN j->>'base_url' IN ($3,$4) ELSE false END FROM e)::text",
       4,ps,&row,budget,e)||vr_db_result_rows(row)!=1U)goto done;
    const char *count=vr_db_result_value(row,0,0,NULL);if(!count)goto done;
    unsigned long providers=strtoul(count,NULL,10);
    if(providers>200U){status=fail(e,400,"provider catalog exceeds configured limit");goto done;}
    if(!cell(row,1,"true")){status=fail(e,404,"selected translation provider was removed");goto done;}
    if(!cell(row,2,"true")){status=fail(e,404,"selected translation model was removed");goto done;}
    if(!cell(row,3,"true")){status=fail(e,501,"selected recommendation endpoint is not qualified");goto done;}
    /* The credential field is selected only now, from the same immutable
     * transaction snapshot and only if the exact approved base still matches. */
    if(!running(budget)){status=interrupted(e);goto done;}
    if(!read_query(tx,owned,VR_DB_RECOMMEND_READ_CREDENTIAL,SELECTED_CTE
       " SELECT jsonb_build_object('providers',jsonb_build_array(jsonb_build_object("
       " 'id',e.j->'id','base_url',e.j->'base_url',"
       " 'api_type',CASE WHEN jsonb_typeof(e.j->'api_type')='string' THEN e.j->'api_type' END,"
       " 'api_key_enc',CASE WHEN jsonb_typeof(e.j->'api_key_enc')='string' THEN e.j->'api_key_enc' END,"
       " 'timeout_seconds',CASE WHEN jsonb_typeof(e.j->'timeout_seconds')='number' THEN e.j->'timeout_seconds' END,"
       " 'max_retries',CASE WHEN jsonb_typeof(e.j->'max_retries')='number' THEN e.j->'max_retries' END,"
       " 'models',jsonb_build_array(jsonb_build_object('id',m.j->'id',"
       " 'context_window',CASE WHEN jsonb_typeof(m.j->'context_window') IN ('number','string') THEN m.j->'context_window' END,"
       " 'max_output_tokens',CASE WHEN jsonb_typeof(m.j->'max_output_tokens') IN ('number','string') THEN m.j->'max_output_tokens' END,"
       " 'temperature',CASE WHEN jsonb_typeof(m.j->'temperature')='number' THEN m.j->'temperature' END,"
       " 'enable_thinking',CASE WHEN jsonb_typeof(m.j->'enable_thinking')='boolean' THEN m.j->'enable_thinking' END,"
       " 'fast_mode',CASE WHEN jsonb_typeof(m.j->'fast_mode')='boolean' THEN m.j->'fast_mode' END,"
       " 'openai_reasoning_effort',CASE WHEN jsonb_typeof(m.j->'openai_reasoning_effort')='string' THEN m.j->'openai_reasoning_effort' END,"
       " 'agent_stream',CASE WHEN jsonb_typeof(m.j->'agent_stream')='boolean' THEN m.j->'agent_stream' END)))))::text"
       " FROM e CROSS JOIN m WHERE jsonb_typeof(e.j->'base_url')='string' AND e.j->>'base_url' IN ($3,$4)"
       " AND (e.j->'api_key_enc' IS NULL OR jsonb_typeof(e.j->'api_key_enc') IN ('string','null'))"
       " AND COALESCE(octet_length(e.j->>'api_key_enc'),0)<=65536",
       4,ps,&row,budget,e))goto done;
    if(vr_db_result_rows(row)!=1U){status=fail(e,501,"selected credential shape is not qualified");goto done;}
    if(!copy_cell(row,0,&s->catalog,false))goto done;
    catalog=secret_doc(&s->catalog,&catalog_scratch);
    if(!catalog||!qualified(yyjson_doc_get_root(catalog),0)){status=fail(e,501,"selected model settings exceed qualified bounds");goto done;}
    if(bounded&&!owned_model_key(yyjson_doc_get_root(catalog))){
        status=fail(e,501,"owned model credential storage not qualified");goto done;
    }
    if(!running(budget)){status=interrupted(e);goto done;}
    if(!vr_model_provider_resolve(yyjson_doc_get_root(profile),yyjson_doc_get_root(catalog),pid,mid,provider,e)){
        status=status_for(e);goto done;
    }
    if(!provider->endpoint||strcmp(provider->endpoint,VR_BILI_RECOMMEND_MODEL_ENDPOINT)||
       !provider->id||strcmp(provider->id,VR_BILI_RECOMMEND_PROVIDER_ID)||
       !provider->model||strcmp(provider->model,VR_BILI_RECOMMEND_MODEL_ID)){
        status=fail(e,501,"resolved model endpoint/selection is not qualified");goto done;
    }
    if(task_param){
        if(!read_query(tx,owned,VR_DB_RECOMMEND_READ_SUMMARY,"SELECT CASE WHEN jsonb_typeof(value_json->'summary')='string' AND octet_length(value_json->>'summary')<=2097152 THEN NULLIF(btrim(value_json->>'summary'),'') END,"
           " (value_json->'summary' IS NULL OR jsonb_typeof(value_json->'summary')='null' OR"
           " (jsonb_typeof(value_json->'summary')='string' AND octet_length(value_json->>'summary')<=2097152)) FROM app_settings WHERE key=$1",
           1,&task_param,&row,budget,e))goto done;
        if(vr_db_result_rows(row)&&(!cell(row,1,"t")||!copy_cell(row,0,&s->summary,true))){
            status=fail(e,501,"Bilibili summary exceeds qualified bounds");goto done;
        }
    }
    if(!running(budget)){status=interrupted(e);goto done;}
    status=500;vr_db_result_free(row);row=NULL;
    if(bounded){
        if(!vr_db_recommend_read_finish(&owned,e)){status=501;goto done;}
    }else{
        if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;
    }
    status=running(budget)?200:interrupted(e);
done:
    vr_db_result_free(row);if(owned)vr_db_recommend_read_abort(&owned);
    if(tx)vr_db_transaction_rollback(tx);
    if(status==501&&e->code==VR_ERROR_NONE)fail(e,501,"owned recommendation snapshot not qualified");
    if(!running(budget))status=interrupted(e);
    yyjson_doc_free(catalog);clear(&catalog_scratch);clear(&s->catalog);
    yyjson_doc_free(profile);yyjson_doc_free(selection);free(request);free(pid);free(mid);
    if(status!=200){snapshot_clear(s);vr_model_provider_clear(provider);}
    return status;
}
#undef SELECTED_CTE
typedef struct {
    const pinned_origin *origin;const recommend_budget *budget;
    bytes body;size_t cap;
    curl_socket_t fd;
    bool opened,rejected,overflow,peer_verified;
} capture;
static curl_socket_t pinned_socket(void *opaque,curlsocktype purpose,struct curl_sockaddr *addr){
    capture *c=opaque;
    if(c->opened||!running(c->budget)||purpose!=CURLSOCKTYPE_IPCXN||
       addr->family!=AF_INET||addr->addrlen!=sizeof(struct sockaddr_in)||
       addr->socktype!=SOCK_STREAM||(addr->protocol!=IPPROTO_TCP&&addr->protocol!=0)){
        c->rejected=true;return CURL_SOCKET_BAD;
    }
    struct sockaddr_in peer;memcpy(&peer,&addr->addr,sizeof(peer));
    if(peer.sin_family!=AF_INET||peer.sin_port!=htons(443)||
       peer.sin_addr.s_addr!=c->origin->pin.s_addr){
        c->rejected=true;return CURL_SOCKET_BAD;
    }
    curl_socket_t fd=socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,addr->protocol);
    if(fd!=CURL_SOCKET_BAD){c->opened=true;c->fd=fd;}
    return fd;
}
/* Called after connect/TLS, before the request is sent. Require the
 * kernel-reported peer on the sole owned CURL socket and its reported
 * connected endpoint; no replacement socket or repeated request. */
static int prereq(void *opaque,char *remote,char *local,int remote_port,int local_port){
    (void)local;(void)local_port;capture *c=opaque;
    struct sockaddr_in actual={0};socklen_t size=sizeof(actual);struct in_addr reported;
    if(!running(c->budget)||!c->opened||c->rejected||c->peer_verified||
       remote_port!=443||!remote||inet_pton(AF_INET,remote,&reported)!=1||
       reported.s_addr!=c->origin->pin.s_addr||getpeername(c->fd,(struct sockaddr*)&actual,&size)!=0||
       size!=sizeof(actual)||actual.sin_family!=AF_INET||actual.sin_port!=htons(443)||
       actual.sin_addr.s_addr!=c->origin->pin.s_addr){c->rejected=true;return CURL_PREREQFUNC_ABORT;}
    c->peer_verified=true;return CURL_PREREQFUNC_OK;
}
static size_t collect(char *raw,size_t a,size_t b,void *opaque){
    capture *c=opaque;
    if(!running(c->budget))return 0U;
    if(a&&b>SIZE_MAX/a){c->overflow=true;return 0U;}
    size_t n=a*b;
    if(n>c->cap-c->body.n){c->overflow=true;return 0U;}
    memcpy(c->body.s+c->body.n,raw,n);c->body.n+=n;c->body.s[c->body.n]=0;return n;
}
static int progress(void *opaque,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;capture *p=opaque;
    return running(p->budget)?0:1;
}
static void capture_clear(capture *c){
    if(c->body.s){vr_crypto_clear(c->body.s,c->cap+1U);free(c->body.s);}
    memset(c,0,sizeof(*c));
}
static bool header_value(const char *s,size_t n){
    if(!s||n>COOKIE_CAP||s[n]!=0)return false;
    for(size_t i=0;i<n;++i){unsigned char c=(unsigned char)s[i];if(c<32U||c>=127U)return false;}
    return true;
}
/* Fixed-mode private wire stage. A successful boolean means an observed
 * terminal network attempt on the approved pin, not necessarily HTTP 2xx.
 * No redirect, proxy, caller URL, resolver lookup, retry or credential
 * crossover. Rejected socket/local setup/cancel is never a provider result. */
static bool pinned_fetch(bool partition,const pinned_origin *origin,const bytes *cookie,
    const vr_model_provider *provider,const char *request,size_t request_n,
    const recommend_budget *budget,capture *out,vr_model_result *result,vr_error *e){
    memset(result,0,sizeof(*result));result->outcome=VR_MODEL_LOCAL_ERROR;
    if(!running(budget)||!origin)return false;
    if(partition){
        if(!cookie||!cookie->n||!header_value(cookie->s,cookie->n)||provider||request)return false;
    }else if(cookie||!provider||!provider->endpoint||
             strcmp(provider->endpoint,VR_BILI_RECOMMEND_MODEL_ENDPOINT)||!request||!request_n||
             request_n>SETTINGS_CAP||(provider->api_key_length&&
             !header_value(provider->api_key,provider->api_key_length)))return false;
    char url[512];const char *target=VR_BILI_RECOMMEND_MODEL_ENDPOINT;
    if(partition){
        struct timespec t;if(clock_gettime(CLOCK_REALTIME,&t)!=0||t.tv_sec<0||
            (uint64_t)t.tv_sec>(uint64_t)(INT64_MAX-999)/1000U||t.tv_nsec<0||t.tv_nsec>=1000000000L)return false;
        int n=snprintf(url,sizeof(url),"https://member.bilibili.com/x/vupre/web/archive/pre?ts=%" PRId64,
           (int64_t)t.tv_sec*1000+t.tv_nsec/1000000);
        if(n<0||(size_t)n>=sizeof(url))return false;target=url;
    }
    if(!vr_curl_runtime_init(e))return false;
    out->origin=origin;out->budget=budget;out->cap=partition?PARTITION_CAP:MODEL_CAP;
    out->body.s=calloc(out->cap+1U,1U);if(!out->body.s)return false;
    CURL *easy=curl_easy_init();struct curl_slist *pins=NULL,*headers=NULL,*next=NULL;
    bytes authorization={0};bool observed=false;long code=0;
    if(!easy)goto done;
    pins=curl_slist_append(NULL,origin->resolve);if(!pins)goto done;
    long timeout=15000L;
    if(!partition){
        uint64_t seconds=provider->timeout_seconds>120U?120U:provider->timeout_seconds;
        if(!seconds)goto done;
        timeout=(long)(seconds*1000U);
        headers=curl_slist_append(NULL,"Content-Type: application/json");if(!headers)goto done;
        next=curl_slist_append(headers,"Accept: application/json");if(!next)goto done;headers=next;
        if(provider->api_key_length){
            static const char prefix[]="Authorization: Bearer ";
            authorization.n=sizeof(prefix)-1U+provider->api_key_length;
            authorization.s=malloc(authorization.n+1U);if(!authorization.s)goto done;
            memcpy(authorization.s,prefix,sizeof(prefix)-1U);
            memcpy(authorization.s+sizeof(prefix)-1U,provider->api_key,provider->api_key_length);
            authorization.s[authorization.n]=0;
            next=curl_slist_append(headers,authorization.s);if(!next)goto done;headers=next;
        }
    }
#define SET(k,v) do{if(curl_easy_setopt(easy,k,v)!=CURLE_OK)goto done;}while(0)
    SET(CURLOPT_URL,target);SET(CURLOPT_RESOLVE,pins);SET(CURLOPT_PROTOCOLS_STR,"https");
    SET(CURLOPT_FOLLOWLOCATION,0L);SET(CURLOPT_MAXREDIRS,0L);SET(CURLOPT_PROXY,"");SET(CURLOPT_NOPROXY,"*");
    SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_SSL_VERIFYHOST,2L);SET(CURLOPT_SSLVERSION,(long)CURL_SSLVERSION_TLSv1_2);
    SET(CURLOPT_HTTP_VERSION,(long)CURL_HTTP_VERSION_1_1);SET(CURLOPT_NETRC,(long)CURL_NETRC_IGNORED);
    SET(CURLOPT_IPRESOLVE,(long)CURL_IPRESOLVE_V4);SET(CURLOPT_FRESH_CONNECT,1L);SET(CURLOPT_FORBID_REUSE,1L);
    SET(CURLOPT_NOSIGNAL,1L);
    SET(CURLOPT_VERBOSE,0L);SET(CURLOPT_USERAGENT,"videoroll/0.1");
    SET(CURLOPT_OPENSOCKETFUNCTION,pinned_socket);SET(CURLOPT_OPENSOCKETDATA,out);
    SET(CURLOPT_PREREQFUNCTION,prereq);SET(CURLOPT_PREREQDATA,out);
    SET(CURLOPT_NOPROGRESS,0L);SET(CURLOPT_XFERINFOFUNCTION,progress);SET(CURLOPT_XFERINFODATA,out);
    SET(CURLOPT_WRITEFUNCTION,collect);SET(CURLOPT_WRITEDATA,out);SET(CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)out->cap);
    if(partition){SET(CURLOPT_HTTPGET,1L);SET(CURLOPT_COOKIE,cookie->s);}
    else{SET(CURLOPT_HTTPHEADER,headers);SET(CURLOPT_POST,1L);SET(CURLOPT_POSTFIELDS,request);
         SET(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)request_n);}
    int64_t remaining=remaining_ms(budget);
    if(!remaining)goto done;
    bool deadline_limited=remaining<=timeout;
    if(deadline_limited)timeout=(long)remaining;
    SET(CURLOPT_TIMEOUT_MS,timeout);SET(CURLOPT_CONNECTTIMEOUT_MS,timeout);
#undef SET
    int64_t before=monotonic_ms();if(before<0||!running(budget))goto done;
    CURLcode rc=curl_easy_perform(easy);
    int64_t after=monotonic_ms();
    if(after<before||!running(budget)||out->rejected||!out->opened||
       rc==CURLE_ABORTED_BY_CALLBACK||rc==CURLE_OUT_OF_MEMORY||rc==CURLE_FAILED_INIT||
       (deadline_limited&&rc==CURLE_OPERATION_TIMEDOUT))goto done;
    char *peer=NULL,*effective=NULL;long port=0;struct in_addr actual;
    if(!out->peer_verified||curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&code)!=CURLE_OK||code<0||code>599||
       curl_easy_getinfo(easy,CURLINFO_PRIMARY_IP,&peer)!=CURLE_OK||!peer||
       inet_pton(AF_INET,peer,&actual)!=1||actual.s_addr!=origin->pin.s_addr||
       curl_easy_getinfo(easy,CURLINFO_PRIMARY_PORT,&port)!=CURLE_OK||port!=443||
       curl_easy_getinfo(easy,CURLINFO_EFFECTIVE_URL,&effective)!=CURLE_OK||!effective||strcmp(effective,target))goto done;
    result->status=code;result->elapsed_ms=(uint64_t)(after-before);
    if(out->overflow||rc==CURLE_FILESIZE_EXCEEDED){
        result->outcome=VR_MODEL_OVERSIZED;result->oversized_declared=rc==CURLE_FILESIZE_EXCEEDED;
    }else if(rc!=CURLE_OK){
        /* Whitelist observed connection/send/read terminal failures. Local
         * setup, unexpected callback and configuration errors are not
         * invented as provider outcomes or usage. */
        switch(rc){
            case CURLE_COULDNT_CONNECT:case CURLE_OPERATION_TIMEDOUT:
            case CURLE_SEND_ERROR:case CURLE_SSL_CONNECT_ERROR:case CURLE_PEER_FAILED_VERIFICATION:
                result->outcome=VR_MODEL_TRANSPORT_ERROR;break;
            case CURLE_RECV_ERROR:case CURLE_PARTIAL_FILE:case CURLE_GOT_NOTHING:
                result->outcome=VR_MODEL_READ_ERROR;break;
            default:goto done;
        }
    }else if(code<200||code>=300)result->outcome=VR_MODEL_HTTP_ERROR;
    else result->outcome=VR_MODEL_SUCCESS;
    observed=true;
done:
    if(easy)curl_easy_cleanup(easy);
    /* libcurl also owns internal copies; future real transport needs
     * separately qualified memory/log/trace policy. These copies are ours. */
    for(struct curl_slist *h=headers;h;h=h->next)if(h->data)vr_crypto_clear(h->data,strlen(h->data));
    curl_slist_free_all(headers);curl_slist_free_all(pins);clear(&authorization);
    return observed;
}
static bool has_span(span v,span secret){
    return secret.n&&secret.n<=v.n&&memmem(v.s,v.n,secret.s,secret.n)!=NULL;
}
/* Credential reflection guard for all known literal cookie segments or API
 * key. JSON strings/keys decoded by parser; unknown encoded transformations
 * remain explicit qualification hold. Never forward partition credentials. */
typedef struct {span value[129];size_t n;} terms;
static bool cookie_terms(const bytes *cookie,terms *out){
    out->value[out->n++]=(span){cookie->s,cookie->n};
    size_t pos=0;
    while(pos<cookie->n){
        size_t end=pos;while(end<cookie->n&&cookie->s[end]!=';')++end;
        const char *eq=memchr(cookie->s+pos,'=',end-pos);
        if(eq){
            const char *s=eq+1;size_t n=(size_t)(cookie->s+end-s),start=0,trimmed=0;
            if(!vr_management_trim_unicode_space(s,n,&start,&trimmed))return false;
            if(trimmed){if(out->n>=129U)return false;out->value[out->n++]=(span){s+start,trimmed};}
        }
        pos=end+1U;
    }
    return true;
}
/* Separation must hold before either credential can cross a socket.
 * Check literal decoded values in both directions: an entire key may be
 * embedded in a Cookie, or a Cookie component may be embedded in a key. */
static bool credentials_disjoint(const terms *cookie,span key){
    if(!key.n)return true;
    for(size_t i=0;i<cookie->n;++i)
        if(has_span(cookie->value[i],key)||has_span(key,cookie->value[i]))return false;
    return true;
}
static bool no_reflection(yyjson_val *v,const terms *t,unsigned depth){
    if(yyjson_is_str(v)){
        span text={yyjson_get_str(v),yyjson_get_len(v)};
        for(size_t i=0;i<t->n;++i)if(has_span(text,t->value[i]))return false;
    }
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*value;size_t i,n;
        yyjson_obj_foreach(v,i,n,k,value)if(!no_reflection(k,t,depth+1U)||!no_reflection(value,t,depth+1U))return false;
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *value;size_t i,n;yyjson_arr_foreach(v,i,n,value)if(!no_reflection(value,t,depth+1U))return false;
    }
    return true;
}
static bool safe_json(const char *raw,size_t n,const terms *t){
    yyjson_doc *d=raw&&n?yyjson_read(raw,n,0U):NULL;
    bool ok=d&&no_reflection(yyjson_doc_get_root(d),t,0U);yyjson_doc_free(d);return ok;
}
static bool enough_text(const snapshot *s,const input *in){
    const bytes *v=s->summary.n?&s->summary:&in->text;size_t start,n;
    return v->s&&vr_management_trim_unicode_space(v->s,v->n,&start,&n)&&n;
}
#endif

#if defined(VR_BILI_RECOMMEND_QUALIFIED_SOURCE)
/* Only private callers select owned or legacy DB mechanism; this is not an
 * ingress authority. Fixed pin/model identity and independent source gate
 * still cover both. Owned path cannot fall through to synchronous DB usage. */
static int recommend_core(vr_db_pool *db,const char *body,size_t length,
    const recommend_budget *budget,bool bounded,vr_model_usage_queue *usage,
    char **response,bool *plain_error,vr_error *error){
    if(!db||!response||!plain_error||!error)return 500;
    vr_error_clear(error);
    pinned_origin partition={0},model={0};
    if(!fixed_origins(&partition,&model))return fail(error,501,"recommendation fixed origins are not qualified");
    if(!running(budget))return interrupted(error);
    input in={0};snapshot s={0};vr_model_provider p={0};bytes cookie={0};capture part={0},chat={0};
    char *request=NULL;vr_bili_type_context *ctx=NULL;vr_model_result pr={0},mr={0};
    int status=parse_input(body,length,&in,plain_error,error);
    if(status!=200)goto done;
    if(!running(budget)){status=interrupted(error);goto done;}
    /* Original Cookie prerequisite first, no default startup credential. */
    if(bounded){status=read_owned_cookie(db,budget,&cookie,error);if(status!=200)goto done;}
    else if(!vr_bilibili_cookie_header(db,&cookie.s,&cookie.n,error)){status=status_for(error);goto done;}
    if(!running(budget)){status=interrupted(error);goto done;}
    if(!cookie.n){status=fail(error,400,"bilibili cookie is not set");goto done;}
    clear(&cookie);
    status=snapshot_read(db,&in,&s,&p,budget,bounded,error);
    if(status!=200)goto done;
    if(!enough_text(&s,&in)){status=fail(error,400,"missing text (and no task summary found)");goto done;}
    if(!running(budget)){status=interrupted(error);goto done;}
    /* Original Bili metadata read resolves stored Cookie again after source
       text/provider preparation; no external fallback or test origin. */
    if(bounded){status=read_owned_cookie(db,budget,&cookie,error);if(status!=200)goto done;}
    else if(!vr_bilibili_cookie_header(db,&cookie.s,&cookie.n,error)){status=status_for(error);goto done;}
    if(!running(budget)){status=interrupted(error);goto done;}
    if(!cookie.n){status=fail(error,400,"Bilibili Cookie is missing");goto done;}
    terms cookie_guard={0},key_guard={0};
    span api_key={p.api_key,p.api_key_length};
    if(!cookie_terms(&cookie,&cookie_guard)||!credentials_disjoint(&cookie_guard,api_key)){
        status=fail(error,501,"recommendation credential separation not qualified");goto done;
    }
    if(api_key.n)key_guard.value[key_guard.n++]=api_key;
    if(!pinned_fetch(true,&partition,&cookie,NULL,NULL,0U,budget,&part,&pr,error)){
        status=fail(error,501,"Bilibili partition transport not qualified or locally interrupted");goto done;
    }
    if(pr.outcome!=VR_MODEL_SUCCESS){status=fail(error,502,"Bilibili metadata service rejected the request");goto done;}
    if(!safe_json(part.body.s,part.body.n,&cookie_guard)){
        status=fail(error,502,"Bilibili partition response is not qualified");goto done;
    }
    vr_bili_type_model resolved={p.model,p.api_type,p.fast_mode,p.reasoning_effort,p.max_output_tokens!=0,p.max_output_tokens};
    if(!vr_bili_type_prepare(part.body.s,part.body.n,s.summary.s,s.summary.n,in.text.s,in.text.n,&resolved,&ctx,&request,error)){
        status=status_for(error);goto done;
    }
    size_t request_n=request?strlen(request):0U;
    if(!request_n||!safe_json(request,request_n,&cookie_guard)||!safe_json(request,request_n,&key_guard)||
       (p.api_key_length&&(has_span((span){p.model,strlen(p.model)},key_guard.value[0])||
        has_span((span){p.endpoint,strlen(p.endpoint)},key_guard.value[0])))){
        status=fail(error,501,"recommendation request is not qualified");goto done;
    }
    /* A future typed event must not retain even known literal credential
     * overlap in its labels. Evaluate while both credential terms still
     * live; the queue never sees either credential or a Cookie-derived
     * field. Unqualified accounting drops without changing model result. */
    bool usage_labels=usage&&bounded&&credentials_disjoint(&cookie_guard,(span){p.endpoint,strlen(p.endpoint)})&&
        credentials_disjoint(&cookie_guard,(span){model.host,strlen(model.host)})&&
        credentials_disjoint(&cookie_guard,(span){p.model,strlen(p.model)})&&
        credentials_disjoint(&cookie_guard,(span){in.task,strlen(in.task)})&&
        credentials_disjoint(&key_guard,(span){p.endpoint,strlen(p.endpoint)})&&
        credentials_disjoint(&key_guard,(span){model.host,strlen(model.host)})&&
        credentials_disjoint(&key_guard,(span){p.model,strlen(p.model)})&&
        credentials_disjoint(&key_guard,(span){in.task,strlen(in.task)});
    clear(&cookie);capture_clear(&part); /* no Bili credential at model transport */
    if(!pinned_fetch(false,&model,NULL,&p,request,request_n,budget,&chat,&mr,error)){
        status=fail(error,501,"model transport not qualified or locally interrupted");goto done;
    }
    if(mr.outcome==VR_MODEL_SUCCESS&&!vr_model_decode_chat(chat.body.s,chat.body.n,false,MODEL_CAP,&mr.envelope,error)){
        if(error->code==VR_ERROR_OUT_OF_MEMORY){status=500;goto done;}
        mr.outcome=VR_MODEL_INVALID_JSON;
    }
    if(!running(budget)){status=interrupted(error);goto done;}
    /* Only observed terminal fixed-pin attempts are recorded, never local
       setup/cancel/pin failure. Original best-effort single attempt. */
    if(!bounded){
        vr_error ignored;vr_error_clear(&ignored);
        (void)vr_model_usage_record(db,p.endpoint,p.model,"bilibili_type_recommend",
            in.task[0]?in.task:NULL,&mr,&ignored);
    }else if(usage_labels){
        vr_error ignored;vr_error_clear(&ignored);
        vr_model_usage_capture *event=NULL;
        /* Actual observed terminal receipt only; capture extracts immutable
         * nonsecret labels/counters, not the envelope, prompt or credential.
         * No blocking SQL, no retry, no receipt synthesized from capture.
         * Cancel/expiry during capture drops the event before enqueue. */
        if(vr_model_usage_recommend_capture(p.endpoint,p.model,in.task[0]?in.task:NULL,&mr,&event,&ignored)&&
           running(budget))
            (void)vr_model_usage_queue_try_enqueue(usage,&event);
        vr_model_usage_capture_free(&event);
    }
    if(!running(budget)){status=interrupted(error);goto done;}
    const char *content=NULL;size_t n=0;bool available=mr.outcome==VR_MODEL_SUCCESS;
    if(available&&mr.envelope){
        yyjson_val *root=yyjson_doc_get_root(mr.envelope);
        yyjson_val *value=yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(root,"choices"),0),"message"),"content");
        if(yyjson_is_str(value)){content=yyjson_get_str(value);n=yyjson_get_len(value);}
    }
    if(!vr_bili_type_choose(ctx,available,content,n,response,error)){status=500;goto done;}
    if(!*response||!safe_json(*response,strlen(*response),&key_guard)){
        status=fail(error,502,"AI recommendation response is not qualified");goto done;
    }
    status=200;
done:
    if(!running(budget))status=interrupted(error);
    yyjson_doc_free(mr.envelope);
    if(request){vr_crypto_clear(request,strlen(request));free(request);}
    vr_bili_type_context_free(ctx);vr_model_provider_clear(&p);
    clear(&cookie);clear(&in.text);snapshot_clear(&s);capture_clear(&part);capture_clear(&chat);
    if(status!=200){free(*response);*response=NULL;}
    return status;
}
#endif

#if defined(VR_BILI_RECOMMEND_H1_PRIVATE_VARIANT) && !defined(VR_BILI_RECOMMEND_QUALIFIED_SOURCE)
#error Private H1 core requires all fixed transport inputs
#endif
#if !defined(VR_BILI_RECOMMEND_H1_PRIVATE_VARIANT)
int vr_bili_recommend_trusted(vr_db_pool *db,const char *body,size_t length,
    const atomic_bool *cancel,const atomic_bool *stopping,char **response,bool *plain_error,vr_error *error){
    if(response)*response=NULL;
    if(plain_error)*plain_error=false;
#if !defined(VR_BILI_RECOMMEND_QUALIFIED_SOURCE)
    (void)db;(void)body;(void)length;(void)cancel;(void)stopping;
    return fail(error,501,"trusted Bilibili recommendation transport is not qualified");
#else
    int64_t now=monotonic_ms();
    if(now<0||now>INT64_MAX-180000)return interrupted(error);
    const recommend_budget budget={cancel,stopping,now+180000};
    return recommend_core(db,body,length,&budget,false,NULL,response,plain_error,error);
#endif
}
#endif
#if defined(VR_BILI_RECOMMEND_H1_PRIVATE_VARIANT)
int vr_h1_recommend_fixed_core(vr_db_pool *db,const char *body,size_t length,
#else
int vr_bili_recommend_owned_deadline_with_usage(vr_db_pool *db,const char *body,size_t length,
#endif
    const atomic_bool *cancel,const atomic_bool *stopping,int64_t deadline_ms,
    vr_model_usage_queue *usage,char **response,bool *plain_error,vr_error *error){
    if(!response||*response||!plain_error||!error)return 500;
    *plain_error=false;
#if !defined(VR_BILI_RECOMMEND_QUALIFIED_SOURCE)
    (void)db;(void)body;(void)length;(void)cancel;(void)stopping;(void)deadline_ms;(void)usage;
    return fail(error,501,"trusted Bilibili recommendation transport is not qualified");
#else
    const recommend_budget budget={cancel,stopping,deadline_ms};
    if(!running(&budget))return interrupted(error);
    return recommend_core(db,body,length,&budget,true,usage,response,plain_error,error);
#endif
}

#if !defined(VR_BILI_RECOMMEND_H1_PRIVATE_VARIANT)
int vr_bili_recommend_owned_deadline(vr_db_pool *db,const char *body,size_t length,
    const atomic_bool *cancel,const atomic_bool *stopping,int64_t deadline_ms,
    char **response,bool *plain_error,vr_error *error){
    return vr_bili_recommend_owned_deadline_with_usage(db,body,length,cancel,stopping,deadline_ms,
        NULL,response,plain_error,error);
}
#endif
