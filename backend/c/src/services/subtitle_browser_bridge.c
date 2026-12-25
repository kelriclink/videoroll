#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_browser_bridge.h"
#include <stdlib.h>
#include <string.h>
void vr_subtitle_browser_result_clear(vr_subtitle_browser_result *r){
    if(r&&!r->retained_model&&!r->model_ownership_uncertain){free(r->owned_body);memset(r,0,sizeof(*r));}
}
static bool fresh(const vr_subtitle_browser_result *r){
    return r&&!r->status&&!r->body&&!r->owned_body&&!r->retained_model&&
        !r->model_ownership_uncertain&&!r->model_effect_confirmed;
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
#if defined(VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE) && VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE == 1
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS == 1
#include "videoroll/dictionary_import_core.h"
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS == 1
#include "videoroll/subtitle_knowledge_execution.h"
#include "videoroll/subtitle_knowledge_import_validate.h"
#include "videoroll/subtitle_knowledge_rebuild_preflight.h"
#include <stdio.h>
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS == 1
#include "videoroll/subtitle_diagnostic_route.h"
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
#include "videoroll/model_download_route.h"
#include "videoroll/subtitle_model_delete_draft.h"
#include "videoroll/subtitle_model_upload_draft.h"
#include <time.h>
#endif
#define HEADER_MAX 4096U
#define BODY_MAX (2U*1024U*1024U)
#define RESPONSE_MAX (4U*1024U*1024U)
typedef struct {const char *bytes;size_t length;} span;
/* Future owner alone constructs complete raw/auth/header/body proof and
 * exclusive shared config lane, no marker source or caller now. No
 * client bool/header can substitute normalized LWS URI. Request consumed
 * once, owned by worker; cancel/stopping/lane outlive all worker effects. */
static unsigned char authority;
#if defined(VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE) && VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE == 1
static unsigned char queue_pause_marker;
typedef struct {
    const unsigned char *marker;
    const vr_subtitle_browser_request *request;
    vr_db_pool *database;
    const vr_config *config;
    pid_t pid;pthread_t thread;
    dev_t mnt_dev,net_dev;
    ino_t mnt_ino,net_ino;
    char system_id[32],db_marker[128];
    atomic_bool consumed;
    bool private_db,private_namespaces,sole_client,tainted;
} queue_pause_owner;
/* No issuer, registration or setter. Future owner alone can bind proof. */
static queue_pause_owner *pause_registered=NULL;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS == 1
static unsigned char dictionary_authority,dictionary_parser_authority,dictionary_event_authority;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_INVENTORY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_INVENTORY_EFFECTS == 1
static unsigned char inventory_browser_marker;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS == 1
static unsigned char knowledge_authority,knowledge_parser_authority;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS == 1
/* No registration/constructor for private diagnostic authority. */
static unsigned char diagnostic_authority;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
/* No constructors/producers. Distinct trusted raw/auth worker, model
 * operator registration, parser admission and parser event evidence. */
static unsigned char model_authority,upload_parser_authority,upload_event_authority,upload_stream_authority;
#endif
struct vr_subtitle_browser_request {
    const unsigned char *marker;
    span method,raw_target,authorization,browser_token,cookie,content_type,body;
    const atomic_bool *cancel,*stopping;
    pthread_mutex_t *shared_lane;
    const vr_config *config;
    vr_db_pool *database;
    atomic_bool consumed;
#if defined(VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE) && VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE == 1
    queue_pause_owner *queue_pause_effect_owner;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS == 1
    const unsigned char *dictionary_marker,*dictionary_parser_marker;
    const vr_dictionary_import_owner *dictionary_owner;
    int64_t dictionary_deadline;
    uint64_t dictionary_body_length;
    bool dictionary_length_known,dictionary_no_body_delivered,dictionary_framing_exact;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_INVENTORY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_INVENTORY_EFFECTS == 1
    const unsigned char *inventory_marker;
    const vr_inventory_owner *inventory_owner;
    int64_t inventory_deadline;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS == 1
    const unsigned char *knowledge_marker,*knowledge_parser_marker;
    const vr_diagnostic_route_owner *knowledge_owner;
    int64_t knowledge_deadline;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS == 1
    const unsigned char *diagnostic_marker;
    const vr_diagnostic_route_owner *diagnostic_owner;
    int64_t diagnostic_deadline;
#endif
#if defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
    const unsigned char *model_marker,*upload_parser_marker;
    const vr_snapshot_operator_input *download_owner;
    const vr_model_delete_proof *delete_owner;
    const vr_upload_operator_input *upload_owner;
    int64_t model_deadline;
    span upload_field,upload_filename;
    bool upload_first_field_present;
#endif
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
    WHISPER_DOWNLOAD,
    EMBED_DOWNLOAD,
    WHISPER_DELETE,
    EMBED_DELETE,
    WHISPER_UPLOAD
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
#if defined(VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS == 1
    {"translate_test","POST","/api/v1/subtitle/translate/test","","",VR_SUBTITLE_PARAM_NONE,TRANSLATE_TEST,BODY|WRITE|IO|DEFAULT_QUERY,SELF},
    {"test_embedding","POST","/api/v1/subtitle/embedding/test","","",VR_SUBTITLE_PARAM_NONE,EMBED_TEST,BODY|WRITE|IO|DEFAULT_QUERY,SELF},
    {"test_external_whisper","POST","/api/v1/subtitle/asr/external/test","","",VR_SUBTITLE_PARAM_NONE,ASR_EXTERNAL,BODY|WRITE|IO|DEFAULT_QUERY,SELF},
    {"test_groq_whisper","POST","/api/v1/subtitle/asr/groq/test","","",VR_SUBTITLE_PARAM_NONE,ASR_GROQ,BODY|WRITE|IO|DEFAULT_QUERY,SELF},
    {"test_cloudflare_workers_ai","POST","/api/v1/subtitle/asr/cloudflare/test","","",VR_SUBTITLE_PARAM_NONE,ASR_CF,BODY|WRITE|IO|DEFAULT_QUERY,SELF},
#else
    {"translate_test","POST","/api/v1/subtitle/translate/test","","",VR_SUBTITLE_PARAM_NONE,TRANSLATE_TEST,BODY,DIRECT},
    {"test_embedding","POST","/api/v1/subtitle/embedding/test","","",VR_SUBTITLE_PARAM_NONE,EMBED_TEST,BODY,NO_LANE},
    {"test_external_whisper","POST","/api/v1/subtitle/asr/external/test","","",VR_SUBTITLE_PARAM_NONE,ASR_EXTERNAL,BODY,NO_LANE},
    {"test_groq_whisper","POST","/api/v1/subtitle/asr/groq/test","","",VR_SUBTITLE_PARAM_NONE,ASR_GROQ,BODY,NO_LANE},
    {"test_cloudflare_workers_ai","POST","/api/v1/subtitle/asr/cloudflare/test","","",VR_SUBTITLE_PARAM_NONE,ASR_CF,BODY,NO_LANE},
#endif
    {"test_model_download_proxy","POST","/api/v1/subtitle/models/proxy/test","","",VR_SUBTITLE_PARAM_NONE,PROXY_TEST,BODY,NO_LANE},
    {"download_whisper_model","POST","/api/v1/subtitle/models/download","","",VR_SUBTITLE_PARAM_NONE,WHISPER_DOWNLOAD,BODY,NO_LANE},
#if defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
    {"download_embedding_model","POST","/api/v1/subtitle/embedding/models/download","","",VR_SUBTITLE_PARAM_NONE,EMBED_DOWNLOAD,BODY|WRITE|IO|DESTRUCTIVE|DEFAULT_QUERY,SELF},
    {"delete_whisper_model","DELETE","/api/v1/subtitle/models/","","name",VR_SUBTITLE_PARAM_STRING,WHISPER_DELETE,WRITE|IO|DESTRUCTIVE|DEFAULT_QUERY,NO_LANE},
    {"delete_embedding_model","DELETE","/api/v1/subtitle/embedding/models/","","name",VR_SUBTITLE_PARAM_STRING,EMBED_DELETE,WRITE|IO|DESTRUCTIVE|DEFAULT_QUERY,NO_LANE},
#endif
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
        }else{
            bool alnum=(c>='0'&&c<='9')||(c>='a'&&c<='z')||(c>='A'&&c<='Z');
            bool model=op->op==WHISPER_DELETE||op->op==EMBED_DELETE;
            if(model&&(parameter>64U||(!i&&!alnum)))return false;
            if(!alnum&&c!='_'&&c!='-'&&(!model||c!='.'))return false;
        }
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
static bool authorize_request(vr_db_pool *db,const vr_config *config,
    vr_subtitle_browser_request *request,vr_subtitle_browser_result *out){
    if(!request||request->marker!=&authority||!db||!config||
       request->database!=db||request->config!=config||stopped(request)||
       !request->method.bytes||!request->method.length||request->method.length>6U||
       !request->raw_target.bytes||!request->raw_target.length||request->raw_target.length>VR_SUBTITLE_GATEWAY_TARGET_CAP||
       !single_header(request->authorization)||!single_header(request->browser_token)||!single_header(request->cookie))return false;
    bool unused=false;if(!atomic_compare_exchange_strong(&request->consumed,&unused,true))return false;
    vr_error error;vr_error_clear(&error);
    if(!vr_auth_request_authorized(db,config,request->authorization.bytes,request->browser_token.bytes,request->cookie.bytes,&error)){
        rejected(out,401,false);return false;
    }
    return true;
}
#if defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
static bool model_ready(const vr_subtitle_browser_request *r){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return false;
    int64_t now=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    return r->model_marker==&model_authority&&secondary(WRITE|IO|DESTRUCTIVE)&&
        now>=0&&now<r->model_deadline&&!stopped(r);
}
static bool writes_enabled(void){
    const char *v=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    return v&&(!strcmp(v,"1")||!strcmp(v,"true"));
}
#endif
#endif
void vr_subtitle_browser_dispatch(vr_db_pool *db,const vr_config *config,
    vr_subtitle_browser_request *request,vr_subtitle_browser_result *out){
    if(!fresh(out))return;held(out);
#if !defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) || VR_WITH_SUBTITLE_BROWSER_BRIDGE != 1
    (void)db;(void)config;(void)request;
#else
    if(!authorize_request(db,config,request,out))return;
    vr_error error;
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
    void *retained_model=NULL;unsigned retained_kind=0;
    bool ownership_uncertain=false,effect_confirmed=false;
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
#if defined(VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DIAGNOSTIC_EFFECTS == 1
        case TRANSLATE_TEST:case EMBED_TEST:case ASR_EXTERNAL:case ASR_GROQ:case ASR_CF:
            if(request->diagnostic_marker==&diagnostic_authority&&request->diagnostic_owner&&lane&&
               secondary(WRITE|IO)&&!stopped(request)){
                vr_diagnostic_route_kind kind=op->op==TRANSLATE_TEST?VR_DIAG_ROUTE_TRANSLATE:
                    op->op==EMBED_TEST?VR_DIAG_ROUTE_EMBEDDING:op->op==ASR_EXTERNAL?VR_DIAG_ROUTE_ASR_EXTERNAL:
                    op->op==ASR_GROQ?VR_DIAG_ROUTE_ASR_GROQ:VR_DIAG_ROUTE_ASR_CLOUDFLARE;
                vr_diagnostic_route_result result={0};
                vr_subtitle_diagnostic_route_execute(kind,db,lane,request->diagnostic_owner,body,n,
                    request->diagnostic_deadline,request->cancel,&result);
                status=(int)result.status;plain=result.plain;payload=result.body;
                if(result.ownership_uncertain){ownership_uncertain=true;retained_kind=4U;status=501;}
            }
            break;
#else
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
#endif
        case PROXY_TEST:
            status=vr_subtitle_model_proxy_test_preflight(body,n,request->cancel,&payload,&plain);
            break;
        case WHISPER_DOWNLOAD:
        case EMBED_DOWNLOAD:
#if defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
            if(model_ready(request)&&lane&&(!plan.query_present||!plan.query_length)&&request->download_owner&&
               request->download_owner->settings_db==db&&request->download_owner->settings_lane==lane&&
               request->download_owner->embedding_root==(op->op==EMBED_DOWNLOAD)){
                vr_snapshot_operator_input owner=*request->download_owner;
                owner.authenticated=true;owner.canonical_raw=true; /* actual private B140 auth/raw proof */
                vr_model_download_route_result result={0};
                (void)vr_model_download_route_execute(op->op==EMBED_DOWNLOAD,body,n,&owner,
                    request->model_deadline,request->cancel,&result);
                status=(int)result.status;plain=result.plain;payload=result.body;
                retained_model=result.staging.retained_tx;ownership_uncertain=result.staging.ownership_uncertain;
                if(ownership_uncertain||retained_model){ownership_uncertain=true;retained_kind=1U;status=501;}
                effect_confirmed=result.staging.promoted; /* preserve promotion even if cleanup uncertain */
            }
#else
            if(op->op==WHISPER_DOWNLOAD)
                status=vr_subtitle_model_download_preflight(body,n,request->cancel,&payload,&plain);
#endif
            break;
        case WHISPER_DELETE:
        case EMBED_DELETE:
#if defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
            if(model_ready(request)&&request->delete_owner){
                vr_model_delete_retained *retained=NULL;const char *response=NULL;
                status=(int)vr_subtitle_model_delete_owned(op->op==EMBED_DELETE,true,true,writes_enabled(),
                    id,plan.parameter_length,request->delete_owner,request->model_deadline,request->cancel,&retained,&response);
                if(retained){retained_model=retained;retained_kind=2U;ownership_uncertain=true;status=501;}
                else if(status==200){
                    effect_confirmed=true; /* confirmed idempotent missing is also success */
                    payload=response?strdup(response):NULL;if(!payload)status=500;
                }
            }
#endif
            break;
        case WHISPER_UPLOAD: /* separate streaming worker only, never generic JSON dispatch */
            break;
    }
    if(locked)(void)pthread_mutex_unlock(lane);
    /* Keep confirmed commit receipt even if cancellation raced completion;
     * owner must never interpret transport disconnect as execution rollback. */
    (void)detail;
    finish(out,status,plain,payload);
    out->retained_model=retained_model;out->retained_kind=retained_kind;
    out->model_ownership_uncertain=ownership_uncertain;out->model_effect_confirmed=effect_confirmed;
#endif
}


