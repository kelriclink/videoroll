#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_diagnostic_execution.h"
#include "videoroll/embedding_snapshot_execution.h"
#include "videoroll/local_embedding_execution.h"
#include <stdio.h>
#include "videoroll/subtitle_diagnostic_transport.h"
#include "videoroll/model_usage.h"
#include "videoroll/secret_compat.h"
#include "videoroll/management.h"
#include "videoroll/crypto.h"
#include <curl/curl.h>
#include <float.h>
#include <math.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unicode/utf8.h>

static bool fail(vr_error *e,vr_error_code code,const char *message){
    vr_error_set(e,code,"%s",message);return false;
}
#if defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
static bool alive(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool wait_ms(unsigned ms,const atomic_bool *cancel){
    int64_t now=now_ms();if(now<0)return false;
    int64_t until=now+(int64_t)ms;
    while(alive(cancel)){
        now=now_ms();if(now<0)return false;if(now>=until)return true;
        const struct timespec pause={.tv_nsec=10000000L};(void)nanosleep(&pause,NULL);
    }
    return false;
}
/* One best-effort receipt, separate from provider waits. Never retry an
 * uncertain insert; response validation cannot retroactively fail usage. */
static void usage(vr_db_pool *db,pthread_mutex_t *lane,const vr_translate_test_plan *p,
                  const vr_subtitle_diagnostic_result *r,const atomic_bool *cancel){
    if(!db||!lane||!r->attempted||r->model.outcome==VR_MODEL_LOCAL_ERROR||
       r->model.outcome==VR_MODEL_CANCELED)return;
    int64_t start=now_ms();if(start<0)return;
    while(alive(cancel)){
        int rc=pthread_mutex_trylock(lane);
        if(!rc){
            vr_error ignored={0};
            (void)vr_model_usage_record(db,p->provider.endpoint,p->provider.model,p->operation,NULL,&r->model,&ignored);
            (void)pthread_mutex_unlock(lane);return;
        }
        int64_t now=now_ms();if(rc!=EBUSY||now<start||now-start>=3000)return;
        if(!wait_ms(10U,cancel))return;
    }
}
static const char *http_reason(long status){
    switch(status){
    case 301:return "Moved Permanently";case 302:return "Found";case 307:return "Temporary Redirect";
    case 308:return "Permanent Redirect";case 400:return "Bad Request";case 401:return "Unauthorized";
    case 403:return "Forbidden";case 404:return "Not Found";case 408:return "Request Timeout";
    case 413:return "Payload Too Large";case 422:return "Unprocessable Entity";case 429:return "Too Many Requests";
    case 500:return "Internal Server Error";case 502:return "Bad Gateway";case 503:return "Service Unavailable";
    case 504:return "Gateway Timeout";default:return "<unknown status code>";
    }
}
static bool translate_error(const vr_model_result *r,vr_error *e){
    if(r->outcome==VR_MODEL_HTTP_ERROR){
        if(r->rejection==VR_MODEL_REJECT_CONTEXT)return fail(e,VR_ERROR_UNAVAILABLE,
            "translation prompt exceeds context budget: provider rejected context length");
        if(r->rejection==VR_MODEL_REJECT_THINKING)return fail(e,VR_ERROR_UNAVAILABLE,
            "OpenAI provider explicitly rejected enable_thinking");
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"translation test HTTP %ld %s",r->status,http_reason(r->status));return false;
    }
    if(r->outcome==VR_MODEL_OVERSIZED)return fail(e,VR_ERROR_UNAVAILABLE,
        r->oversized_declared?"translation test response too large":"translation test response exceeds budget");
    if(r->outcome==VR_MODEL_INVALID_JSON)return fail(e,VR_ERROR_UNAVAILABLE,"translation test response JSON invalid");
    return fail(e,VR_ERROR_UNAVAILABLE,"upstream temporarily unavailable");
}
typedef struct {
    char *provider,*model,*key,*endpoint,*model_dir,*device;
    size_t key_n,dimensions;
    double timeout;
    bool held_key_origin;
} embedding_settings;
static void embedding_clear(embedding_settings *s){
    free(s->provider);free(s->model);free(s->endpoint);free(s->model_dir);free(s->device);
    vr_secret_compat_free(s->key,s->key_n);memset(s,0,sizeof(*s));
}
static bool replace(char **out,const char *s){
    char *copy=strdup(s);if(!copy)return false;
    free(*out);*out=copy;return true;
}
static char *trimmed(const char *s,size_t n,bool lower){
    size_t at=0,len=0;
    if(!s||memchr(s,0,n)||!vr_management_trim_unicode_space(s,n,&at,&len))return NULL;
    char *p=strndup(s+at,len);if(!p)return NULL;
    if(lower)for(size_t i=0;i<len;++i)if(p[i]>='A'&&p[i]<='Z')p[i]=(char)(p[i]-'A'+'a');
    return p;
}
static bool counted(const char *s,size_t max){
    size_t n=strlen(s),count=0;if(n>(size_t)INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT((const uint8_t *)s,i,(int32_t)n,cp);
        if(cp<0||++count>max)return false;}
    return true;
}
static const char *stored_string(yyjson_val *o,const char *key,const char *fallback){
    yyjson_val *v=yyjson_obj_get(o,key);const char *s=yyjson_get_str(v);
    if(!s||!yyjson_get_len(v))return fallback;
    return strlen(s)==yyjson_get_len(v)?s:NULL;
}
static bool set_secret(embedding_settings *s,const char *v,size_t n){
    char *p=malloc(n+1U);if(!p)return false;
    memcpy(p,v,n);p[n]=0;vr_secret_compat_free(s->key,s->key_n);s->key=p;s->key_n=n;return true;
}
/* Rust embedding endpoint shapes the path after URL authority validation.
 * ASCII normal URL subset only: never broaden B85 public destination gate.
 * HTTP loopback can be parsed for typed precedence but wire remains held. */
