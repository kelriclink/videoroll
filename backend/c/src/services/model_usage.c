#define _POSIX_C_SOURCE 200809L
#include "videoroll/model_usage.h"
#include "videoroll/ai_usage.h"
#include "videoroll/curl_runtime.h"
#include <curl/curl.h>
#include <math.h>
#include <stdio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

static yyjson_val *last(yyjson_val *obj,const char *key){
    if(!yyjson_is_obj(obj))return NULL;
    yyjson_val *k,*v,*found=NULL;size_t i,n,len=strlen(key);
    yyjson_obj_foreach(obj,i,n,k,v){
        if(yyjson_get_len(k)==len&&!memcmp(yyjson_get_str(k),key,len))found=v;
    }
    return found;
}
static bool i64(yyjson_val *v,int64_t *value){
    if(!yyjson_is_int(v))return false;
    if(yyjson_is_uint(v)){
        uint64_t n=yyjson_get_uint(v);
        if(n>INT64_MAX)return false;
        *value=(int64_t)n;
    }else *value=yyjson_get_sint(v);
    return true;
}
static int32_t count(yyjson_val *usage,const char *primary,const char *alternate){
    int64_t n;
    /* A primary zero/negative is valid and must not fall back to alternate. */
    if(!i64(last(usage,primary),&n)&&(!alternate||!i64(last(usage,alternate),&n)))return 0;
    return n<=0?0:n>INT32_MAX?INT32_MAX:(int32_t)n;
}
vr_model_token_counts vr_model_usage_counts(yyjson_val *usage){
    vr_model_token_counts c={count(usage,"prompt_tokens","input_tokens"),
                             count(usage,"completion_tokens","output_tokens"),
                             count(usage,"total_tokens",NULL)};
    if(!c.total_tokens)c.total_tokens=c.input_tokens>INT32_MAX-c.output_tokens?INT32_MAX:c.input_tokens+c.output_tokens;
    return c;
}
static bool reported_count(yyjson_val *usage,const char *primary,const char *alternate,int32_t *result){
    yyjson_val *v=last(usage,primary);
    if(!yyjson_is_uint(v))v=last(usage,alternate);
    if(!yyjson_is_uint(v)||yyjson_get_uint(v)>INT32_MAX)return false;
    *result=(int32_t)yyjson_get_uint(v);return true;
}
static double ties_even(double value){
    double integral=floor(value),fraction=value-integral;
    if(fraction>0.5||(fraction==0.5&&fmod(integral,2.0)!=0.0))integral+=1.0;
    return integral;
}
bool vr_model_usage_estimated_cost(yyjson_val *pricing,const char *provider,const char *model,
                                   int32_t input,int32_t output,int64_t *cost){
    if(!provider||!model||!cost||input<0||output<0)return false;
    yyjson_val *models=last(pricing,"models");
    if(!yyjson_is_obj(models))return false;
    size_t pn=strlen(provider),mn=strlen(model);
    if(pn>SIZE_MAX-mn-2U)return false;
    char *qualified=malloc(pn+mn+2U);
    if(!qualified)return false;
    memcpy(qualified,provider,pn);qualified[pn]=':';memcpy(qualified+pn+1U,model,mn+1U);
    yyjson_val *rate=last(models,qualified);free(qualified);
    /* Null/malformed qualified entry suppresses generic fallback exactly. */
    if(!rate)rate=last(models,model);
    if(!yyjson_is_obj(rate))return false;
    yyjson_val *in=last(rate,"input_per_million_usd"),*out=last(rate,"output_per_million_usd");
    if(!yyjson_is_num(in)||!yyjson_is_num(out))return false;
    double a=yyjson_get_num(in),b=yyjson_get_num(out);
    if(!isfinite(a)||!isfinite(b)||a<0||b<0)return false;
    /* Separate multiply/add, matching Rust rather than fused rounding. */
    volatile double x=(double)input*a,y=(double)output*b;
    double raw=ties_even(x+y);
    if(!isfinite(raw)||raw<0||raw>0x1p63)return false;
    *cost=raw>=0x1p63?INT64_MAX:(int64_t)raw;return true;
}
bool vr_model_usage_reported_cost(yyjson_val *pricing,const char *provider,const char *model,
                                  yyjson_val *usage,uint64_t *cost){
    int32_t in,out;int64_t amount;
    if(!cost||!reported_count(usage,"prompt_tokens","input_tokens",&in)||
       !reported_count(usage,"completion_tokens","output_tokens",&out)||
       !vr_model_usage_estimated_cost(pricing,provider,model,in,out,&amount))return false;
    *cost=(uint64_t)amount;return true;
}
static char *take_chars(const char *s,size_t max){
    if(!s)return NULL;
    size_t n=strlen(s);
    if(n>INT32_MAX)return NULL;
    int32_t i=0;size_t count=0,limit=0;
    while(i<(int32_t)n){
        UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0)return NULL;
        if(count<max){limit=(size_t)i;count++;}
    }
    return strndup(s,limit);
}
static char *provider_name(const char *endpoint,vr_error *error){
    if(!vr_curl_runtime_init(error))return NULL;
    CURLU *url=curl_url();char *host=NULL,*name=NULL;
    if(!url)return NULL;
    if(curl_url_set(url,CURLUPART_URL,endpoint,CURLU_NON_SUPPORT_SCHEME)!=CURLUE_OK)goto done;
    (void)curl_url_get(url,CURLUPART_HOST,&host,CURLU_PUNYCODE);
    if(host){
        for(char *p=host;*p;p++)if(*p>='A'&&*p<='Z')*p=(char)(*p-'A'+'a');
        size_t n=strlen(host);
        if(strstr(host,"cerebras"))name=strdup("cerebras");
        else if((n>=10U&&!strcmp(host+n-10U,"openai.com"))||!n)name=strdup("openai");
        else name=take_chars(host,64U);
    }else name=strdup("openai");
done:
    curl_free(host);curl_url_cleanup(url);return name;
}
static const char *error_type(vr_model_outcome outcome){
    switch(outcome){
    case VR_MODEL_TRANSPORT_ERROR:return "TransportError";
    case VR_MODEL_HTTP_ERROR:return "HttpError";
    case VR_MODEL_OVERSIZED:return "OversizedResponse";
    case VR_MODEL_READ_ERROR:return "ResponseReadError";
    case VR_MODEL_INVALID_JSON:return "InvalidResponseJson";
    default:return NULL;
    }
}
/* Immutable typed metadata after transport. The original untruncated
 * model is needed only for Rust pricing lookup; persisted labels use the
 * same existing Unicode truncation. No yyjson pointer or URL is retained. */