/* B204: native-only scheduler pause admission, separate from queue settings
 * and generic browser dispatch. No active route or authority issuer. */
static bool queue_pause_authority_available(void){return false;}
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE) && VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE == 1
static int pause_payload(span body,bool *paused){
    yyjson_doc *doc=yyjson_read(body.bytes?body.bytes:"",body.length,0);
    if(!doc)return 400;
    yyjson_val *root=yyjson_doc_get_root(doc),*value=NULL;
    if(yyjson_is_obj(root)&&yyjson_obj_size(root)==1U){
        yyjson_obj_iter it=yyjson_obj_iter_with(root);
        yyjson_val *key=yyjson_obj_iter_next(&it);
        if(key&&yyjson_get_len(key)==6U&&!memcmp(yyjson_get_str(key),"paused",6U))
            value=yyjson_obj_iter_get_val(key);
    }else if(yyjson_is_arr(root)&&yyjson_arr_size(root)==1U){
        /* serde's derived single-field struct also accepts positional input. */
        value=yyjson_arr_get_first(root);
    }
    bool valid=yyjson_is_bool(value);
    if(valid)*paused=yyjson_get_bool(value);
    yyjson_doc_free(doc);
    return valid?200:422;
}
static bool pause_cell(vr_db_result *r,size_t col,const char *s){
    size_t n=0;const char *v=vr_db_result_value(r,0,col,&n);
    return v&&n==strlen(s)&&!memcmp(v,s,n);
}
static bool pause_row_shape(vr_db_result *r,size_t cols,size_t rows){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&
        vr_db_result_columns(r)==cols&&vr_db_result_rows(r)==rows;
}
static bool pause_owner_current(const queue_pause_owner *owner,vr_db_pool *db,const vr_config *cfg,
    const vr_subtitle_browser_request *request){
    struct stat m,n;
    return owner&&owner==pause_registered&&owner->marker==&queue_pause_marker&&!owner->tainted&&
        request&&request->queue_pause_effect_owner==owner&&owner->request==request&&
        db&&cfg&&owner->database==db&&owner->config==cfg&&request->database==db&&request->config==cfg&&
        owner->pid==getpid()&&pthread_equal(owner->thread,pthread_self())&&
        owner->private_db&&owner->private_namespaces&&owner->sole_client&&
        owner->system_id[0]&&memchr(owner->system_id,0,sizeof(owner->system_id))&&
        owner->db_marker[0]&&memchr(owner->db_marker,0,sizeof(owner->db_marker))&&
        !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&
        m.st_dev==owner->mnt_dev&&m.st_ino==owner->mnt_ino&&
        n.st_dev==owner->net_dev&&n.st_ino==owner->net_ino;
}
static bool pause_identity(vr_db_transaction *tx,const queue_pause_owner *owner,vr_error *e){
    const char *const bind[]={owner->system_id,owner->db_marker};
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,
        "SELECT (current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b204.synthetic.queue_pause' AND value_json=to_jsonb($2::text))"
        " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
        " AND backend_type='client backend' AND pid<>pg_backend_pid()))::text",2,bind,&r,e)&&
        pause_row_shape(r,1U,1U)&&pause_cell(r,0,"true");
    vr_db_result_free(r);return ok;
}
static bool pause_begin(vr_db_pool *db,const queue_pause_owner *owner,vr_db_transaction **tx,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_begin(db,tx,e)&&
        vr_db_transaction_query(*tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&r,e);
    vr_db_result_free(r);
    return ok&&pause_identity(*tx,owner,e);
}
static bool pause_preauth(queue_pause_owner *owner,vr_db_pool *db,const vr_config *cfg,
    const vr_subtitle_browser_request *request){
    if(!pause_owner_current(owner,db,cfg,request)||stopped(request))return false;
    bool unused=false;
    if(!atomic_compare_exchange_strong(&owner->consumed,&unused,true))return false;
    vr_db_transaction *tx=NULL;vr_error e={0};
    if(!pause_begin(db,owner,&tx,&e)||!pause_owner_current(owner,db,cfg,request)||stopped(request)){
        if(tx)vr_db_transaction_rollback(tx);return false;
    }
    bool committed=vr_db_transaction_commit(tx,&e);
    if(!committed){owner->tainted=true;return false;}
    return pause_owner_current(owner,db,cfg,request)&&!stopped(request);
}
static bool pause_readback(queue_pause_owner *owner,vr_db_pool *db,const vr_config *cfg,
    const vr_subtitle_browser_request *request,bool *paused,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,value=false;
    if(!pause_owner_current(owner,db,cfg,request)||stopped(request))return false;
    if(!pause_begin(db,owner,&tx,e)||!pause_owner_current(owner,db,cfg,request)||stopped(request))goto done;
    if(!vr_db_transaction_query(tx,
        "SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings"
        " WHERE key='workflow.global_pause'),false)::text",0,NULL,&r,e)||!pause_row_shape(r,1U,1U))goto done;
    value=pause_cell(r,0,"true");
    if(!value&&!pause_cell(r,0,"false"))goto done;
    if(!pause_owner_current(owner,db,cfg,request)||!pause_identity(tx,owner,e)||stopped(request))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok){owner->tainted=true;goto done;}
    ok=pause_owner_current(owner,db,cfg,request)&&!stopped(request);
    if(ok)*paused=value;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static int pause_transaction(vr_db_pool *db,const vr_config *cfg,const vr_subtitle_browser_request *request,
    queue_pause_owner *owner,bool paused,vr_subtitle_browser_queue_pause_result *out){
    vr_db_transaction *tx=NULL;vr_db_result *prior=NULL,*r=NULL;
    vr_error e={0};int status=500;
    unsigned long affected=0;bool same=false;
    const char *value=paused?"true":"false";
    const char *const bind[]={value};
    if(stopped(request)||!pause_owner_current(owner,db,cfg,request))return 503;
    /* Bounded lock contention is a conservative hold. A transport failure
     * is not proof of cancellation; the caller must retain the owner. */
    if(!pause_begin(db,owner,&tx,&e))goto done;
    if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&r,&e)||
       !pause_row_shape(r,1U,1U))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,
        "SELECT version::text, (value_json=jsonb_build_object('paused',$1::boolean))::text, updated_at::text"
        " FROM app_settings WHERE key='workflow.global_pause' FOR UPDATE",1,bind,&prior,&e)||
        !prior||vr_db_result_type(prior)!=VR_DB_RESULT_ROWS||vr_db_result_columns(prior)!=3U||vr_db_result_rows(prior)>1U)goto done;
    bool existed=vr_db_result_rows(prior)==1U;
    if(existed){
        if(vr_db_result_is_null(prior,0,0)||vr_db_result_is_null(prior,0,1)||
           vr_db_result_is_null(prior,0,2))goto done;
        same=pause_cell(prior,1U,"true");
        if(!same&&!pause_cell(prior,1U,"false"))goto done;
    }
    if(stopped(request)||!pause_owner_current(owner,db,cfg,request)||
       !pause_identity(tx,owner,&e)){status=503;goto done;}
    out->mutation_attempted=true;
    /* Exact original scheduler upsert. Replacing the JSON object resets
     * automatic samples. Equal JSON is a true no-op: no version/time bump. */
    if(!vr_db_transaction_query(tx,
        "INSERT INTO app_settings(key,value_json,version) VALUES('workflow.global_pause',jsonb_build_object('paused',$1::boolean),1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()"
        " WHERE app_settings.value_json IS DISTINCT FROM EXCLUDED.value_json",1,bind,&r,&e)||
        !vr_db_result_affected_rows(r,&affected)||affected!=(same?0UL:1UL))goto done;
    vr_db_result_free(r);r=NULL;
    const char *const proof[]={value,existed?vr_db_result_value(prior,0,0,NULL):NULL,
        same?"true":"false",existed?vr_db_result_value(prior,0,2,NULL):NULL};
    if(!vr_db_transaction_query(tx,
        "SELECT (value_json=jsonb_build_object('paused',$1::boolean)"
        " AND version=CASE WHEN $2::integer IS NULL THEN 1 WHEN $3::boolean THEN $2::integer ELSE $2::integer+1 END"
        " AND CASE WHEN $3::boolean THEN updated_at=$4::timestamptz ELSE updated_at=now() END)::text"
        " FROM app_settings WHERE key='workflow.global_pause' FOR UPDATE",4,proof,&r,&e)||
        !pause_row_shape(r,1U,1U)||!pause_cell(r,0,"true"))goto done;
    vr_db_result_free(r);r=NULL;
    if(stopped(request)||!pause_owner_current(owner,db,cfg,request)||
       !pause_identity(tx,owner,&e)){status=503;goto done;}
    bool committed=vr_db_transaction_commit(tx,&e);tx=NULL;
    if(!committed){out->ownership_uncertain=true;owner->tainted=true;goto done;}
    out->commit_confirmed=true;
    /* Match Rust's separate post-COMMIT scheduler read. A later state is
     * authoritative, not the request. A stopped/stale owner never delivers
     * success; commit evidence survives cancellation/read failure. */
    bool observed=false;
    if(!pause_readback(owner,db,cfg,request,&observed,&e)){
        status=503;owner->tainted=true;goto done;
    }
    literal(&out->reply,200U,"application/json",observed?"{\"paused\":true}":"{\"paused\":false}");
    status=200;