static char *embedding_endpoint(const char *base,vr_error *e){
    char *raw=trimmed(base,strlen(base),false);CURLU *u=NULL;
    char *url=NULL,*scheme=NULL,*host=NULL,*path=NULL,*part=NULL,*out=NULL;
    if(!raw)goto invalid;
    size_t n=strlen(raw);while(n&&raw[n-1]=='/')raw[--n]=0;
    if(n>2048U||!n)goto invalid;
    for(size_t i=0;i<n;i++){unsigned char ch=(unsigned char)raw[i];if(ch<=0x20U||ch>=0x7fU||ch=='\\')goto invalid;}
    if(!strstr(raw,"://")){
        url=malloc(n+9U);if(!url)goto oom;
        memcpy(url,"https://",8U);memcpy(url+8U,raw,n+1U);
    }else{url=strdup(raw);if(!url)goto oom;}
    u=curl_url();if(!u)goto oom;
    const char *authority=strstr(url,"://");
    if(!authority)goto invalid;
    authority+=3;
    if(strchr(url,'?')||strchr(url,'#')||memchr(authority,'@',strcspn(authority,"/"))){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"embedding URL must not contain credentials, query or fragment");goto done;}
    if(curl_url_set(u,CURLUPART_URL,url,CURLU_DISALLOW_USER)!=CURLUE_OK)goto invalid;
    if(curl_url_get(u,CURLUPART_SCHEME,&scheme,0)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_HOST,&host,0)!=CURLUE_OK||!*host)goto invalid;
    if(strcmp(scheme,"https")&&!(strcmp(scheme,"http")==0&&
       (!strcmp(host,"127.0.0.1")||!strcasecmp(host,"localhost")||!strcmp(host,"[::1]")))){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"embedding endpoint requires HTTPS or loopback");goto done;}
    if(curl_url_get(u,CURLUPART_PATH,&path,0)!=CURLUE_OK)goto invalid;
    n=strlen(path);while(n&&path[n-1]=='/')path[--n]=0;
    char adjusted[2080];
    if(n>=11U&&!memcmp(path+n-11U,"/embeddings",11U)){
        if(n>=sizeof(adjusted))goto invalid;
        memcpy(adjusted,path,n+1U);
    }else if(!n)memcpy(adjusted,"/v1/embeddings",15U);
    else {
        if(n+12U>sizeof(adjusted))goto invalid;
        memcpy(adjusted,path,n);memcpy(adjusted+n,"/embeddings",12U);
    }
    if(curl_url_set(u,CURLUPART_PATH,adjusted,0)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_URL,&part,CURLU_NO_DEFAULT_PORT)!=CURLUE_OK)goto invalid;
    out=strdup(part);if(!out)goto oom;
    goto done;