struct vr_model_usage_capture {
    char *provider,*model_label,*pricing_model,*operation_label,*task;
    vr_model_outcome outcome;
    long status;
    uint32_t latency;
    vr_model_token_counts counts;
    bool translation,valid;
};
void vr_model_usage_capture_free(vr_model_usage_capture **owned){
    if(!owned||!*owned)return;
    vr_model_usage_capture *c=*owned;*owned=NULL;
    free(c->provider);free(c->model_label);free(c->pricing_model);
    free(c->operation_label);free(c->task);free(c);
}
static bool capture_result(const char *endpoint,const char *model,const char *operation,
    const char *task,const vr_model_result *result,vr_model_usage_capture **out,vr_error *e){
    if(!out||*out||!endpoint||!model||!operation||!result||result->status<0||result->status>599||
       (result->outcome!=VR_MODEL_SUCCESS&&!error_type(result->outcome))){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"model usage attempt is not recordable");return false;
    }
    vr_model_usage_capture *c=calloc(1,sizeof(*c));
    if(!c){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"unable to capture model usage");return false;}
    c->provider=provider_name(endpoint,e);
    c->model_label=take_chars(model,255U);
    c->pricing_model=strdup(model);
    c->operation_label=take_chars(operation,96U);
    if(task)c->task=strdup(task);
    if(!c->provider||!c->model_label||!c->pricing_model||!c->operation_label||(task&&!c->task)){
        vr_model_usage_capture_free(&c);
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid model usage labels");return false;
    }
    c->outcome=result->outcome;c->status=result->status;
    c->latency=(uint32_t)(result->elapsed_ms>INT32_MAX?INT32_MAX:result->elapsed_ms);
    yyjson_val *usage=c->outcome==VR_MODEL_SUCCESS&&result->envelope?
        last(yyjson_doc_get_root(result->envelope),"usage"):NULL;
    c->counts=vr_model_usage_counts(usage);
    *out=c;return true;
}
static bool persist_capture(vr_db_pool *database,const vr_model_usage_capture *c,vr_error *e){
    if(!database||!c){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid model usage sink");return false;}
    char *pricing_json=NULL;size_t pricing_len=0;yyjson_doc *pricing=NULL;
    vr_error ignored;vr_error_clear(&ignored);
    if(vr_ai_usage_pricing_json(database,&pricing_json,&pricing_len,&ignored)&&pricing_len<=4U*1024U*1024U)
        pricing=yyjson_read(pricing_json,pricing_len,0);
    free(pricing_json);
    int64_t cost=0;
    bool priced=pricing&&vr_model_usage_estimated_cost(yyjson_doc_get_root(pricing),
        c->provider,c->pricing_model,c->counts.input_tokens,c->counts.output_tokens,&cost);
    yyjson_doc_free(pricing);
    char status[16],in[16],out[16],total[16],latency[16],price[32];
    (void)snprintf(status,sizeof(status),"%ld",c->status);
    (void)snprintf(in,sizeof(in),"%d",(int)c->counts.input_tokens);
    (void)snprintf(out,sizeof(out),"%d",(int)c->counts.output_tokens);
    (void)snprintf(total,sizeof(total),"%d",(int)c->counts.total_tokens);
    (void)snprintf(latency,sizeof(latency),"%u",(unsigned)c->latency);
    (void)snprintf(price,sizeof(price),"%lld",(long long)cost);
    const char *failure=error_type(c->outcome);
    char detail[224];
    const char *message=failure?"model HTTP/transport/response failure":NULL;
    if(c->translation&&(!c->valid||failure)){
        if(!failure)failure="InvalidTranslation";
        bool transport=c->status>=100&&c->outcome!=VR_MODEL_TRANSPORT_ERROR&&c->outcome!=VR_MODEL_READ_ERROR;
        bool retry=c->outcome!=VR_MODEL_HTTP_ERROR||c->status==408||c->status==429||c->status>=500;
        snprintf(detail,sizeof(detail),"{\"transport_success\":%s,\"response_valid\":%s,"
            "\"translation_valid\":false,\"failure_reason\":\"%s\",\"retry_required\":%s}",
            transport?"true":"false",c->outcome==VR_MODEL_SUCCESS?"true":"false",failure,retry?"true":"false");
        message=detail;
    }
    const char *params[]={c->task,c->provider,c->model_label,c->operation_label,
        !failure?"true":"false",c->status?status:NULL,in,out,total,latency,
        priced?price:NULL,failure,message};
    static const char sql[]=
        "INSERT INTO ai_usage_events(id,task_id,provider,model,operation,success,status_code,input_tokens,output_tokens,total_tokens,"
        "latency_ms,estimated_cost_microusd,error_type,error_message) VALUES(gen_random_uuid(),$1::uuid,$2,$3,$4,$5::boolean,$6::integer,"
        "$7::integer,$8::integer,$9::integer,$10::integer,$11::bigint,$12,$13)";
    vr_db_result *written=NULL;
    bool ok=vr_db_query_params(database,sql,13,params,&written,e);
    vr_db_result_free(written);return ok;
}
bool vr_model_usage_record(vr_db_pool *database,const char *endpoint,const char *model,
                           const char *operation,const char *task_id,const vr_model_result *result,
                           vr_error *e){
    vr_model_usage_capture *capture=NULL;
    if(!database){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"model usage attempt is not recordable");return false;}
    if(!capture_result(endpoint,model,operation,task_id,result,&capture,e))return false;
    bool ok=persist_capture(database,capture,e);
    vr_model_usage_capture_free(&capture);return ok;
}