done:
    vr_db_result_free(prior);vr_db_result_free(r);
    if(tx){
        vr_db_transaction_rollback(tx);
        /* Existing rollback interface is void: after any attempted write
         * the receipt is unresolved, even if an error was definite. */
        if(out->mutation_attempted){out->ownership_uncertain=true;owner->tainted=true;}
    }
    return out->ownership_uncertain?501:status;
}
#endif
void vr_subtitle_browser_queue_pause_dispatch(vr_db_pool *db,const vr_config *config,
    vr_subtitle_browser_request *request,vr_subtitle_browser_queue_pause_result *out){
    if(!out||!fresh(&out->reply)||out->reply.content_type||out->reply.allow||out->reply.retained_kind||
       out->mutation_attempted||out->commit_confirmed||out->ownership_uncertain)return;
    held(&out->reply);
    if(!queue_pause_authority_available())return; /* before inputs/auth/DB even if manually compiled */
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE) && VR_WITH_SUBTITLE_BROWSER_QUEUE_PAUSE == 1
    if(!request||!secondary(WRITE))return;
    queue_pause_owner *owner=request->queue_pause_effect_owner;
    if(!pause_preauth(owner,db,config,request)||!authorize_request(db,config,request,&out->reply)||
       !pause_owner_current(owner,db,config,request)||stopped(request))return;
    const vr_subtitle_gateway_proof proof={.trusted_complete_raw_target=true,.browser_authenticated=true};
    vr_subtitle_gateway_plan plan=vr_subtitle_gateway_classify(&proof,request->method.bytes,
        request->method.length,request->raw_target.bytes,request->raw_target.length);
    static const route op={"queue_pause_put","PUT","/api/v1/subtitle/task_queue/pause","","",
        VR_SUBTITLE_PARAM_NONE,QUEUE_PUT,BODY|WRITE,NO_LANE};
    if(plan.decision!=VR_SUBTITLE_GATEWAY_HANDLER_PLAN||!plan.handler||strcmp(plan.handler,op.handler)||
       plan.query_present||!literal_route(request,&plan,&op))return;
    if(stopped(request)){rejected(&out->reply,503,false);return;}
    if(!json_media(request->content_type)){rejected(&out->reply,415,true);return;}
    if(request->body.length>BODY_MAX){rejected(&out->reply,413,true);return;}
    if(request->body.length&&!request->body.bytes)return;
    bool paused=false;int status=pause_payload(request->body,&paused);
    if(status!=200){rejected(&out->reply,status,true);return;}
    status=pause_transaction(db,config,request,owner,paused,out);
    if(status!=200)rejected(&out->reply,status,false);
