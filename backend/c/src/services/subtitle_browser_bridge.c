#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_browser_bridge.h"
#include <stdlib.h>
#include <string.h>
void vr_subtitle_browser_result_clear(vr_subtitle_browser_result *r){
    if(r){free(r->owned_body);memset(r,0,sizeof(*r));}
}
static void literal(vr_subtitle_browser_result *r,unsigned status,const char *type,const char *body){
    *r=(vr_subtitle_browser_result){.status=status,.content_type=type,.body=body};
}
static void held(vr_subtitle_browser_result *r){
    literal(r,501U,"application/json","{\"detail\":\"Subtitle browser bridge is not qualified\"}");
}
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1
#include "videoroll/auth.h"
#include "videoroll/subtitle_browser_gateway.h"
#include "videoroll/subtitle_asr_settings.h"
#include "videoroll/subtitle_translate_settings.h"
#include "videoroll/subtitle_auto_profile.h"
#include "videoroll/subtitle_providers.h"
#include "videoroll/subtitle_queue.h"
#include "videoroll/subtitle_dictionary.h"
#include "videoroll/subtitle_knowledge.h"
#include "videoroll/subtitle_agents.h"
#include "videoroll/subtitle_agent_skills.h"
#include "videoroll/subtitle_reports.h"
#include "videoroll/subtitle_jobs.h"
#include "videoroll/subtitle_embedding_models.h"
#include "videoroll/subtitle_embedding_runtime.h"
#include "videoroll/subtitle_intel_hardware.h"
#include "videoroll/subtitle_remote_models.h"
#include "videoroll/translate_test.h"
#include "videoroll/subtitle_embedding_test.h"
#include "videoroll/subtitle_asr_test.h"
#include "videoroll/subtitle_model_proxy_test.h"
#include "videoroll/subtitle_model_download_test.h"
#include "yyjson.h"
#include <pthread.h>
#include <stdatomic.h>
#include <strings.h>
#define HEADER_MAX 4096U
#define BODY_MAX (2U*1024U*1024U)
#define RESPONSE_MAX (4U*1024U*1024U)
typedef struct {const char *bytes;size_t length;} span;
/* Future owner alone constructs complete raw/auth/header/body proof and
 * exclusive shared config lane, no marker source or caller now. No
 * client bool/header can substitute normalized LWS URI. Request consumed
 * once, owned by worker; cancel/stopping/lane outlive all worker effects. */
