#include "videoroll/subtitle_browser_gateway.h"
#include "videoroll/agent_verification.h"
#include <string.h>
#include <stdint.h>
#include <unicode/utf8.h>

enum {GET=1U,POST=2U,PUT=4U,DEL=8U,PATCH=16U};
typedef enum {OUT_NONE,OUT_NONEMPTY,OUT_PROVIDER,OUT_UUID} outer_param;
typedef struct {
    const char *pattern;
    unsigned outer_methods;
    outer_param outer_type;
    vr_subtitle_gateway_param native_type;
    const char *param;
    const char *handlers[5];
} route;
/* Rust browser_gateway_v1 legacy_allowed/native_extension versus its
 * actual concrete service_router. The two method sets are distinct:
 * original allowed PUT model/item may reach an inner DELETE-only route.
 * Native matching always works from ORIGINAL raw static path segments. */
#define STATIC(p,m,g,s,u,d) {p,m,OUT_NONE,VR_SUBTITLE_PARAM_NONE,NULL,{g,s,u,d}}
#define DYNAMIC(p,m,o,t,param,g,s,u,d) {p,m,o,t,param,{g,s,u,d}}
#define N NULL
static const route table[]={
    STATIC("/subtitle/settings",GET,"get_subtitle_settings_view",N,N,N),
    STATIC("/subtitle/models",GET,"list_whisper_models",N,N,N),
    STATIC("/subtitle/task_queue",GET,"get_task_queue",N,N,N),
    STATIC("/subtitle/asr/settings",GET|PUT,"get_asr_settings_view",N,"put_asr_settings_view",N),
    STATIC("/subtitle/translate/settings",GET|PUT,"get_translate_settings_view",N,"put_translate_settings_view",N),
    STATIC("/subtitle/asr/runtime",GET,"asr_runtime",N,N,N),
    STATIC("/subtitle/auto/profile",GET|PUT,"get_subtitle_auto_profile",N,"put_subtitle_auto_profile",N),
    STATIC("/subtitle/translate/model-providers",GET|POST,"get_model_providers","create_model_provider",N,N),
    STATIC("/subtitle/hardware/intel",GET,"get_intel_hardware_view",N,N,N),
    STATIC("/subtitle/embedding/runtime",GET,"get_embedding_runtime_status",N,N,N),
    STATIC("/subtitle/agents/runs",GET,"list_agent_runs_view",N,N,N),
    STATIC("/subtitle/agent/skills",GET,"list_agent_skills_view",N,N,N),
    STATIC("/subtitle/dictionaries/sources",GET,"list_dictionary_sources_view",N,N,N),
    STATIC("/subtitle/dictionaries/entries",GET,"list_dictionary_entries_view",N,N,N),
    STATIC("/subtitle/dictionaries/import-presets",GET,"list_dictionary_import_presets_view",N,N,N),
    STATIC("/subtitle/knowledge/items",GET|POST,"list_knowledge_items_view","upsert_knowledge_item_view",N,N),
    STATIC("/subtitle/task_queue/broker",GET,"get_task_queue_broker",N,N,N),
    STATIC("/subtitle/task_queue/settings",GET|PUT,N,N,"update_task_queue_settings",N),
    STATIC("/subtitle/task_queue/pause",PUT,N,N,"queue_pause_put",N),
    STATIC("/subtitle/embedding/models",GET,"list_embedding_models",N,N,N),
    STATIC("/subtitle/agents/videos",GET,"agent_videos",N,N,N),
    STATIC("/subtitle/translate/test",POST,N,"translate_test",N,N),
    STATIC("/subtitle/models/download",POST,N,"download_whisper_model",N,N),
    STATIC("/subtitle/models/upload",POST,N,"upload_whisper_model",N,N),
    STATIC("/subtitle/models/proxy/test",POST,N,"test_model_download_proxy",N,N),
    STATIC("/subtitle/asr/external/test",POST,N,"test_external_whisper",N,N),
    STATIC("/subtitle/asr/groq/test",POST,N,"test_groq_whisper",N,N),
    STATIC("/subtitle/asr/cloudflare/test",POST,N,"test_cloudflare_workers_ai",N,N),
    STATIC("/subtitle/embedding/models/list",POST,N,"list_embedding_models_for_dir",N,N),
    STATIC("/subtitle/embedding/models/download",POST,N,"download_embedding_model",N,N),
    STATIC("/subtitle/embedding/test",POST,N,"test_embedding",N,N),
    STATIC("/subtitle/knowledge/rebuild-embeddings",POST,N,"rebuild_knowledge_embeddings_view",N,N),
    STATIC("/subtitle/dictionaries/import",POST,N,"import_dictionary_view",N,N),
    STATIC("/subtitle/dictionaries/lookup",POST,N,"lookup_dictionary_view",N,N),
    STATIC("/subtitle/dictionaries/promote",POST,N,"promote_dictionary_entry_view",N,N),
    STATIC("/subtitle/jobs",POST,N,"create_job",N,N),
    STATIC("/subtitle/knowledge/import",POST,N,"import_knowledge_items_view",N,N),
    DYNAMIC("/subtitle/translate/model-providers/{provider_id}/remote-models",GET,OUT_PROVIDER,VR_SUBTITLE_PARAM_STRING,"provider_id","remote_model_provider_models",N,N,N),
    DYNAMIC("/subtitle/translate/model-providers/{provider_id}",PUT|DEL,OUT_PROVIDER,VR_SUBTITLE_PARAM_STRING,"provider_id",N,N,"update_model_provider","remove_model_provider"),
    DYNAMIC("/subtitle/agents/runs/{run_id}",GET,OUT_UUID,VR_SUBTITLE_PARAM_UUID,"run_id","get_agent_run_view",N,N,N),
    DYNAMIC("/subtitle/tasks/{task_id}/quality",GET,OUT_UUID,VR_SUBTITLE_PARAM_UUID,"task_id","get_task_subtitle_quality",N,N,N),
    DYNAMIC("/subtitle/tasks/{task_id}/translation-context",GET|PUT,OUT_UUID,VR_SUBTITLE_PARAM_UUID,"task_id","get_task_translation_context",N,"put_task_translation_context",N),
    DYNAMIC("/subtitle/models/{name}",PUT|DEL,OUT_NONEMPTY,VR_SUBTITLE_PARAM_STRING,"name",N,N,N,"delete_whisper_model"),
    DYNAMIC("/subtitle/dictionaries/sources/{source_id}",PUT|DEL,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"source_id",N,N,"update_dictionary_source_view","delete_dictionary_source_view"),
    DYNAMIC("/subtitle/dictionaries/entries/{entry_id}",PUT|DEL,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"entry_id",N,N,"update_dictionary_entry_view","delete_dictionary_entry_view"),
    DYNAMIC("/subtitle/knowledge/items/{item_id}",PUT|DEL,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"item_id",N,N,N,"delete_knowledge_item_view"),
    DYNAMIC("/subtitle/jobs/{job_id}",GET,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"job_id","get_job",N,N,N),
    DYNAMIC("/subtitle/embedding/models/{name}",DEL,OUT_NONEMPTY,VR_SUBTITLE_PARAM_STRING,"name",N,N,N,"delete_embedding_model"),
    /* Exact Bilibili legacy_allowed and native_extension. Extension names
     * are the original Rust functions, not evidence of an active C route. */
    STATIC("/bilibili/archive/types",GET,"get_archive_types",N,N,N),
    STATIC("/bilibili/publish/settings",GET|PUT,"get_publish_settings",N,"put_publish_settings",N),
    STATIC("/bilibili/auth/settings",GET|PUT,"get_auth_settings",N,"put_auth_settings",N),
    STATIC("/bilibili/auth/me",GET,"get_auth_me",N,N,N),
    STATIC("/bilibili/archive/type/recommend",POST,N,"recommend_archive_type",N,N),
    STATIC("/bilibili/discovery",GET,"bilibili_discovery",N,N,N),
    STATIC("/bilibili/publish",POST,N,"publish",N,N),
    STATIC("/bilibili/accounts",GET|POST,"list_named_accounts","save_named_account",N,N),
    DYNAMIC("/bilibili/publish/jobs/{job_id}",GET,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"job_id","get_job",N,N,N),
    DYNAMIC("/bilibili/accounts/{account_id}",DEL,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"account_id",N,N,N,"disable_named_account"),
    DYNAMIC("/bilibili/accounts/{account_id}/check",POST,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"account_id",N,"check_named_account",N,N),
    /* YouTube GET source by ID exists in the native router ONLY; deliberately
     * no outer GET bit. No direct-service or internal HMAC delegation. */
    STATIC("/youtube/sources",GET|POST,"list_sources","create_source",N,N),
    STATIC("/youtube/ingest",POST,N,"ingest_single",N,N),
    {"/youtube/sources/{source_pk}",PATCH|DEL,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"id",
        {"get_one",N,N,"delete_source","patch_source"}},
    DYNAMIC("/youtube/sources/{source_pk}/scan",POST,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"id",N,"scan_source_by_row_id",N,N),
    DYNAMIC("/youtube/sources/{source_pk}/scan/start",POST,OUT_NONEMPTY,VR_SUBTITLE_PARAM_UUID,"id",N,"start_source_scan",N,N),
    STATIC("/youtube/scan",POST,N,"scan_source",N,N)
};
#undef N
#undef DYNAMIC
#undef STATIC