#else
    (void)db;(void)config;(void)request;
#endif
}

static bool inventory_browser_authority(void){return false;}
void vr_subtitle_browser_inventory_dispatch(vr_db_pool *db,const vr_config *config,vr_subtitle_browser_request *request,
    vr_subtitle_browser_result *out){
    if(!fresh(out))return;held(out);
    if(!inventory_browser_authority())return; /* before raw/auth/DB/env/FS */
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_INVENTORY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_INVENTORY_EFFECTS == 1
    if(!request||request->inventory_marker!=&inventory_browser_marker||!request->inventory_owner||
       !secondary(WRITE|IO)||!authorize_request(db,config,request,out))return;
    const vr_subtitle_gateway_proof proof={.trusted_complete_raw_target=true,.browser_authenticated=true};
    vr_subtitle_gateway_plan plan=vr_subtitle_gateway_classify(&proof,request->method.bytes,
        request->method.length,request->raw_target.bytes,request->raw_target.length);
    static const route inventory_routes[]={
        {"list_embedding_models","GET","/api/v1/subtitle/embedding/models","","",VR_SUBTITLE_PARAM_NONE,EMBED_LIST,IO,SELF},
        {"list_embedding_models_for_dir","POST","/api/v1/subtitle/embedding/models/list","","",VR_SUBTITLE_PARAM_NONE,EMBED_LIST,BODY|IO,SELF},
        {"list_whisper_models","GET","/api/v1/subtitle/models","","",VR_SUBTITLE_PARAM_NONE,WHISPER_LIST,IO,SELF}
    };
    if(plan.decision!=VR_SUBTITLE_GATEWAY_HANDLER_PLAN||!plan.handler||plan.query_length||stopped(request))return;
    size_t i=0;while(i<sizeof(inventory_routes)/sizeof(inventory_routes[0])&&strcmp(plan.handler,inventory_routes[i].handler))++i;
    if(i>=sizeof(inventory_routes)/sizeof(inventory_routes[0])||!literal_route(request,&plan,&inventory_routes[i]))return;
    vr_inventory_kind k=i==0U?VR_INVENTORY_EMBEDDING_GET:i==1U?VR_INVENTORY_EMBEDDING_POST:VR_INVENTORY_WHISPER_GET;
    if(!vr_inventory_owner_ready(request->inventory_owner,k,db,request->shared_lane))return;
    if(k==VR_INVENTORY_EMBEDDING_POST){
        if(!json_media(request->content_type)){rejected(out,415,true);return;}
        if(request->body.length>BODY_MAX){rejected(out,413,true);return;}
        if(request->body.length&&!request->body.bytes)return;
    }else if(request->body.length)return;
    vr_inventory_result result={0};
    vr_model_inventory_execute(k,db,request->shared_lane,request->inventory_owner,
        request->body.bytes,request->body.length,request->inventory_deadline,request->cancel,&result);
    if(result.retained||result.ownership_uncertain){
        free(result.body);held(out);out->retained_kind=6U;out->retained_model=result.retained;
        out->model_ownership_uncertain=true;return;
    }
    finish(out,(int)result.status,result.plain,result.body);
#else
    (void)db;(void)config;(void)request;
#endif
}