static unsigned char authority;
struct vr_subtitle_browser_request {
    const unsigned char *marker;
    span method,raw_target,authorization,browser_token,cookie,content_type,body;
    const atomic_bool *cancel,*stopping;
    pthread_mutex_t *shared_lane;
    const vr_config *config;
    vr_db_pool *database;
    atomic_bool consumed;
};
enum {BODY=1U,WRITE=2U,DESTRUCTIVE=4U,IO=8U,DEFAULT_QUERY=16U};
typedef enum {NO_LANE,DIRECT,SELF} lane_kind;
typedef enum {
    RUNTIME_SETTINGS,
    ASR_GET,
    ASR_PUT,
    TRANS_GET,
    TRANS_PUT,
    AUTO_GET,
    AUTO_PUT,
    PROVIDER_GET,
    PROVIDER_POST,
    PROVIDER_PUT,
    PROVIDER_DELETE,
    PROVIDER_REMOTE,
    BROKER,
    QUEUE,
    QUEUE_PUT,
    ASR_RUNTIME,
    EMBED_RUNTIME,
    DICT_SOURCES,
    DICT_ENTRIES,
    DICT_PRESETS,
    DICT_SOURCE_PUT,
    DICT_ENTRY_PUT,
    DICT_SOURCE_DEL,
    DICT_ENTRY_DEL,
    DICT_LOOKUP,
    DICT_PROMOTE,
    KNOW_LIST,
    KNOW_DEL,
    AGENT_LIST,
    AGENT_RUN,
    AGENT_VIDEO,
    AGENT_SKILLS,
    JOB_GET,
    JOB_CREATE,
    WHISPER_LIST,
    EMBED_LIST,
    INTEL,
    QUALITY,
    CONTEXT,
    TRANSLATE_TEST,
    EMBED_TEST,
    ASR_EXTERNAL,
    ASR_GROQ,
    ASR_CF,
    PROXY_TEST,
    WHISPER_DOWNLOAD
} operation;
typedef struct {
    const char *handler,*method,*prefix,*suffix,*param_name;
    vr_subtitle_gateway_param param;
    operation op;unsigned flags;lane_kind lane;
} route;
static const route routes[]={
    {"get_subtitle_settings_view","GET","/api/v1/subtitle/settings","","",VR_SUBTITLE_PARAM_NONE,RUNTIME_SETTINGS,0,DIRECT},
    {"get_asr_settings_view","GET","/api/v1/subtitle/asr/settings","","",VR_SUBTITLE_PARAM_NONE,ASR_GET,0,DIRECT},
    {"put_asr_settings_view","PUT","/api/v1/subtitle/asr/settings","","",VR_SUBTITLE_PARAM_NONE,ASR_PUT,BODY|WRITE,DIRECT},
    {"get_translate_settings_view","GET","/api/v1/subtitle/translate/settings","","",VR_SUBTITLE_PARAM_NONE,TRANS_GET,0,DIRECT},
    {"put_translate_settings_view","PUT","/api/v1/subtitle/translate/settings","","",VR_SUBTITLE_PARAM_NONE,TRANS_PUT,BODY|WRITE,DIRECT},
    {"get_subtitle_auto_profile","GET","/api/v1/subtitle/auto/profile","","",VR_SUBTITLE_PARAM_NONE,AUTO_GET,0,DIRECT},
    {"put_subtitle_auto_profile","PUT","/api/v1/subtitle/auto/profile","","",VR_SUBTITLE_PARAM_NONE,AUTO_PUT,BODY|WRITE,DIRECT},
    {"get_model_providers","GET","/api/v1/subtitle/translate/model-providers","","",VR_SUBTITLE_PARAM_NONE,PROVIDER_GET,0,DIRECT},
    {"create_model_provider","POST","/api/v1/subtitle/translate/model-providers","","",VR_SUBTITLE_PARAM_NONE,PROVIDER_POST,BODY|WRITE,DIRECT},
    {"update_model_provider","PUT","/api/v1/subtitle/translate/model-providers/","","provider_id",VR_SUBTITLE_PARAM_STRING,PROVIDER_PUT,BODY|WRITE,DIRECT},
    {"remove_model_provider","DELETE","/api/v1/subtitle/translate/model-providers/","","provider_id",VR_SUBTITLE_PARAM_STRING,PROVIDER_DELETE,WRITE|DESTRUCTIVE,DIRECT},
    {"remote_model_provider_models","GET","/api/v1/subtitle/translate/model-providers/","/remote-models","provider_id",VR_SUBTITLE_PARAM_STRING,PROVIDER_REMOTE,IO,SELF},
    {"get_task_queue_broker","GET","/api/v1/subtitle/task_queue/broker","","",VR_SUBTITLE_PARAM_NONE,BROKER,0,DIRECT},
    {"get_task_queue","GET","/api/v1/subtitle/task_queue","","",VR_SUBTITLE_PARAM_NONE,QUEUE,IO|DEFAULT_QUERY,DIRECT},
    {"update_task_queue_settings","PUT","/api/v1/subtitle/task_queue/settings","","",VR_SUBTITLE_PARAM_NONE,QUEUE_PUT,BODY|WRITE,DIRECT},
    {"asr_runtime","GET","/api/v1/subtitle/asr/runtime","","",VR_SUBTITLE_PARAM_NONE,ASR_RUNTIME,IO,DIRECT},
    {"get_embedding_runtime_status","GET","/api/v1/subtitle/embedding/runtime","","",VR_SUBTITLE_PARAM_NONE,EMBED_RUNTIME,0,DIRECT},
    {"list_dictionary_sources_view","GET","/api/v1/subtitle/dictionaries/sources","","",VR_SUBTITLE_PARAM_NONE,DICT_SOURCES,DEFAULT_QUERY,DIRECT},
    {"list_dictionary_entries_view","GET","/api/v1/subtitle/dictionaries/entries","","",VR_SUBTITLE_PARAM_NONE,DICT_ENTRIES,DEFAULT_QUERY,DIRECT},
    {"list_dictionary_import_presets_view","GET","/api/v1/subtitle/dictionaries/import-presets","","",VR_SUBTITLE_PARAM_NONE,DICT_PRESETS,0,NO_LANE},
    {"update_dictionary_source_view","PUT","/api/v1/subtitle/dictionaries/sources/","","source_id",VR_SUBTITLE_PARAM_UUID,DICT_SOURCE_PUT,BODY|WRITE,DIRECT},
    {"update_dictionary_entry_view","PUT","/api/v1/subtitle/dictionaries/entries/","","entry_id",VR_SUBTITLE_PARAM_UUID,DICT_ENTRY_PUT,BODY|WRITE,DIRECT},
    {"delete_dictionary_source_view","DELETE","/api/v1/subtitle/dictionaries/sources/","","source_id",VR_SUBTITLE_PARAM_UUID,DICT_SOURCE_DEL,WRITE|DESTRUCTIVE,DIRECT},
    {"delete_dictionary_entry_view","DELETE","/api/v1/subtitle/dictionaries/entries/","","entry_id",VR_SUBTITLE_PARAM_UUID,DICT_ENTRY_DEL,WRITE|DESTRUCTIVE,DIRECT},
    {"lookup_dictionary_view","POST","/api/v1/subtitle/dictionaries/lookup","","",VR_SUBTITLE_PARAM_NONE,DICT_LOOKUP,BODY|WRITE,DIRECT},
    {"promote_dictionary_entry_view","POST","/api/v1/subtitle/dictionaries/promote","","",VR_SUBTITLE_PARAM_NONE,DICT_PROMOTE,BODY|WRITE,SELF},
    {"list_knowledge_items_view","GET","/api/v1/subtitle/knowledge/items","","",VR_SUBTITLE_PARAM_NONE,KNOW_LIST,DEFAULT_QUERY,DIRECT},
    {"delete_knowledge_item_view","DELETE","/api/v1/subtitle/knowledge/items/","","item_id",VR_SUBTITLE_PARAM_UUID,KNOW_DEL,WRITE|DESTRUCTIVE,DIRECT},
    {"list_agent_runs_view","GET","/api/v1/subtitle/agents/runs","","",VR_SUBTITLE_PARAM_NONE,AGENT_LIST,DEFAULT_QUERY,DIRECT},
    {"get_agent_run_view","GET","/api/v1/subtitle/agents/runs/","","run_id",VR_SUBTITLE_PARAM_UUID,AGENT_RUN,0,DIRECT},
    {"agent_videos","GET","/api/v1/subtitle/agents/videos","","",VR_SUBTITLE_PARAM_NONE,AGENT_VIDEO,DEFAULT_QUERY,DIRECT},
    {"list_agent_skills_view","GET","/api/v1/subtitle/agent/skills","","",VR_SUBTITLE_PARAM_NONE,AGENT_SKILLS,IO,SELF},
    {"get_job","GET","/api/v1/subtitle/jobs/","","job_id",VR_SUBTITLE_PARAM_UUID,JOB_GET,0,DIRECT},
    {"create_job","POST","/api/v1/subtitle/jobs","","",VR_SUBTITLE_PARAM_NONE,JOB_CREATE,BODY|WRITE|IO,DIRECT},
    {"list_whisper_models","GET","/api/v1/subtitle/models","","",VR_SUBTITLE_PARAM_NONE,WHISPER_LIST,IO|WRITE,NO_LANE},
    {"list_embedding_models","GET","/api/v1/subtitle/embedding/models","","",VR_SUBTITLE_PARAM_NONE,EMBED_LIST,IO,SELF},
    {"get_intel_hardware_view","GET","/api/v1/subtitle/hardware/intel","","",VR_SUBTITLE_PARAM_NONE,INTEL,IO,NO_LANE},
    {"get_task_subtitle_quality","GET","/api/v1/subtitle/tasks/","/quality","task_id",VR_SUBTITLE_PARAM_UUID,QUALITY,IO,SELF},
    {"get_task_translation_context","GET","/api/v1/subtitle/tasks/","/translation-context","task_id",VR_SUBTITLE_PARAM_UUID,CONTEXT,IO,SELF},
    {"translate_test","POST","/api/v1/subtitle/translate/test","","",VR_SUBTITLE_PARAM_NONE,TRANSLATE_TEST,BODY,DIRECT},
    {"test_embedding","POST","/api/v1/subtitle/embedding/test","","",VR_SUBTITLE_PARAM_NONE,EMBED_TEST,BODY,NO_LANE},
    {"test_external_whisper","POST","/api/v1/subtitle/asr/external/test","","",VR_SUBTITLE_PARAM_NONE,ASR_EXTERNAL,BODY,NO_LANE},
    {"test_groq_whisper","POST","/api/v1/subtitle/asr/groq/test","","",VR_SUBTITLE_PARAM_NONE,ASR_GROQ,BODY,NO_LANE},
    {"test_cloudflare_workers_ai","POST","/api/v1/subtitle/asr/cloudflare/test","","",VR_SUBTITLE_PARAM_NONE,ASR_CF,BODY,NO_LANE},
    {"test_model_download_proxy","POST","/api/v1/subtitle/models/proxy/test","","",VR_SUBTITLE_PARAM_NONE,PROXY_TEST,BODY,NO_LANE},
    {"download_whisper_model","POST","/api/v1/subtitle/models/download","","",VR_SUBTITLE_PARAM_NONE,WHISPER_DOWNLOAD,BODY,NO_LANE}
};
static bool single_header(span h){
    /* Absent optional fields use owned empty NUL string. No embedded NUL,
     * unowned extra byte, controls or reconstructed duplicate. */
    if(!h.bytes||h.length>=HEADER_MAX||h.bytes[h.length])return false;
    for(size_t i=0;i<h.length;i++){
        unsigned char ch=(unsigned char)h.bytes[i];
        if(ch==0U||ch=='\r'||ch=='\n'||ch==127U||(ch<32U&&ch!='\t'))return false;
    }
    return true;
}
static bool mime_token(unsigned char c){
    return(c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
        (c&&strchr("!#$%&'*+-.^_`|~",(int)c)!=NULL);
}
/* Conservative ordinary MIME subset. Exact application/json or +json,
 * optional ordinary charset UTF-8. Other valid parameter spellings held. */
static bool json_media(span h){
    if(!single_header(h)||h.length<=12U||strncasecmp(h.bytes,"application/",12U))return false;
    const char *s=h.bytes+12U,*p=s,*plus=NULL,*end=h.bytes+h.length;
    while(p<end&&*p!=';'){
        if(!mime_token((unsigned char)*p))return false;
        if(*p=='+'&&p>s)plus=p;++p;
    }
    bool json=(p-s==4&&!strncasecmp(s,"json",4))||(plus&&p-plus==5&&!strncasecmp(plus+1,"json",4));
    if(!json)return false;
    if(p==end)return true;
    ++p;while(p<end&&*p==' ')++p;
    return end-p==13&&!strncasecmp(p,"charset=utf-8",13);
}
static bool exact(span v,const char *s){size_t n=strlen(s);return v.bytes&&v.length==n&&!memcmp(v.bytes,s,n);}
static bool literal_route(const vr_subtitle_browser_request *r,const vr_subtitle_gateway_plan *plan,const route *op){
    if(!exact(r->method,op->method))return false;
    size_t n=r->raw_target.length;
    if(plan->query_present){
        if(!plan->query_offset||plan->query_offset>n||plan->query_length!=n-plan->query_offset||
           r->raw_target.bytes[plan->query_offset-1U]!='?')return false;
        n=plan->query_offset-1U;
    }
    if(memchr(r->raw_target.bytes,'?',n)||plan->parameter_type!=op->param)return false;
    size_t prefix=strlen(op->prefix),suffix=strlen(op->suffix),parameter=plan->parameter_length;
    if(op->param==VR_SUBTITLE_PARAM_NONE)return n==prefix&&!memcmp(r->raw_target.bytes,op->prefix,prefix);
    if(!plan->parameter_name||strcmp(plan->parameter_name,op->param_name)||!parameter||
       parameter>128U||n!=prefix+parameter+suffix||memcmp(r->raw_target.bytes,op->prefix,prefix)||
       memcmp(r->raw_target.bytes+prefix,plan->parameter,parameter)||
       memcmp(r->raw_target.bytes+prefix+parameter,op->suffix,suffix)||plan->parameter[parameter])return false;
    if(op->param==VR_SUBTITLE_PARAM_UUID&&parameter!=36U)return false;
    for(size_t i=0;i<parameter;i++){
        unsigned char c=(unsigned char)plan->parameter[i];
        if(op->param==VR_SUBTITLE_PARAM_UUID){
            if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
            else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
        }else if(!((c>='0'&&c<='9')||(c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_'||c=='-'))return false;
    }
    return true;
}
static bool stopped(const vr_subtitle_browser_request *r){
    return !r->cancel||!r->stopping||atomic_load(r->cancel)||atomic_load(r->stopping);
}
static bool secondary(unsigned flags){
#if !defined(VR_WITH_SUBTITLE_BROWSER_WRITE) || VR_WITH_SUBTITLE_BROWSER_WRITE != 1
    if(flags&WRITE)return false;
#endif
#if !defined(VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE) || VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE != 1
    if(flags&DESTRUCTIVE)return false;
#endif
#if !defined(VR_WITH_SUBTITLE_BROWSER_IO) || VR_WITH_SUBTITLE_BROWSER_IO != 1
    if(flags&IO)return false;
#endif
    (void)flags;return true;
}
/* Never echo dynamic backend/decryption/provider or DB messages. Stable
 * generic status/body only. Detailed Rust extractor/AppError text held. */
static void rejected(vr_subtitle_browser_result *r,int status,bool plain){
    if(plain){
        if(status==400)literal(r,400U,"text/plain; charset=utf-8","Failed to parse the request body as JSON");
        else if(status==422)literal(r,422U,"text/plain; charset=utf-8","Failed to deserialize the JSON body into the target type");
        else if(status==413)literal(r,413U,"text/plain; charset=utf-8","Failed to buffer the request body");
        else if(status==415)literal(r,415U,"text/plain; charset=utf-8","Expected request with `Content-Type: application/json`");
        else held(r);
        return;
    }
    switch(status){
        case 400:literal(r,400U,"application/json","{\"detail\":\"invalid input: invalid subtitle request\"}");break;
        case 401:literal(r,401U,"application/json","{\"detail\":\"not authorized\"}");break;
        case 404:literal(r,404U,"application/json","{\"detail\":\"resource not found: subtitle resource not found\"}");break;
        case 409:literal(r,409U,"application/json","{\"detail\":\"conflict: subtitle operation conflict\"}");break;
        case 413:literal(r,413U,"application/json","{\"detail\":\"subtitle request too large\"}");break;
        case 415:literal(r,415U,"application/json","{\"detail\":\"Expected request with Content-Type: application/json\"}");break;
        case 422:literal(r,422U,"application/json","{\"detail\":\"invalid subtitle request\"}");break;
        case 501:held(r);break;
        case 502:literal(r,502U,"application/json","{\"detail\":\"upstream temporarily unavailable\"}");break;
        case 503:literal(r,503U,"application/json","{\"detail\":\"service temporarily unavailable\"}");break;
        default:literal(r,500U,"application/json","{\"detail\":\"internal server error\"}");break;
    }
}
static void finish(vr_subtitle_browser_result *r,int status,bool plain,char *payload){
    if(status==200&&payload){
        size_t n=strnlen(payload,RESPONSE_MAX+1U);
        yyjson_doc *d=n&&n<=RESPONSE_MAX?yyjson_read(payload,n,0):NULL;
        yyjson_val *root=d?yyjson_doc_get_root(d):NULL;
        bool ok=yyjson_is_obj(root)||yyjson_is_arr(root);
        yyjson_doc_free(d);
        if(ok){*r=(vr_subtitle_browser_result){.status=200U,.content_type="application/json",.body=payload,.owned_body=payload};return;}
        status=500;plain=false;
    }
    free(payload);rejected(r,status,plain);
}
#endif
void vr_subtitle_browser_dispatch(vr_db_pool *db,const vr_config *config,
    vr_subtitle_browser_request *request,vr_subtitle_browser_result *out){
    if(!out)return;held(out);
#if !defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) || VR_WITH_SUBTITLE_BROWSER_BRIDGE != 1
    (void)db;(void)config;(void)request;
#else
    if(!request||request->marker!=&authority||!db||!config||
       request->database!=db||request->config!=config||stopped(request)||
       !request->method.bytes||!request->method.length||request->method.length>6U||
       !request->raw_target.bytes||!request->raw_target.length||request->raw_target.length>VR_SUBTITLE_GATEWAY_TARGET_CAP||
       !single_header(request->authorization)||!single_header(request->browser_token)||!single_header(request->cookie))return;
    bool unused=false;if(!atomic_compare_exchange_strong(&request->consumed,&unused,true))return;
    vr_error error;vr_error_clear(&error);
    if(!vr_auth_request_authorized(db,config,request->authorization.bytes,request->browser_token.bytes,request->cookie.bytes,&error)){
        rejected(out,401,false);return;
    }
    const vr_subtitle_gateway_proof proof={.trusted_complete_raw_target=true,.browser_authenticated=true};
    vr_subtitle_gateway_plan plan=vr_subtitle_gateway_classify(&proof,request->method.bytes,
        request->method.length,request->raw_target.bytes,request->raw_target.length);
    if(plan.decision==VR_SUBTITLE_GATEWAY_OUTER_REFUSAL){
        literal(out,404U,"application/json","{\"detail\":\"subtitle browser operation not found\"}");return;
    }
    if(plan.decision==VR_SUBTITLE_GATEWAY_METHOD_NOT_ALLOWED){
        literal(out,405U,"application/json","{\"detail\":\"Method Not Allowed\"}");out->allow=plan.allow;return;
    }
    if(plan.decision==VR_SUBTITLE_GATEWAY_TYPED_REJECT){
        literal(out,400U,"text/plain; charset=utf-8","Invalid URL: invalid subtitle identifier");return;
    }
    if(plan.decision!=VR_SUBTITLE_GATEWAY_HANDLER_PLAN||!plan.handler)return;
    const route *op=NULL;
    for(size_t i=0;i<sizeof(routes)/sizeof(routes[0]);i++)if(!strcmp(plan.handler,routes[i].handler)){op=&routes[i];break;}
    if(!op||!literal_route(request,&plan,op)||!secondary(op->flags))return;
    if((op->flags&DEFAULT_QUERY)&&plan.query_present&&plan.query_length)return; /* hold typed query, no silent default */
    if(stopped(request)){rejected(out,503,false);return;}
    bool typed=(op->flags&BODY)!=0;
    if(typed&&!json_media(request->content_type)){rejected(out,415,true);return;}
    if(typed&&request->body.length>BODY_MAX){rejected(out,413,true);return;}
    if(typed&&request->body.length&&!request->body.bytes)return;
    const char *body=typed&&request->body.bytes?request->body.bytes:"";
    size_t n=typed?request->body.length:0;
    pthread_mutex_t *lane=request->shared_lane;
    bool locked=false;
    if(op->lane!=NO_LANE&&!lane)return;
    if(op->lane==DIRECT){
        if(pthread_mutex_trylock(lane)!=0){rejected(out,503,false);return;}locked=true;
    }
    if(stopped(request)){if(locked)(void)pthread_mutex_unlock(lane);rejected(out,503,false);return;}
    const char *id=op->param==VR_SUBTITLE_PARAM_NONE?NULL:plan.parameter;
    char *payload=NULL;const char *detail=NULL;bool plain=false;int status=501;
    vr_error_clear(&error);
    /* Existing route service functions, no duplicate writer. SELF routes
     * own their supplied lane and do not run under DIRECT lock. No source
     * effect is exposed unless all appropriate independent gates permit. */
    switch(op->op){
        case RUNTIME_SETTINGS:
            status=vr_subtitle_runtime_settings_read(db,&payload,&error)?200:500;
            break;
        case ASR_GET:
            status=vr_subtitle_asr_settings_read(db,&payload,&error)?200:500;
            break;
        case ASR_PUT:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_subtitle_asr_settings_write(db,body,n,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case TRANS_GET:
            status=vr_subtitle_translate_settings_read(db,&payload,&detail,&error);
            break;
        case TRANS_PUT:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_subtitle_translate_settings_write(db,body,n,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case AUTO_GET:
            status=vr_subtitle_auto_profile_read(db,&payload,&error)?200:500;
            break;
        case AUTO_PUT:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_subtitle_auto_profile_write(db,body,n,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case PROVIDER_GET:
            status=vr_subtitle_provider_catalog(db,&payload,&detail,&error);
            break;
        case PROVIDER_POST:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_subtitle_provider_create(db,body,n,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case PROVIDER_PUT:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_subtitle_provider_update(db,id,body,n,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case PROVIDER_DELETE:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1 && defined(VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE) && VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE == 1
            status=vr_subtitle_provider_delete(db,id,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case PROVIDER_REMOTE:
#if defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_remote_models_read(db,lane,id,request->cancel,&payload,&error);
#else
            status=501;
#endif
            break;
        case BROKER:
            status=vr_subtitle_broker_snapshot(db,&payload,&error)?200:500;
            break;
        case QUEUE:
#if defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_task_queue_read(db,config->worker_count,200,config->storage_root,request->cancel,&payload,&error)?200:500;
#else
            status=501;
#endif
            break;
        case QUEUE_PUT:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_subtitle_queue_settings_write(db,config->worker_count,body,n,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case ASR_RUNTIME:
#if defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_asr_runtime_read(db,config->storage_root,request->cancel,&payload,&error)?200:500;
#else
            status=501;
#endif
            break;
        case EMBED_RUNTIME:
            status=vr_subtitle_embedding_runtime_read(db,&payload,&error)?200:500;
            break;
        case DICT_SOURCES:
            status=vr_dictionary_sources(db,NULL,NULL,"100",&payload,&error)?200:500;
            break;
        case DICT_ENTRIES:
            status=vr_dictionary_entries(db,(const char *const[]){NULL,NULL,NULL,NULL,NULL,NULL,"100","0"},&payload,&error)?200:500;
            break;
        case DICT_PRESETS:
            payload=strdup(vr_dictionary_presets());status=payload?200:500;
            break;
        case DICT_SOURCE_PUT:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_dictionary_write(db,false,false,id,body,n,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case DICT_ENTRY_PUT:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_dictionary_write(db,true,false,id,body,n,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case DICT_SOURCE_DEL:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1 && defined(VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE) && VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE == 1
            status=vr_dictionary_write(db,false,true,id,NULL,0,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case DICT_ENTRY_DEL:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1 && defined(VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE) && VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE == 1
            status=vr_dictionary_write(db,true,true,id,NULL,0,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case DICT_LOOKUP:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_dictionary_lookup(db,body,n,&payload,&detail,&error);
#else
            status=501;
#endif
            break;
        case DICT_PROMOTE:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1
            status=vr_dictionary_promote_preflight(db,lane,request->cancel,body,n,&payload,&error);
#else
            status=501;
#endif
            break;
        case KNOW_LIST:
            status=vr_knowledge_list(db,(const char *const[]){NULL,NULL,NULL,NULL,"100","0"},&payload,&error)?200:500;
            break;
        case KNOW_DEL:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1 && defined(VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE) && VR_WITH_SUBTITLE_BROWSER_DESTRUCTIVE == 1
            status=vr_knowledge_delete(db,id,&detail,&error);if(status==200){payload=strdup("{\"deleted\":true}");if(!payload)status=500;}
#else
            status=501;
#endif
            break;
        case AGENT_LIST:
            status=vr_subtitle_agent_runs(db,(const char *const[]){NULL,"30",NULL,"false","0","false"},false,NULL,&payload,&detail,&error);
            break;
        case AGENT_RUN:
            status=vr_subtitle_agent_runs(db,(const char *const[]){NULL,NULL,NULL,NULL,NULL,NULL},false,id,&payload,&detail,&error);
            break;
        case AGENT_VIDEO:
            status=vr_subtitle_agent_videos(db,NULL,30,0,&payload,&error)?200:500;
            break;
        case AGENT_SKILLS:
#if defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_agent_skills_read(db,lane,request->cancel,&payload,&error);
#else
            status=501;
#endif
            break;
        case JOB_GET:
            status=vr_subtitle_job_get(db,id,&payload,&error);
            break;
        case JOB_CREATE:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1 && defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_job_create(db,config->storage_root,body,n,&payload,&error);
#else
            status=501;
#endif
            break;
        case WHISPER_LIST:
#if defined(VR_WITH_SUBTITLE_BROWSER_WRITE) && VR_WITH_SUBTITLE_BROWSER_WRITE == 1 && defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_whisper_models_read(request->cancel,&payload,&error);
#else
            status=501;
#endif
            break;
        case EMBED_LIST:
#if defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_embedding_models_read(db,lane,request->cancel,&payload,&error);
#else
            status=501;
#endif
            break;
        case INTEL:
#if defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_intel_hardware_read(request->cancel,&payload,&error);
#else
            status=501;
#endif
            break;
        case QUALITY:
#if defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_quality_read(db,lane,config->storage_root,id,request->cancel,&payload,&error);
#else
            status=501;
#endif
            break;
        case CONTEXT:
#if defined(VR_WITH_SUBTITLE_BROWSER_IO) && VR_WITH_SUBTITLE_BROWSER_IO == 1
            status=vr_subtitle_translation_context_read(db,lane,config->storage_root,id,request->cancel,&payload,&error);
#else
            status=501;
#endif
            break;
        case TRANSLATE_TEST:
            status=vr_translate_test_validate(db,body,n,&detail,&plain,&error);
            break;
        case EMBED_TEST:
            status=vr_subtitle_embedding_test_preflight(body,n,request->cancel,&payload,&plain);
            break;
        case ASR_EXTERNAL:
            status=vr_subtitle_asr_test_preflight(VR_ASR_TEST_EXTERNAL,body,n,request->cancel,&payload,&plain);
            break;
        case ASR_GROQ:
            status=vr_subtitle_asr_test_preflight(VR_ASR_TEST_GROQ,body,n,request->cancel,&payload,&plain);
            break;
        case ASR_CF:
            status=vr_subtitle_asr_test_preflight(VR_ASR_TEST_CLOUDFLARE,body,n,request->cancel,&payload,&plain);
            break;
        case PROXY_TEST:
            status=vr_subtitle_model_proxy_test_preflight(body,n,request->cancel,&payload,&plain);
            break;
        case WHISPER_DOWNLOAD:
            status=vr_subtitle_model_download_preflight(body,n,request->cancel,&payload,&plain);
            break;
    }
    if(locked)(void)pthread_mutex_unlock(lane);
    /* Keep confirmed commit receipt even if cancellation raced completion;
     * owner must never interpret transport disconnect as execution rollback. */
    (void)detail;
    finish(out,status,plain,payload);
#endif
}