#define SEGMENT_CAP 8U
typedef struct {const char *p;size_t n;} span;
typedef struct {span raw[SEGMENT_CAP],decoded[SEGMENT_CAP];size_t count;char buffer[VR_SUBTITLE_GATEWAY_PATH_CAP];} pieces;
static bool equal(span s,const char *lit){return s.n==strlen(lit)&&!memcmp(s.p,lit,s.n);}
static bool same(span a,span b){return a.n==b.n&&!memcmp(a.p,b.p,a.n);}
static int hex(unsigned char c){
    if(c>='0'&&c<='9')return c-'0';
    if(c>='a'&&c<='f')return c-'a'+10;
    if(c>='A'&&c<='F')return c-'A'+10;
    return -1;
}
static bool decoded_valid(span s){
    for(int32_t i=0;i<(int32_t)s.n;){
        UChar32 cp;U8_NEXT((const uint8_t*)s.p,i,(int32_t)s.n,cp);
        if(cp<0||cp=='/'||cp=='\\'||cp=='%'||cp<32||(cp>=127&&cp<=159))return false;
    }
    return !equal(s,".")&&!equal(s,"..");
}
/* Rust decode_path operates segment-by-segment. Preserve empty pieces and
 * treat %3F/# as dynamic data, never a second query split or path decoding. */