static bool knowledge_authority_available(void){return false;}
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS == 1
/* Exact simple unquoted boundary only; general Multer syntax held.
 * Private parser proof already owns complete body+framing. */
static const char *knowledge_boundary(span h){
    static const char prefix[]="multipart/form-data;",parameter[]="boundary=";
    if(!single_header(h)||h.length<=sizeof(prefix)-1U||strncasecmp(h.bytes,prefix,sizeof(prefix)-1U))return NULL;
    const char *p=h.bytes+sizeof(prefix)-1U,*end=h.bytes+h.length;
    while(p<end&&*p==' ')++p;
    if((size_t)(end-p)<=sizeof(parameter)-1U||strncasecmp(p,parameter,sizeof(parameter)-1U))return NULL;
    p+=sizeof(parameter)-1U;size_t n=(size_t)(end-p);
    if(!n||n>70U)return NULL;
    for(size_t i=0;i<n;++i){unsigned char c=(unsigned char)p[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'))return NULL;
    }
    return p;
}
static bool knowledge_writes(void){
    const char *v=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    return v&&(!strcmp(v,"1")||!strcmp(v,"true"));
}
#endif
void vr_subtitle_browser_knowledge_dispatch(vr_db_pool *db,const vr_config *config,vr_subtitle_browser_request *request,
    vr_subtitle_browser_result *out){
    if(!fresh(out))return;held(out);
    if(!knowledge_authority_available())return; /* before auth/DB/env/input */
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_KNOWLEDGE_EFFECTS == 1
    if(!request||request->knowledge_marker!=&knowledge_authority||!secondary(WRITE|IO)||
       !vr_knowledge_snapshot_owner(request->knowledge_owner,db,request->shared_lane)||
       !vr_knowledge_term_active(request->cancel,request->knowledge_deadline)||
       !authorize_request(db,config,request,out))return;
    const vr_subtitle_gateway_proof proof={.trusted_complete_raw_target=true,.browser_authenticated=true};
    vr_subtitle_gateway_plan plan=vr_subtitle_gateway_classify(&proof,request->method.bytes,
        request->method.length,request->raw_target.bytes,request->raw_target.length);
    static const route knowledge_routes[]={
        {"upsert_knowledge_item_view","POST","/api/v1/subtitle/knowledge/items","","",VR_SUBTITLE_PARAM_NONE,KNOW_LIST,BODY|WRITE|IO,SELF},
        {"rebuild_knowledge_embeddings_view","POST","/api/v1/subtitle/knowledge/rebuild-embeddings","","",VR_SUBTITLE_PARAM_NONE,KNOW_LIST,BODY|WRITE|IO,SELF},
        {"promote_dictionary_entry_view","POST","/api/v1/subtitle/dictionaries/promote","","",VR_SUBTITLE_PARAM_NONE,DICT_PROMOTE,BODY|WRITE|IO,SELF},
        {"import_knowledge_items_view","POST","/api/v1/subtitle/knowledge/import","","",VR_SUBTITLE_PARAM_NONE,KNOW_LIST,WRITE|IO,SELF}
    };
    if(plan.decision!=VR_SUBTITLE_GATEWAY_HANDLER_PLAN||!plan.handler||plan.query_length||stopped(request))return;
    size_t i=0;while(i<sizeof(knowledge_routes)/sizeof(knowledge_routes[0])&&strcmp(plan.handler,knowledge_routes[i].handler))++i;
    if(i>=sizeof(knowledge_routes)/sizeof(knowledge_routes[0])||!literal_route(request,&plan,&knowledge_routes[i]))return;
    const char *body=request->body.bytes;size_t n=request->body.length;
    if(n&&!body)return;
    const char *boundary=NULL;
    if(i==3U){
        if(request->knowledge_parser_marker!=&knowledge_parser_authority)return;
        boundary=knowledge_boundary(request->content_type);if(!boundary)return;
        if(n>VR_KNOWLEDGE_IMPORT_BODY_MAX){rejected(out,413,false);return;}
    }else{
        if(!json_media(request->content_type)){rejected(out,415,true);return;}
        if(n>BODY_MAX){rejected(out,413,true);return;}
    }
    if(!body)body="";
    vr_knowledge_effects effects={0};vr_error error={0};
    yyjson_mut_doc *doc=NULL;char *payload=NULL;const char *detail=NULL;bool plain=false;int status=501;
    const vr_diagnostic_route_owner *owner=request->knowledge_owner;pthread_mutex_t *lane=request->shared_lane;
    const atomic_bool *cancel=request->cancel;int64_t deadline=request->knowledge_deadline;
    if(i==0U){
        char id[37]={0};
        status=vr_knowledge_item_execute(db,body,n,owner,lane,&effects,cancel,deadline,id,&detail,&error);
        if(status==200){
            char receipt[64];int len=snprintf(receipt,sizeof(receipt),"{\"id\":\"%s\"}",id);
            if(strlen(id)!=36U||len<0||(size_t)len>=sizeof(receipt)||!(payload=strdup(receipt)))status=500;
        }
    }else if(i==1U){
        vr_knowledge_rebuild_input input={0};char *preflight=NULL;
        status=vr_knowledge_rebuild_parse(body,n,knowledge_writes(),cancel,&input,&preflight,&plain);
        free(preflight);
        if(status==200)status=vr_knowledge_rebuild_execute(db,input.item_type,input.status,input.limit,
            owner,lane,&effects,cancel,deadline,&doc,&error);
        vr_knowledge_rebuild_input_clear(&input);
    }else if(i==2U){
        status=vr_dictionary_promote_execute(db,body,n,owner,lane,&effects,cancel,deadline,&payload,&error);
    }else if(!knowledge_writes())status=409;
    else{
        vr_knowledge_import_batch batch={0};
        status=vr_knowledge_import_parse_batch(boundary,body,n,cancel,&batch,&detail);
        if(status==200)status=vr_knowledge_import_execute_rows(db,batch.format,yyjson_doc_get_root(batch.rows),
            batch.lang,batch.lang_len,batch.domain,batch.domain_len,owner,lane,&effects,cancel,deadline,&doc,&error);
        vr_knowledge_import_batch_clear(&batch);
    }
    if(status==200&&doc&&!payload){payload=yyjson_mut_write(doc,0U,NULL);if(!payload)status=500;}
    yyjson_mut_doc_free(doc);(void)detail;
    /* Known partial commits survive even if later row/receipt fails;
     * unknown ownership must not emit success or be auto-retried. */
    if(effects.uncertain)status=501;
    finish(out,status,plain,payload);
    out->model_effect_confirmed=effects.commits!=0;
    if(effects.uncertain){out->model_ownership_uncertain=true;out->retained_kind=5U;}
#else
    (void)db;(void)config;(void)request;
#endif
}

#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
#define UPLOAD_CHUNK_MAX (256U*1024U)
struct vr_subtitle_browser_upload {
    const unsigned char *marker;
    vr_model_upload_draft *ticket;
    const atomic_bool *cancel,*stopping;
    uint64_t next_sequence;
    bool retained;
};
struct vr_subtitle_browser_upload_event {
    const unsigned char *marker;
    vr_subtitle_browser_upload *owner;
    uint64_t sequence;
    span bytes;
    bool terminal,first_field_complete;
    atomic_bool consumed;
};
static const route upload_route={"upload_whisper_model","POST","/api/v1/subtitle/models/upload","","",
    VR_SUBTITLE_PARAM_NONE,WHISPER_UPLOAD,WRITE|IO|DESTRUCTIVE,NO_LANE};
static bool multipart_media(span h){
    static const char prefix[]="multipart/form-data;",parameter[]="boundary=";
    if(!single_header(h)||h.length<=sizeof(prefix)-1U||strncasecmp(h.bytes,prefix,sizeof(prefix)-1U))return false;
    const char *p=h.bytes+sizeof(prefix)-1U,*end=h.bytes+h.length;
    while(p<end&&*p==' ')++p;
    if((size_t)(end-p)<=sizeof(parameter)-1U||strncasecmp(p,parameter,sizeof(parameter)-1U))return false;
    p+=sizeof(parameter)-1U;size_t n=(size_t)(end-p);
    if(!n||n>70U)return false;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)p[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'))return false;
    }
    return true;
}
static bool upload_query(const vr_subtitle_browser_request *r,const vr_subtitle_gateway_plan *p,vr_model_upload_text *name){
    *name=(vr_model_upload_text){0};
    if(!p->query_present||p->query_length<6U||p->query_length>69U)return false;
    const char *query=r->raw_target.bytes+p->query_offset;
    if(memcmp(query,"name=",5U))return false;
    size_t n=p->query_length-5U;const char *s=query+5U;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        bool alnum=(c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');
        if(!alnum&&(!i||(c!='-'&&c!='_'&&c!='.')))return false;
    }
    *name=(vr_model_upload_text){s,n};return true;
}
static bool upload_stopped(const vr_subtitle_browser_upload *s){
    return !s->cancel||!s->stopping||atomic_load(s->cancel)||atomic_load(s->stopping);
}
static void retain_upload(vr_subtitle_browser_upload *s,vr_subtitle_browser_result *r){
    s->retained=true;s->cancel=NULL;s->stopping=NULL;
    vr_model_upload_draft_retain_uncertain(s->ticket);
    held(r);r->retained_kind=3U;r->model_ownership_uncertain=true;
    /* Caller retains exact stream via **owned. No second owner pointer. */
}
static bool consume_event(vr_subtitle_browser_upload *s,vr_subtitle_browser_upload_event *e,bool terminal){
    if(!s||s->marker!=&upload_stream_authority||s->retained||!s->ticket||
       !e||e->marker!=&upload_event_authority||e->owner!=s||e->terminal!=terminal||
       e->sequence!=s->next_sequence||s->next_sequence==UINT64_MAX||
       (terminal?e->bytes.length!=0U:(!e->bytes.bytes||!e->bytes.length||e->bytes.length>UPLOAD_CHUNK_MAX)))return false;
    bool unused=false;
    if(!atomic_compare_exchange_strong(&e->consumed,&unused,true))return false;
    ++s->next_sequence;return true;
}
#endif