invalid:fail(e,VR_ERROR_INVALID_ARGUMENT,"embedding URL invalid");goto done;
oom:fail(e,VR_ERROR_OUT_OF_MEMORY,"embedding settings allocation failed");
done:free(raw);free(url);curl_free(scheme);curl_free(host);curl_free(path);curl_free(part);
    if(u)curl_url_cleanup(u);
    return out;
}
static bool embedding_load(const vr_embedding_test_input *in,yyjson_val *raw,
                           const char *env_key,embedding_settings *s,vr_error *e){
    memset(s,0,sizeof(*s));bool ok=false;
    const char *provider=stored_string(raw,"rag_embedding_provider","openai");
    const char *model=stored_string(raw,"rag_embedding_model","text-embedding-3-small");
    const char *dir=stored_string(raw,"rag_embedding_model_dir","/models/embeddings");
    const char *device=stored_string(raw,"rag_embedding_device","openvino:CPU");
    if(!provider||!model||!dir||!device)goto hold;
    s->provider=trimmed(provider,strlen(provider),true);s->model=trimmed(model,strlen(model),false);
    s->model_dir=strdup(dir);s->device=strdup(device);
    if(!s->provider||!s->model||!s->model_dir||!s->device)goto oom;
    yyjson_val *dim=yyjson_obj_get(raw,"rag_embedding_dimensions");
    uint64_t count=yyjson_is_uint(dim)?yyjson_get_uint(dim):0;
    if(yyjson_is_sint(dim)&&yyjson_get_sint(dim)>0)count=(uint64_t)yyjson_get_sint(dim);
    if(!count||count>INT64_MAX)count=1536U;
    s->dimensions=(size_t)(count>4096U?4096U:count);
    yyjson_val *openai=yyjson_obj_get(raw,"rag_embedding_openai");
    /* Original stored key decode/endpoint load precede all input overrides,
     * even where an override later changes provider/key/base. */
    if(strcmp(s->provider,"local")){
        yyjson_val *encoded=yyjson_obj_get(openai,"api_key_enc");
        const char *key=yyjson_get_str(encoded);
        if(!vr_secret_compat_decode(key?key:"",key?yyjson_get_len(encoded):0U,&s->key,&s->key_n,e))goto done;
        if(s->key_n>16384U||(s->key&&(memchr(s->key,'\r',s->key_n)||memchr(s->key,'\n',s->key_n)))){
            fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid stored translation token");goto done;
        }
        if(!s->key&&env_key){
            size_t off=0,n=0;
            if(!vr_management_trim_unicode_space(env_key,strlen(env_key),&off,&n))goto hold;
            if(n&&!set_secret(s,env_key,strlen(env_key)))goto oom;
        }
    }
    const char *base=stored_string(openai,"base_url","https://api.openai.com/v1");
    if(!base)goto hold;
    size_t off=0,base_n=0;
    if(!vr_management_trim_unicode_space(base,strlen(base),&off,&base_n))goto hold;
    if(!strcmp(s->provider,"local")||!base_n)base="https://api.openai.com/v1";
    s->endpoint=embedding_endpoint(base,e);if(!s->endpoint)goto done;
    yyjson_val *tv=yyjson_obj_get(openai,"timeout_seconds");
    double timeout=60.;
    if(yyjson_is_num(tv))timeout=yyjson_get_num(tv);
    else if(!tv||yyjson_is_null(tv)||(yyjson_is_str(tv)&&!yyjson_get_len(tv))){
        yyjson_val *top=yyjson_obj_get(raw,"rag_embedding_timeout_seconds");
        if(yyjson_is_num(top)&&yyjson_get_num(top)!=0.)timeout=yyjson_get_num(top);
    }
    /* raw top-level zero is a default; nested numeric zero clamps to 5.
     * Other present nested wrong types select the view default (60). */
    if(!isfinite(timeout))goto hold;
    s->timeout=timeout<5.?5.:timeout>600.?600.:timeout;

    if(in->provider){char *p=trimmed(in->provider,strlen(in->provider),true);
        if(!p)goto hold;
        free(s->provider);s->provider=p;}
    if(in->model){char *p=trimmed(in->model,strlen(in->model),false);
        if(!p)goto hold;
        if(!*p||!counted(p,512U)){free(p);fail(e,VR_ERROR_INVALID_ARGUMENT,"embedding model is invalid");goto done;}
        free(s->model);s->model=p;}
    if(in->api_key&&!set_secret(s,in->api_key,in->api_key_length))goto oom;
    if(in->base_url){
        char *p=embedding_endpoint(in->base_url,e);if(!p)goto done;
        /* Do not forward a stored/environment credential to an arbitrary
         * override destination. Even an altered path stays held unless the
         * caller explicitly supplies its own key. Preserve remaining Rust
         * validation precedence before enforcing this admission hold. */
        s->held_key_origin=!in->api_key&&strcmp(p,s->endpoint)!=0;
        free(s->endpoint);s->endpoint=p;
    }
    if(in->has_timeout){
        if(!isfinite(in->timeout_seconds)||in->timeout_seconds<1.||in->timeout_seconds>600.){
            fail(e,VR_ERROR_INVALID_ARGUMENT,"embedding timeout is invalid");goto done;}s->timeout=in->timeout_seconds;
    }
    if(in->has_dimensions){
        if(!in->dimensions||in->dimensions>4096U){
            fail(e,VR_ERROR_INVALID_ARGUMENT,"embedding dimensions must be 1..4096");goto done;}s->dimensions=in->dimensions;
    }
    if(in->model_dir&&!replace(&s->model_dir,in->model_dir))goto oom;
    if(in->device&&!replace(&s->device,in->device))goto oom;
    ok=true;goto done;
hold:fail(e,VR_ERROR_UNAVAILABLE,"embedding stored settings exceed qualified subset");goto done;
oom:fail(e,VR_ERROR_OUT_OF_MEMORY,"embedding settings allocation failed");
done:if(!ok)embedding_clear(s);return ok;
}
static bool embedding_vector(const embedding_settings *s,yyjson_val *root,vr_embedding_vector *out,vr_error *e){
    memset(out,0,sizeof(*out));
    yyjson_val *vector=yyjson_obj_get(yyjson_arr_get_first(yyjson_obj_get(root,"data")),"embedding");
    if(!yyjson_is_arr(vector))return fail(e,VR_ERROR_UNAVAILABLE,"embedding response missing data[0].embedding");
    yyjson_val *value;size_t i,n;
    yyjson_arr_foreach(vector,i,n,value){
        double v=yyjson_get_num(value);
        if(!yyjson_is_num(value)||!isfinite(v)||fabs(v)>(double)FLT_MAX){
            return fail(e,VR_ERROR_UNAVAILABLE,"embedding vector contains invalid values");
        }
        if(fabs(v)==(double)FLT_MAX)
            return fail(e,VR_ERROR_INVALID_CONFIGURATION,"embedding float boundary is not qualified");
        if(i<s->dimensions)out->values[i]=(float)v;
    }
    size_t dims=yyjson_arr_size(vector);
    if(dims!=s->dimensions){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"embedding dimension mismatch: expected %zu, got %zu",s->dimensions,dims);return false;
    }
    out->count=dims;return true;
}
static bool embedding_dto(const embedding_settings *s,size_t dims,yyjson_mut_doc **out,vr_error *e){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=d?yyjson_mut_obj(d):NULL;
    bool ok=obj&&yyjson_mut_obj_add_strcpy(d,obj,"provider",s->provider)&&
        yyjson_mut_obj_add_strcpy(d,obj,"model",s->model)&&yyjson_mut_obj_add_uint(d,obj,"dimensions",dims)&&
        yyjson_mut_obj_add_uint(d,obj,"expected_dimensions",s->dimensions)&&yyjson_mut_obj_add_bool(d,obj,"ok",true);
    if(!ok){yyjson_mut_doc_free(d);return fail(e,VR_ERROR_OUT_OF_MEMORY,"embedding response allocation failed");}
    yyjson_mut_doc_set_root(d,obj);*out=d;return true;
}
#endif
bool vr_translate_test_execute_snapshot(vr_db_pool *db,pthread_mutex_t *lane,
    const vr_translate_test_input *input,yyjson_val *settings,yyjson_val *profile,
    yyjson_val *catalog,const char *index_endpoint,const atomic_bool *cancel,
    yyjson_mut_doc **response,vr_error *e){
    if(!response||!e)return false;
    *response=NULL;
#if !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)db;(void)lane;(void)input;(void)settings;(void)profile;(void)catalog;(void)index_endpoint;(void)cancel;
    return fail(e,VR_ERROR_UNAVAILABLE,"subtitle provider execution is not qualified");
#else
    if(!db||!lane||!alive(cancel))return fail(e,VR_ERROR_UNAVAILABLE,"translation test interrupted");
    vr_translate_test_plan p={0};vr_subtitle_diagnostic_result r={0};bool ok=false;
    if(!vr_translate_test_prepare(input,settings,profile,catalog,index_endpoint,&p,e))goto done;
    /* A local endpoint remains explicitly held by transport; no fallback
     * to credentials-bearing arbitrary HTTP or a test-only catalog mock. */
    size_t n=0;char *body=yyjson_mut_write(p.body,0,&n);
    if(!body){fail(e,VR_ERROR_OUT_OF_MEMORY,"translation test payload allocation failed");goto done;}
    bool finished=vr_subtitle_diagnostic_https_post(p.provider.endpoint,p.provider.api_key,p.provider.api_key_length,
        body,n,p.user_agent,p.provider.timeout_seconds*1000U,256U*1024U,true,cancel,&r,e);
    vr_crypto_clear(body,n);free(body);
    /* Rust records every completed transport receipt before parsing assistant
     * content. Failed/uncertain telemetry is intentionally ignored. */
    usage(db,lane,&p,&r,cancel);
    if(!finished||!alive(cancel))goto done;
    if(r.model.outcome!=VR_MODEL_SUCCESS){translate_error(&r.model,e);goto done;}
    ok=vr_translate_test_response(input,p.index_translate,yyjson_doc_get_root(r.model.envelope),response,e);
done:vr_subtitle_diagnostic_result_clear(&r);vr_translate_test_plan_clear(&p);return ok;
#endif
}
#if defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
static vr_embed_exec_outcome embedding_remote(const embedding_settings *s,const char *text,size_t length,
        const atomic_bool *cancel,vr_embedding_vector *vector,vr_error *e){
    memset(vector,0,sizeof(*vector));
    if(!alive(cancel)||!text||!length||length>1024U*1024U){
        fail(e,VR_ERROR_UNAVAILABLE,"embedding text exceeds qualified subset or interrupted");return VR_EMBED_EXEC_HELD;
    }
    if(!strcmp(s->provider,"local")){
        if(strcasecmp(s->device,"openvino")&&strcasecmp(s->device,"openvino:cpu")&&
           strcasecmp(s->device,"openvino:gpu")&&strcasecmp(s->device,"openvino:gpu.0")&&strcasecmp(s->device,"openvino:gpu.1")){
            fail(e,VR_ERROR_INVALID_ARGUMENT,"local embedding requires an OpenVINO device");return VR_EMBED_EXEC_HELD;
        }
        return vr_local_embedding_execute(s->model_dir,s->model,s->device,s->timeout,s->dimensions,text,length,cancel,vector,e);
    }
    if(strcmp(s->provider,"openai")){fail(e,VR_ERROR_INVALID_ARGUMENT,"unknown embedding provider");return VR_EMBED_EXEC_FAILED;}
    if(!s->key||!s->key_n){fail(e,VR_ERROR_UNAVAILABLE,"OpenAI embedding API key is not set");return VR_EMBED_EXEC_FAILED;}
    if(s->held_key_origin){fail(e,VR_ERROR_UNAVAILABLE,"embedding credential destination override is held");return VR_EMBED_EXEC_HELD;}
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=d?yyjson_mut_obj(d):NULL;
    char *payload=NULL;size_t payload_n=0;
    if(obj&&yyjson_mut_obj_add_strcpy(d,obj,"model",s->model)&&
       yyjson_mut_obj_add_val(d,obj,"input",yyjson_mut_strncpy(d,text,length))&&
       yyjson_mut_obj_add_uint(d,obj,"dimensions",s->dimensions)){
        yyjson_mut_doc_set_root(d,obj);payload=yyjson_mut_write(d,0,&payload_n);
    }
    yyjson_mut_doc_free(d);
    if(!payload){fail(e,VR_ERROR_OUT_OF_MEMORY,"embedding request allocation failed");return VR_EMBED_EXEC_HELD;}
    vr_embed_exec_outcome outcome=VR_EMBED_EXEC_HELD;
    for(unsigned attempt=0;attempt<3U&&alive(cancel);++attempt){
        vr_subtitle_diagnostic_result r={0};
        bool finished=vr_subtitle_diagnostic_https_post(s->endpoint,s->key,s->key_n,payload,payload_n,NULL,
            (uint64_t)ceil(s->timeout*1000.),2U*1024U*1024U,false,cancel,&r,e);
        bool retry=false;
        if(!finished){vr_subtitle_diagnostic_result_clear(&r);outcome=VR_EMBED_EXEC_HELD;break;}
        outcome=VR_EMBED_EXEC_FAILED;
        switch(r.model.outcome){
        case VR_MODEL_SUCCESS:
            if(embedding_vector(s,yyjson_doc_get_root(r.model.envelope),vector,e))outcome=VR_EMBED_EXEC_OK;
            else if(e->code==VR_ERROR_INVALID_CONFIGURATION)outcome=VR_EMBED_EXEC_HELD;
            break;
        case VR_MODEL_TRANSPORT_ERROR:
            vr_error_set(e,VR_ERROR_UNAVAILABLE,"embedding transport failed: %s",r.timeout?"true":"false");
            retry=true;break;
        case VR_MODEL_HTTP_ERROR:
            vr_error_set(e,VR_ERROR_UNAVAILABLE,"embedding endpoint returned HTTP %ld",r.model.status);
            retry=r.model.status==429||(r.model.status>=500&&r.model.status<=599);break;
        case VR_MODEL_INVALID_JSON:case VR_MODEL_READ_ERROR:
            fail(e,VR_ERROR_UNAVAILABLE,"embedding endpoint returned malformed JSON");break;
        case VR_MODEL_OVERSIZED:
            fail(e,VR_ERROR_UNAVAILABLE,"embedding response exceeds qualified budget");outcome=VR_EMBED_EXEC_HELD;break;
        default:fail(e,VR_ERROR_UNAVAILABLE,"embedding request failed");outcome=VR_EMBED_EXEC_HELD;break;
        }
        vr_subtitle_diagnostic_result_clear(&r);
        if(!retry||attempt==2U||!wait_ms(250U*(attempt+1U),cancel))break;
    }
    if(!alive(cancel)){memset(vector,0,sizeof(*vector));fail(e,VR_ERROR_UNAVAILABLE,"embedding test interrupted");outcome=VR_EMBED_EXEC_HELD;}
    vr_crypto_clear(payload,payload_n);free(payload);return outcome;
}
struct vr_embedding_execution_snapshot {
    embedding_settings settings;
    char *model_key;
};
#else
struct vr_embedding_execution_snapshot { unsigned unused; };
#endif
bool vr_embedding_execution_open(yyjson_val *raw,const char *env_key,
    vr_embedding_execution_snapshot **out,vr_error *e){
    if(!out||!e)return false;
    *out=NULL;
#if !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)raw;(void)env_key;return fail(e,VR_ERROR_UNAVAILABLE,"subtitle provider execution is not qualified");
#else
    vr_embedding_execution_snapshot *p=calloc(1,sizeof(*p));if(!p)return fail(e,VR_ERROR_OUT_OF_MEMORY,"embedding snapshot allocation failed");
    vr_embedding_test_input empty={0};
    if(!embedding_load(&empty,raw,env_key,&p->settings,e)){free(p);return false;}
    size_t a=strlen(p->settings.provider),b=strlen(p->settings.model);
    if(a>1024U||b>4096U){vr_embedding_execution_close(p);return fail(e,VR_ERROR_UNAVAILABLE,"embedding model identity exceeds qualified bound");}
    p->model_key=malloc(a+b+2U);
    if(!p->model_key){vr_embedding_execution_close(p);return fail(e,VR_ERROR_OUT_OF_MEMORY,"embedding snapshot allocation failed");}
    (void)snprintf(p->model_key,a+b+2U,"%s:%s",p->settings.provider,p->settings.model);
    *out=p;return true;
#endif
}
void vr_embedding_execution_close(vr_embedding_execution_snapshot *p){
    if(!p)return;
#if defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    embedding_clear(&p->settings);free(p->model_key);
#endif
    free(p);
}
const char *vr_embedding_execution_provider(const vr_embedding_execution_snapshot *p){
#if defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    return p?p->settings.provider:NULL;
#else
    (void)p;return NULL;
#endif
}
const char *vr_embedding_execution_model_key(const vr_embedding_execution_snapshot *p){
#if defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    return p?p->model_key:NULL;
#else
    (void)p;return NULL;
#endif
}
size_t vr_embedding_execution_dimensions(const vr_embedding_execution_snapshot *p){
#if defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    return p?p->settings.dimensions:0U;
#else
    (void)p;return 0U;
#endif
}
uint64_t vr_embedding_execution_budget_ms(const vr_embedding_execution_snapshot *p){
#if defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    if(!p||!isfinite(p->settings.timeout)||p->settings.timeout<1.||p->settings.timeout>600.)return UINT64_MAX;
    uint64_t ms=(uint64_t)ceil(p->settings.timeout*1000.);
    return (!strcmp(p->settings.provider,"local")?ms:ms*3U)+5000U;
#else
    (void)p;return UINT64_MAX;
#endif
}
vr_embed_exec_outcome vr_embedding_execution_run(const vr_embedding_execution_snapshot *p,
    const char *text,size_t n,const atomic_bool *cancel,vr_embedding_vector *out,vr_error *e){
    if(out)memset(out,0,sizeof(*out));
#if !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)p;(void)text;(void)n;(void)cancel;fail(e,VR_ERROR_UNAVAILABLE,"subtitle provider execution is not qualified");
    return VR_EMBED_EXEC_HELD;
#else
    if(!p||!out||!e)return VR_EMBED_EXEC_HELD;
    return embedding_remote(&p->settings,text,n,cancel,out,e);
#endif
}
bool vr_embedding_test_execute_snapshot(const vr_embedding_test_input *in,yyjson_val *raw,
    const char *env_key,const atomic_bool *cancel,yyjson_mut_doc **response,vr_error *e){
    if(!response||!e)return false;
    *response=NULL;
#if !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)in;(void)raw;(void)env_key;(void)cancel;
    return fail(e,VR_ERROR_UNAVAILABLE,"subtitle provider execution is not qualified");
#else
    if(!in||!in->text||!in->text_length||in->text_length>8000U||!alive(cancel))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"embedding test input is invalid");
    embedding_settings s={0};bool ok=false;vr_embedding_vector vector={0};
    if(!embedding_load(in,raw,env_key,&s,e))goto done;
    if(embedding_remote(&s,in->text,in->text_length,cancel,&vector,e)==VR_EMBED_EXEC_OK)
        ok=embedding_dto(&s,vector.count,response,e);