static bool split(const char *path,size_t len,pieces *out){
    if(!len||path[0]!='/'||len>=sizeof(out->buffer))return false;
    memset(out,0,sizeof(*out));size_t from=1U,to=0U;
    for(size_t i=1U;i<=len;i++){
        if(i<len&&path[i]!='/')continue;
        if(out->count==SEGMENT_CAP)return false;
        size_t start=to,k=from;
        while(k<i){
            unsigned char c=(unsigned char)path[k++];
            if(c=='%'){
                if(i-k<2U)return false;
                int a=hex((unsigned char)path[k]),b=hex((unsigned char)path[k+1U]);
                if(a<0||b<0)return false;
                c=(unsigned char)((unsigned)a*16U+(unsigned)b);k+=2U;
            }
            out->buffer[to++]=(char)c;
        }
        span dec={out->buffer+start,to-start};
        if(!decoded_valid(dec))return false;
        out->raw[out->count]=(span){path+from,i-from};out->decoded[out->count]=dec;
        ++out->count;out->buffer[to++]=0;from=i+1U;
    }
    return true;
}
static unsigned method_mask(const char *s,size_t n){
    if(!s)return 0;
    span m={s,n};
    if(equal(m,"GET"))return GET;
    if(equal(m,"POST"))return POST;
    if(equal(m,"PUT"))return PUT;
    if(equal(m,"DELETE"))return DEL;
    if(equal(m,"PATCH"))return PATCH;
    /* Original gateway wildcard does NOT admit HEAD or OPTIONS. PATCH is
     * restricted to the explicit YouTube source identity row. */
    return 0;
}
static bool provider(span s){
    if(!s.n||s.n>128U)return false;
    for(size_t i=0;i<s.n;i++){
        unsigned char c=(unsigned char)s.p[i];
        if(!((c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z')||c=='_'||c=='-'))return false;
    }
    return true;
}
static bool uuid(span s,unsigned char bytes[16]){return vr_agent_uuid_parse(s.p,s.n,bytes);}
static bool outer_ok(outer_param type,span p){
    unsigned char bytes[16];
    if(type==OUT_NONE)return true;
    if(type==OUT_NONEMPTY)return p.n>0;
    if(type==OUT_PROVIDER)return provider(p);
    return type==OUT_UUID&&uuid(p,bytes);
}
/* Exact whole segments, template contains at most one capture. Matching
 * scores prefer exact static route over dynamic in the inner router. */
static bool match(const route *r,const span *path,size_t count,size_t *capture,unsigned *score){
    const char *part=r->pattern+1;size_t i=0;*capture=SIZE_MAX;*score=0U;
    for(;;){
        const char *end=strchr(part,'/');size_t n=end?(size_t)(end-part):strlen(part);
        if(i==count)return false;
        if(n>=2U&&part[0]=='{'&&part[n-1U]=='}'){
            if(!path[i].n||*capture!=SIZE_MAX)return false;
            *capture=i;
        }else{
            if(!same(path[i],(span){part,n}))return false;
            ++*score;
        }
        ++i;
        if(!end)return i==count;
        part=end+1;
    }
}
static bool outer_admitted(const pieces *p,unsigned method){
    for(size_t i=0;i<sizeof(table)/sizeof(table[0]);i++){
        const route *r=&table[i];size_t cap;unsigned score;
        if((r->outer_methods&method)&&match(r,p->decoded,p->count,&cap,&score)&&
           outer_ok(r->outer_type,cap==SIZE_MAX?(span){NULL,0}:p->decoded[cap]))return true;
    }
    return false;
}
/* LWS normalized paths never prove raw-target identity. This helper may
 * only establish a refusal for an otherwise unregistered DELETE. Decline
 * ambiguous/unsupported bytes rather than decode an already decoded path. */
bool vr_bilibili_delete_normalized_refusal(const char *path,size_t len){
    static const char prefix[]="/bilibili/";
    pieces p;
    if(!path||len<=sizeof(prefix)-1U||len>=VR_SUBTITLE_GATEWAY_PATH_CAP||
       memcmp(path,prefix,sizeof(prefix)-1U)||memchr(path,'%',len)||
       !split(path,len,&p))return false;
    return !outer_admitted(&p,DEL);
}
static const route *best(const span *path,size_t n,size_t *capture){
    const route *chosen=NULL;unsigned high=0U;*capture=SIZE_MAX;
    for(size_t i=0;i<sizeof(table)/sizeof(table[0]);i++){
        size_t cap;unsigned score;
        if(match(&table[i],path,n,&cap,&score)&&(!chosen||score>high)){
            chosen=&table[i];high=score;*capture=cap;
        }
    }
    return chosen;
}
static const char *handler(const route *r,unsigned method){
    switch(method){case GET:return r->handlers[0];case POST:return r->handlers[1];case PUT:return r->handlers[2];case DEL:return r->handlers[3];case PATCH:return r->handlers[4];default:return NULL;}
}
static const char *allow(const route *r){
    unsigned mask=0;for(size_t i=0;i<5U;i++)if(r->handlers[i])mask|=1U<<i;
    switch(mask){
    case GET:return "GET,HEAD";
    case POST:return "POST";
    case PUT:return "PUT";
    case DEL:return "DELETE";
    case PATCH:return "PATCH";
    case PATCH|DEL:return "PATCH,DELETE";
    case GET|PATCH|DEL:return "GET,HEAD,PATCH,DELETE";
    case GET|POST:return "GET,HEAD,POST";
    case GET|PUT:return "GET,HEAD,PUT";
    case PUT|DEL:return "PUT,DELETE";
    default:return NULL;
    }
}
static void canonical_uuid(char out[37],const unsigned char bytes[16]){
    static const char chars[]="0123456789abcdef";size_t at=0;
    for(size_t i=0;i<16U;i++){
        if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';
        out[at++]=chars[bytes[i]>>4U];out[at++]=chars[bytes[i]&15U];
    }
    out[at]=0;
}
vr_browser_gateway_plan vr_browser_gateway_classify(const vr_browser_gateway_proof *proof,
    const char *method,size_t method_len,const char *raw,size_t len){
    vr_subtitle_gateway_plan out={0};
    if(!proof||!proof->trusted_complete_raw_target||!proof->browser_authenticated||
       !raw||!len||len>VR_SUBTITLE_GATEWAY_TARGET_CAP)return out;
    /* H1 raw capture supplies complete origin-form target. No inferred raw
     * path from LWS decoded URI. Query is an untouched borrowed raw slice. */
    for(size_t i=0;i<len;i++){
        unsigned char c=(unsigned char)raw[i];
        if(c<=0x20U||c>=0x7fU||c=='#')return out;
    }
    const char *question=memchr(raw,'?',len);
    size_t path_len=question?(size_t)(question-raw):len;
    if(question){out.query_present=true;out.query_offset=path_len+1U;out.query_length=len-out.query_offset;}
    static const struct {
        const char *prefix,*refusal;
        vr_browser_gateway_domain domain;
    } domains[]={
        {"/api/v1/subtitle/","subtitle browser operation not found",VR_BROWSER_DOMAIN_SUBTITLE},
        {"/api/v1/bilibili/","bilibili browser operation not found",VR_BROWSER_DOMAIN_BILIBILI},
        {"/api/v1/youtube/","youtube browser operation not found",VR_BROWSER_DOMAIN_YOUTUBE}
    };
    const char *refusal=NULL;
    for(size_t i=0;i<sizeof(domains)/sizeof(domains[0]);i++){
        size_t n=strlen(domains[i].prefix);
        if(path_len>n&&!memcmp(raw,domains[i].prefix,n)){
            out.domain=domains[i].domain;refusal=domains[i].refusal;break;
        }
    }
    if(!refusal){out.decision=VR_SUBTITLE_GATEWAY_NOT_OUTER_ROUTE;out.status=404U;return out;}
    if(path_len>=VR_SUBTITLE_GATEWAY_PATH_CAP)return out;
    out.decision=VR_SUBTITLE_GATEWAY_OUTER_REFUSAL;out.status=404U;
    out.detail=refusal;
    pieces p;
    static const size_t nested=sizeof("/api/v1")-1U;
    if(!split(raw+nested,path_len-nested,&p))return out;
    unsigned m=method_mask(method,method_len);
    if(!outer_admitted(&p,m))return out;
    /* Rust sends untouched URI into inner router; do not dispatch a static
     * template whose raw spelling was actually a percent-encoded alias. */
    out.detail=NULL;
    size_t raw_cap,decoded_cap;
    const route *raw_route=best(p.raw,p.count,&raw_cap),*decoded_route=best(p.decoded,p.count,&decoded_cap);
    if(!raw_route){out.decision=VR_SUBTITLE_GATEWAY_INNER_NOT_FOUND;return out;}
    const char *call=handler(raw_route,m);
    if(!call){
        out.decision=VR_SUBTITLE_GATEWAY_METHOD_NOT_ALLOWED;out.status=405U;
        out.detail="Method Not Allowed";out.allow=allow(raw_route);return out;
    }
    /* An encoded reserved static token could match a real dynamic route in
     * the original. Keep this ambiguous alias held before any mutation. */
    if(raw_route!=decoded_route||raw_cap!=decoded_cap){
        out.decision=VR_SUBTITLE_GATEWAY_HELD;out.status=0;return out;
    }
    if(raw_cap!=SIZE_MAX){
        span param=p.decoded[raw_cap];out.parameter_type=raw_route->native_type;
        out.parameter_name=raw_route->param;
        if(raw_route->native_type==VR_SUBTITLE_PARAM_UUID){
            unsigned char bytes[16];
            if(!uuid(param,bytes)){out.decision=VR_SUBTITLE_GATEWAY_TYPED_REJECT;out.status=400U;return out;}
            canonical_uuid(out.parameter,bytes);out.parameter_length=36U;
        }else if(raw_route->native_type==VR_SUBTITLE_PARAM_STRING){
            if(param.n>=sizeof(out.parameter)){out.decision=VR_SUBTITLE_GATEWAY_HELD;out.status=0;return out;}
            memcpy(out.parameter,param.p,param.n);out.parameter[param.n]=0;out.parameter_length=param.n;
        }else{out.decision=VR_SUBTITLE_GATEWAY_HELD;out.status=0;return out;}
    }
    out.handler=call;out.route_template=raw_route->pattern;
    out.decision=VR_SUBTITLE_GATEWAY_HANDLER_PLAN;out.status=0;return out;
}

vr_subtitle_gateway_plan vr_subtitle_gateway_classify(const vr_subtitle_gateway_proof *proof,
    const char *method,size_t method_len,const char *raw,size_t len){
    vr_subtitle_gateway_plan plan=vr_browser_gateway_classify(proof,method,method_len,raw,len);
    if(plan.domain==VR_BROWSER_DOMAIN_BILIBILI||plan.domain==VR_BROWSER_DOMAIN_YOUTUBE){
        return (vr_subtitle_gateway_plan){.decision=VR_SUBTITLE_GATEWAY_NOT_OUTER_ROUTE,.status=404U,
            .query_present=plan.query_present,.query_offset=plan.query_offset,.query_length=plan.query_length};
    }
    return plan;
}