void vr_subtitle_browser_upload_begin(vr_db_pool *db,const vr_config *config,vr_subtitle_browser_request *request,
    vr_subtitle_browser_upload **owned,vr_subtitle_browser_result *out){
    if(!fresh(out)||!owned||*owned)return;
    held(out);
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
    if(!authorize_request(db,config,request,out)||!model_ready(request)||
       request->upload_parser_marker!=&upload_parser_authority||!request->upload_owner)return;
    const vr_subtitle_gateway_proof proof={.trusted_complete_raw_target=true,.browser_authenticated=true};
    vr_subtitle_gateway_plan plan=vr_subtitle_gateway_classify(&proof,request->method.bytes,
        request->method.length,request->raw_target.bytes,request->raw_target.length);
    if(plan.decision!=VR_SUBTITLE_GATEWAY_HANDLER_PLAN||!plan.handler||
       strcmp(plan.handler,upload_route.handler)||!literal_route(request,&plan,&upload_route))return;
    vr_model_upload_text name={0};
    if(!upload_query(request,&plan,&name)||request->body.length||
       !multipart_media(request->content_type))return;
    if(request->upload_field.length>4096U||request->upload_filename.length>4096U||
       (request->upload_first_field_present&&(!request->upload_field.bytes||!request->upload_filename.bytes)))return;
    vr_subtitle_browser_upload *s=calloc(1,sizeof(*s));
    if(!s){rejected(out,500,false);return;}
    s->marker=&upload_stream_authority;s->cancel=request->cancel;s->stopping=request->stopping;
    vr_model_upload_admission admission={.authenticated=true,.canonical_raw_route=true,
        .query_extracted=true,.multipart_extracted=true,.writes_enabled=writes_enabled(),
        .first_field_present=request->upload_first_field_present,.name=name,
        .field={request->upload_field.bytes,request->upload_field.length},
        .filename={request->upload_filename.bytes,request->upload_filename.length}};
    const char *detail=NULL;
    unsigned status=vr_model_upload_draft_begin_qualified(&admission,request->upload_owner,
        request->model_deadline,request->cancel,&s->ticket,&detail);
    (void)detail;
    if(status==100U&&s->ticket&&!vr_model_upload_draft_retained(s->ticket)){
        *owned=s;literal(out,100U,"application/json",NULL);return;
    }
    if(s->ticket||status==100U){
        *owned=s;retain_upload(s,out);return;
    }
    free(s);rejected(out,(int)status,false);
#else
    (void)db;(void)config;(void)request;
#endif
}
void vr_subtitle_browser_upload_feed(vr_subtitle_browser_upload **owned,vr_subtitle_browser_upload_event *event,
    vr_subtitle_browser_result *out){
    if(!fresh(out)||!owned||!*owned)return;
    held(out);
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
    vr_subtitle_browser_upload *s=*owned;
    if(!consume_event(s,event,false))return;
    if(upload_stopped(s)){
        if(!vr_subtitle_browser_upload_abort(owned)){retain_upload(s,out);return;}
        rejected(out,503,false);return;
    }
    const char *detail=NULL;
    unsigned status=vr_model_upload_draft_feed(&s->ticket,(const unsigned char*)event->bytes.bytes,event->bytes.length,&detail);
    (void)detail;
    if(status==100U&&s->ticket&&!vr_model_upload_draft_retained(s->ticket)){literal(out,100U,"application/json",NULL);return;}
    if(s->ticket||status==100U){retain_upload(s,out);return;}
    *owned=NULL;free(s);rejected(out,(int)status,false);
#else
    (void)event;
#endif
}
void vr_subtitle_browser_upload_finish(vr_subtitle_browser_upload **owned,vr_subtitle_browser_upload_event *event,
    vr_subtitle_browser_result *out){
    if(!fresh(out)||!owned||!*owned)return;
    held(out);
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
    vr_subtitle_browser_upload *s=*owned;
    if(!consume_event(s,event,true))return;
    if(upload_stopped(s)){
        if(!vr_subtitle_browser_upload_abort(owned)){retain_upload(s,out);return;}
        rejected(out,503,false);return;
    }
    char *payload=NULL;const char *detail=NULL;
    bool committed=false;
    unsigned status=vr_model_upload_draft_finish_evidence(&s->ticket,event->first_field_complete,&payload,&detail,&committed);
    (void)detail;
    if(s->ticket||(status==200U&&!committed)||status==100U){
        free(payload);retain_upload(s,out);out->model_effect_confirmed=committed;return;
    }
    *owned=NULL;free(s);finish(out,(int)status,false,payload);
    /* Confirmed B159 success only after release; preserve confirmation
     * even if the outer JSON receipt allocation/validation failed. */
    out->model_effect_confirmed=committed;
#else
    (void)event;
#endif
}
bool vr_subtitle_browser_upload_abort(vr_subtitle_browser_upload **owned){
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_MODEL_EFFECTS == 1
    if(!owned||!*owned)return false;
    vr_subtitle_browser_upload *s=*owned;
    if(s->marker!=&upload_stream_authority||s->retained)return false;
    vr_model_upload_draft_abort(&s->ticket);
    if(s->ticket){s->retained=true;s->cancel=NULL;s->stopping=NULL;vr_model_upload_draft_retain_uncertain(s->ticket);return false;}
    *owned=NULL;free(s);return true;
#else
    (void)owned;return false;
#endif
}