done:embedding_clear(&s);return ok;
#endif
}

int vr_embedding_diagnostic_run(vr_db_pool *db, const char *body, size_t length,
                                const atomic_bool *cancel, char **response, bool *plain) {
    vr_embedding_test_input input={0};
    int code=vr_embedding_test_parse(body,length,cancel,&input,response,plain);
    if (code!=200) return code;
    vr_db_result *res=NULL;
    vr_error error={0};
    yyjson_doc *snapshot=NULL;
    yyjson_mut_doc *result=NULL;
    size_t n=0;
    code=500;
    if (!vr_db_query_params(db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'{}'::jsonb)::text",
                            0,NULL,&res,&error)) goto done;
    const char *s=vr_db_result_value(res,0,0,&n);
    if (!s || n>4U*1024U*1024U || !(snapshot=yyjson_read(s,n,0))) goto done;
    vr_db_result_free(res);
    res=NULL;
    if (vr_embedding_test_execute_snapshot(&input,yyjson_doc_get_root(snapshot),
            getenv("SUBTITLE_RAG_EMBEDDING_API_KEY"),cancel,&result,&error)) {
        *response=yyjson_mut_write(result,0,NULL);
        if (*response) code=200;
    } else if (error.code==VR_ERROR_INVALID_ARGUMENT || error.code==VR_ERROR_UNAVAILABLE) {
        char detail[320];
        const bool invalid=error.code==VR_ERROR_INVALID_ARGUMENT;
        if (invalid) snprintf(detail,sizeof(detail),"invalid input: %s",error.message);
        else snprintf(detail,sizeof(detail),"upstream temporarily unavailable");
        yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
        yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
        if (obj && yyjson_mut_obj_add_strcpy(doc,obj,"detail",detail)) {
            yyjson_mut_doc_set_root(doc,obj);
            *response=yyjson_mut_write(doc,0,NULL);
            if (*response) code=invalid?400:502;
        }
        yyjson_mut_doc_free(doc);
    }
done:
    vr_embedding_test_input_clear(&input);
    yyjson_doc_free(snapshot);
    yyjson_mut_doc_free(result);
    vr_db_result_free(res);
    return code;
}