bool vr_model_translation_usage(vr_db_pool *db,const char *endpoint,const char *model,
    const char *operation,const char *task,const vr_model_result *result,bool valid,vr_error *e){
    vr_model_usage_capture *capture=NULL;
    if(!db||!capture_result(endpoint,model,operation,task,result,&capture,e))return false;
    capture->translation=true;capture->valid=valid;
    bool ok=persist_capture(db,capture,e);
    vr_model_usage_capture_free(&capture);return ok;
}
static bool usage_task(const char *task){
    if(!task)return true;
    if(strnlen(task,37U)!=36U)return false;
    for(size_t i=0;i<36U;i++){
        unsigned char ch=(unsigned char)task[i];
        if(i==8U||i==13U||i==18U||i==23U){if(ch!='-')return false;}
        else if(!((ch>='0'&&ch<='9')||(ch>='a'&&ch<='f')))return false;
    }
    return true;
}
bool vr_model_usage_recommend_capture(const char *endpoint,const char *model,
    const char *task,const vr_model_result *result,vr_model_usage_capture **out,vr_error *e){
    /* Narrow bounded caller path, consistent with the H1 fixed-origin
     * operation. No event for local setup, interruption/cancel or a
     * missing terminal observation; actual observed transport errors
     * (including a provider-side timeout) retain the original policy.
     * Successful JSON without usage keeps original zero-count behavior,
     * not a fabricated token report. */
    if(!endpoint||strnlen(endpoint,8193U)>8192U||!model||strnlen(model,4097U)>4096U||
       !usage_task(task)||!result||(result->outcome==VR_MODEL_SUCCESS&&
         (!result->envelope||result->status<200||result->status>=300))||
       (result->outcome==VR_MODEL_INVALID_JSON&&(result->status<200||result->status>=300))||
       (result->outcome==VR_MODEL_HTTP_ERROR&&
         (result->status<100||(result->status>=200&&result->status<300)))||
       (result->outcome!=VR_MODEL_SUCCESS&&!error_type(result->outcome))){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"recommendation usage receipt not qualified");return false;
    }
    return capture_result(endpoint,model,"bilibili_type_recommend",task,result,out,e);
}