/* B194 raw streaming dictionary owner. No constructor, no listener
 * callback, no body parser that could mint the proof. */
static bool dictionary_browser_authority(void){return false;}
static bool dictionary_result_fresh(const vr_subtitle_browser_dictionary_result *r){
    return r&&fresh(&r->reply)&&!r->archive_confirmed&&!r->commit_confirmed&&!r->uncertain;
}
void vr_subtitle_browser_dictionary_result_clear(vr_subtitle_browser_dictionary_result *r){
    if(r&&!r->uncertain&&!r->reply.model_ownership_uncertain&&!r->reply.retained_model){vr_subtitle_browser_result_clear(&r->reply);memset(r,0,sizeof(*r));}
}
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS == 1
struct vr_subtitle_browser_dictionary_stream {
    const unsigned char *marker;vr_dictionary_owned_stream *ticket;
    uint64_t next_sequence,received,expected;bool length_known,terminal,retained;
};
struct vr_subtitle_browser_dictionary_event {
    const unsigned char *marker;vr_subtitle_browser_dictionary_stream *owner;
    uint64_t sequence,offset;span bytes;
    bool terminal,framing_complete;atomic_bool consumed;
};
static const route dictionary_import_route={"import_dictionary_view","POST","/api/v1/subtitle/dictionaries/import","","",
    VR_SUBTITLE_PARAM_NONE,DICT_SOURCES,WRITE|IO|DESTRUCTIVE,SELF};
static void dictionary_result(vr_subtitle_browser_dictionary_stream *s,vr_subtitle_browser_dictionary_result *r){
    vr_dictionary_owned_evidence e=vr_dictionary_owned_state(s->ticket);
    s->retained=s->retained||e.uncertain;r->archive_confirmed=e.archive_confirmed;
    r->commit_confirmed=e.commit_confirmed;r->uncertain=s->retained;
    if(r->uncertain)held(&r->reply);
}
static bool dictionary_event(vr_subtitle_browser_dictionary_stream *s,vr_subtitle_browser_dictionary_event *e,bool terminal){
    if(!s||s->marker!=&dictionary_authority||s->retained||s->terminal||!s->ticket||
       !e||e->marker!=&dictionary_event_authority||e->owner!=s||e->terminal!=terminal||
       e->sequence!=s->next_sequence||s->next_sequence==UINT64_MAX||e->offset!=s->received||
       (terminal?(e->bytes.length!=0U||!e->framing_complete|| (s->length_known&&s->received!=s->expected)):
        (!e->bytes.bytes||!e->bytes.length||e->bytes.length>256U*1024U||e->framing_complete)))return false;
    bool unused=false;if(!atomic_compare_exchange_strong(&e->consumed,&unused,true))return false;
    ++s->next_sequence;return true;
}
#endif
void vr_subtitle_browser_dictionary_begin(vr_db_pool *db,const vr_config *config,vr_subtitle_browser_request *request,
    vr_subtitle_browser_dictionary_stream **owned,vr_subtitle_browser_dictionary_result *out){
    if(!dictionary_result_fresh(out)||!owned||*owned)return;
    held(&out->reply);if(!dictionary_browser_authority())return;
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS == 1
    if(!request||request->dictionary_marker!=&dictionary_authority||request->dictionary_parser_marker!=&dictionary_parser_authority||
       !request->dictionary_owner||!request->shared_lane||!request->dictionary_no_body_delivered||
       !request->dictionary_framing_exact||request->body.length||!secondary(WRITE|IO|DESTRUCTIVE)||
       !authorize_request(db,config,request,&out->reply))return;
    const vr_subtitle_gateway_proof proof={.trusted_complete_raw_target=true,.browser_authenticated=true};
    vr_subtitle_gateway_plan plan=vr_subtitle_gateway_classify(&proof,request->method.bytes,request->method.length,
        request->raw_target.bytes,request->raw_target.length);
    if(plan.decision!=VR_SUBTITLE_GATEWAY_HANDLER_PLAN||!plan.handler||strcmp(plan.handler,dictionary_import_route.handler)||
       plan.query_present||!literal_route(request,&plan,&dictionary_import_route)||!single_header(request->content_type))return;
    char boundary[71];if(!vr_dictionary_import_boundary(request->content_type.bytes,boundary)){rejected(&out->reply,400,false);return;}
    if(request->dictionary_length_known&&request->dictionary_body_length>VR_DICTIONARY_STREAM_MULTIPART_MAX){
        rejected(&out->reply,413,false);return;
    }
    vr_subtitle_browser_dictionary_stream *s=calloc(1,sizeof(*s));if(!s){rejected(&out->reply,500,false);return;}
    s->marker=&dictionary_authority;s->length_known=request->dictionary_length_known;s->expected=request->dictionary_body_length;
    vr_error error={0};int status=vr_dictionary_owned_begin(request->dictionary_owner,db,request->shared_lane,
        request->content_type.bytes,request->dictionary_deadline,request->cancel,request->stopping,&s->ticket,&error);
    if(status==100&&s->ticket){*owned=s;literal(&out->reply,100U,"application/json",NULL);return;}
    if(s->ticket||status==100){*owned=s;s->retained=true;dictionary_result(s,out);return;}
    free(s);rejected(&out->reply,status,false);
#else
    (void)db;(void)config;(void)request;
#endif
}
void vr_subtitle_browser_dictionary_feed(vr_subtitle_browser_dictionary_stream **owned,
    vr_subtitle_browser_dictionary_event *event,vr_subtitle_browser_dictionary_result *out){
    if(!dictionary_result_fresh(out)||!owned||!*owned)return;
    held(&out->reply);if(!dictionary_browser_authority())return;
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS == 1
    vr_subtitle_browser_dictionary_stream *s=*owned;
    if(!dictionary_event(s,event,false))return;
    uint64_t n=(uint64_t)event->bytes.length;
    int status=413;vr_error error={0};
    if(s->received<=VR_DICTIONARY_STREAM_MULTIPART_MAX&&n<=VR_DICTIONARY_STREAM_MULTIPART_MAX-s->received&&
       (!s->length_known||(s->received<=s->expected&&n<=s->expected-s->received))){
        s->received+=n;status=vr_dictionary_owned_feed(s->ticket,event->bytes.bytes,event->bytes.length,&error);
    }
    dictionary_result(s,out);if(s->retained)return;
    if(status==100){literal(&out->reply,100U,"application/json",NULL);return;}
    if(!vr_subtitle_browser_dictionary_abort(owned)){s->retained=true;dictionary_result(s,out);return;}
    rejected(&out->reply,status,false);
#else
    (void)event;
#endif
}
void vr_subtitle_browser_dictionary_finish(vr_subtitle_browser_dictionary_stream **owned,
    vr_subtitle_browser_dictionary_event *event,vr_subtitle_browser_dictionary_result *out){
    if(!dictionary_result_fresh(out)||!owned||!*owned)return;
    held(&out->reply);if(!dictionary_browser_authority())return;
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS == 1
    vr_subtitle_browser_dictionary_stream *s=*owned;
    if(!dictionary_event(s,event,true))return;
    char *payload=NULL;vr_error error={0};
    int status=vr_dictionary_owned_finish(s->ticket,&payload,&error);dictionary_result(s,out);
    if(s->retained){free(payload);return;}
    /* Terminal event consumed. No second finish, even if response absent.
     * Explicit owner acknowledge/release only, or exact prearchive abort
     * if finish was stopped before actual archive attempt. */
    if(!out->archive_confirmed&&status==503){
        if(!vr_subtitle_browser_dictionary_abort(owned)){s->retained=true;dictionary_result(s,out);free(payload);return;}
        free(payload);rejected(&out->reply,status,false);return;
    }
    s->terminal=true;
    if(status==200&&(!out->archive_confirmed||!out->commit_confirmed||!payload)){
        s->retained=true;dictionary_result(s,out);free(payload);return;
    }
    finish(&out->reply,status,false,payload);
#else
    (void)event;
#endif
}
bool vr_subtitle_browser_dictionary_abort(vr_subtitle_browser_dictionary_stream **owned){
    if(!dictionary_browser_authority()||!owned||!*owned)return false;
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS == 1
    vr_subtitle_browser_dictionary_stream *s=*owned;vr_error error={0};
    if(s->retained||s->terminal||s->marker!=&dictionary_authority)return false;
    if(!vr_dictionary_owned_abort(&s->ticket,&error)){s->retained=true;return false;}
    *owned=NULL;free(s);return true;
#else
    return false;
#endif
}
bool vr_subtitle_browser_dictionary_release(vr_subtitle_browser_dictionary_stream **owned){
    if(!dictionary_browser_authority()||!owned||!*owned)return false;
#if defined(VR_WITH_SUBTITLE_BROWSER_BRIDGE) && VR_WITH_SUBTITLE_BROWSER_BRIDGE == 1 && \
    defined(VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS) && VR_WITH_SUBTITLE_BROWSER_DICTIONARY_EFFECTS == 1
    vr_subtitle_browser_dictionary_stream *s=*owned;vr_error error={0};
    if(s->retained||!s->terminal||s->marker!=&dictionary_authority)return false;
    if(!vr_dictionary_owned_release(&s->ticket,&error)){s->retained=true;return false;}
    *owned=NULL;free(s);return true;
#else
    return false;
#endif
}