#define USAGE_QUEUE_CAP 64U
struct vr_model_usage_queue {
    pthread_mutex_t mutex;
    atomic_bool stopping;
    bool active;
    size_t head,count;
    vr_db_pool *database;
    vr_model_usage_capture *items[USAGE_QUEUE_CAP];
};
bool vr_model_usage_queue_create(vr_db_pool *db,vr_model_usage_queue **out,vr_error *e){
    if(!out||*out||!vr_db_pool_single_short_acquire(db,3U)){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"private usage pool not qualified");return false;
    }
    vr_model_usage_queue *q=calloc(1,sizeof(*q));
    if(!q){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate usage queue");return false;}
    if(pthread_mutex_init(&q->mutex,NULL)!=0){
        free(q);vr_error_set(e,VR_ERROR_INTERNAL,"unable to initialize usage queue");return false;
    }
    atomic_init(&q->stopping,false);q->database=db;*out=q;return true;
}
bool vr_model_usage_queue_try_enqueue(vr_model_usage_queue *q,vr_model_usage_capture **owned){
    if(!owned||!*owned)return false;
    bool stored=false;
    if(q&&!atomic_load(&q->stopping)&&pthread_mutex_trylock(&q->mutex)==0){
        if(!atomic_load(&q->stopping)&&q->count<USAGE_QUEUE_CAP){
            size_t tail=(q->head+q->count)%USAGE_QUEUE_CAP;
            q->items[tail]=*owned;*owned=NULL;++q->count;stored=true;
        }
        (void)pthread_mutex_unlock(&q->mutex);
    }
    vr_model_usage_capture_free(owned);return stored;
}
vr_model_usage_drain_result vr_model_usage_queue_drain_one(vr_model_usage_queue *q,vr_error *e){
    if(!q||atomic_load(&q->stopping))return VR_MODEL_USAGE_DRAIN_STOPPED;
    if(pthread_mutex_trylock(&q->mutex)!=0)return VR_MODEL_USAGE_DRAIN_BUSY;
    vr_model_usage_capture *c=NULL;vr_model_usage_drain_result status;
    if(atomic_load(&q->stopping))status=VR_MODEL_USAGE_DRAIN_STOPPED;
    else if(q->active)status=VR_MODEL_USAGE_DRAIN_BUSY;
    else if(!q->count)status=VR_MODEL_USAGE_DRAIN_EMPTY;
    else{
        c=q->items[q->head];q->items[q->head]=NULL;
        q->head=(q->head+1U)%USAGE_QUEUE_CAP;--q->count;q->active=true;
        status=VR_MODEL_USAGE_DRAIN_DROPPED;
    }
    (void)pthread_mutex_unlock(&q->mutex);
    if(!c)return status;
    /* No retry: if stopped before entering persistence, drop the item.
     * A started legacy SQL write may still finish after stop. */
    if(!atomic_load(&q->stopping)&&persist_capture(q->database,c,e))
        status=VR_MODEL_USAGE_DRAIN_STORED;
    vr_model_usage_capture_free(&c);
    /* Consumer only, no request thread waits. Owner cannot free while
     * active, and must join this consumer before final destruction. */
    if(pthread_mutex_lock(&q->mutex)==0){
        q->active=false;(void)pthread_mutex_unlock(&q->mutex);
    }
    return status;
}
void vr_model_usage_queue_stop(vr_model_usage_queue *q){
    if(q)atomic_store(&q->stopping,true);
}
bool vr_model_usage_queue_destroy(vr_model_usage_queue **owned){
    if(!owned||!*owned)return false;
    vr_model_usage_queue *q=*owned;
    if(!atomic_load(&q->stopping)||pthread_mutex_trylock(&q->mutex)!=0)return false;
    if(q->active){(void)pthread_mutex_unlock(&q->mutex);return false;}
    /* External owner has excluded producers and confirmed worker exit. */
    for(size_t i=0;i<USAGE_QUEUE_CAP;i++)vr_model_usage_capture_free(&q->items[i]);
    q->count=0;
    if(pthread_mutex_unlock(&q->mutex)!=0||pthread_mutex_destroy(&q->mutex)!=0)return false;
    free(q);*owned=NULL;return true;
}
