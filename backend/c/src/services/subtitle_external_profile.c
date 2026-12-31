#define _POSIX_C_SOURCE 200809L
#include "subtitle_asr_paths.h"
#include "subtitle_external_profile.h"
#include "rag_subtitle.h"
#include "subtitle_asr_stored_json.h"
#include "videoroll/json.h"
#include "videoroll/secret_compat.h"
#include "videoroll/subtitle_asr_settings.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define PROFILE_LIMIT (256U*1024U)

/* Both ASR runtime and subtitle presentation inherit settings. They have
 * different precedence in the original standalone and automatic flows. */
static const char profile_sql[]=
    "WITH source AS (SELECT t.source_type::text,t.source_url,w.configuration c,"
    " (SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile') saved,"
    " (SELECT value_json FROM app_settings WHERE key='subtitle.translate') translation,"
    " (SELECT value_json FROM app_settings WHERE key='subtitle.rag') rag,"
    " (SELECT value_json FROM app_settings WHERE key='subtitle.asr') asr,"
    " a.id,a.storage_key,a.sha256,a.size_bytes,s.request_json prior,s.request_json->'execution_v1' frozen"
    " FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id"
    " JOIN LATERAL (SELECT id,storage_key,sha256,size_bytes FROM assets WHERE task_id=t.id AND kind='video_raw'"
    " ORDER BY created_at DESC,id DESC LIMIT 1) a ON true"
    " JOIN vr2_jobs j ON j.workflow_id=w.id AND j.generation=w.generation"
    " LEFT JOIN subtitle_jobs s ON s.id=j.id"
    " WHERE t.id=$1::uuid AND w.id=$2::uuid AND w.current_stage='subtitle'"
    " AND j.stage='subtitle' AND j.attempts<j.max_attempts AND (j.state='pending' AND j.available_at<=now()"
    " OR j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp()))"
    " AND (s.id IS NULL OR (s.task_id=j.task_id AND s.operation_key=j.operation_key"
    " AND s.status::text IN ('queued','running') AND (s.lease_until IS NULL OR s.lease_until<=clock_timestamp())"
    " AND s.request_json#>>'{input,key}'=a.storage_key))"
    " AND NOT EXISTS(SELECT 1 FROM subtitle_jobs s WHERE s.task_id=t.id AND s.lease_until>clock_timestamp()"
    " AND s.status::text IN ('queued','running'))"
    " AND NOT EXISTS(SELECT 1 FROM assets WHERE task_id=t.id AND kind='subtitle_srt')"
    " AND NOT EXISTS(SELECT 1 FROM storage_workdirs WHERE path_key='v2/sub/'||t.id::text"
    " AND (state<>'retained' OR task_id<>t.id))),"
    " normalized AS (SELECT source.*,CASE WHEN jsonb_typeof(saved)='object' THEN saved ELSE '{}' END global,"
    " CASE WHEN jsonb_typeof(c->'subtitle')='object' THEN c->'subtitle' ELSE '{}' END sub FROM source),"
    " merged AS (SELECT normalized.*,"
    " '{\"translate_enabled\":true,\"target_lang\":\"zh\",\"bilingual\":false,\"asr_language\":\"auto\","
    " \"translate_style\":\"口语自然\",\"translate_provider\":\"openai\",\"formats\":[\"srt\",\"ass\"]}'::jsonb"
    " ||global||CASE WHEN jsonb_typeof(translation->'default_enable_summary')='boolean'"
    " THEN jsonb_build_object('translate_enable_summary',translation->'default_enable_summary') ELSE '{}' END||sub profile,"
    " CASE WHEN c->'standalone_subtitle_runtime_profile'='true'::jsonb THEN global"
    " WHEN c->'legacy_auto_runtime_profile'='true'::jsonb THEN global||sub ELSE sub END opts,"
    " CASE WHEN sub ?| ARRAY['youtube_subtitle_mode','prefer_youtube_subtitles'] THEN sub ELSE global END youtube"
    " FROM normalized)"
    " SELECT id::text,storage_key,sha256,size_bytes::text,"
    " CASE WHEN frozen IS NULL THEN c ELSE c||jsonb_build_object('render',prior#>'{output,render}') END,"
    " CASE WHEN frozen IS NULL THEN global ELSE '{}' END,"
    /* Pre-snapshot jobs can prove only a subset of the original settings.
     * Preserve that subset and fill missing fields once at upgrade. */
    " COALESCE(frozen->'profile',profile||jsonb_strip_nulls(jsonb_build_object("
    " 'target_lang',prior#>'{translate,target_lang}','bilingual',prior#>'{translate,bilingual}',"
    " 'translate_enabled',prior#>'{translate,enabled}','translate_provider',prior#>'{translate,provider}',"
    " 'translate_style',prior#>'{translate,style}','translate_batch_size',prior#>'{translate,batch_size}',"
    " 'translate_parallelism',prior#>'{translate,parallelism}','translate_enable_summary',prior#>'{translate,enable_summary}',"
    " 'asr_language',prior#>'{asr,language}','formats',prior#>'{output,formats}'))),"
    " CASE WHEN frozen IS NULL THEN youtube ELSE prior END,source_type,"
    " CASE WHEN frozen IS NOT NULL THEN (COALESCE(asr,'{}')-'default_engine'-'default_model')||(frozen->'asr')"
    " ELSE COALESCE(asr,'{}')||CASE WHEN jsonb_typeof(opts->'asr_engine')='string' AND opts->>'asr_engine'<>'auto'"
    " THEN CASE WHEN asr->'default_engine' IS DISTINCT FROM opts->'asr_engine' THEN '{\"default_model\":null}'::jsonb ELSE '{}' END"
    " ||jsonb_build_object('default_engine',opts->'asr_engine') ELSE '{}' END"
    " ||CASE WHEN jsonb_typeof(opts->'asr_model')='string' AND opts->>'asr_model'<>''"
    " THEN jsonb_build_object('default_model',opts->'asr_model') ELSE '{}' END"
    " END,source_url,COALESCE(frozen->'translation',translation,'{}'),COALESCE(frozen->'rag',rag,'{}'),"
    " frozen->'asr_options' FROM merged";

static const char *str(yyjson_val *v) {
    const char *s=yyjson_get_str(v);
    return s&&strlen(s)==yyjson_get_len(v)?s:NULL;
}

static yyjson_doc *json(const char *s) {
    size_t n=s?strlen(s):0;
    return n&&n<=PROFILE_LIMIT?yyjson_read(s,n,0):NULL;
}

yyjson_doc *vr_subtitle_rag_snapshot(const vr_external_subtitle_profile *p){
    return json(vr_db_result_value(p->rows,0,12,NULL));
}

static bool translation_eligible(vr_external_subtitle_profile *p,yyjson_val *profile) {
    const char *mode=str(yyjson_obj_get(profile,"translate_provider"));
    yyjson_val *model=yyjson_obj_get(profile,"translate_model_provider_id");
    const char *provider_id=str(model);
    if(!mode||(model&&!provider_id)||!str(yyjson_obj_get(profile,"translate_style")))return false;
    yyjson_val *model_id=yyjson_obj_get(profile,"translate_model_id");
    bool local=!strcmp(mode,"mock")||!strcmp(mode,"noop"),openai=!strcmp(mode,"openai");
    bool index_mode=!strcmp(mode,"index_translate");
    if(!local&&!openai&&!index_mode)return false;
    bool index=index_mode||(provider_id&&!strcmp(provider_id,"index_translate"));
    if(index&&local)return false;
    if(openai&&!index){
        if(!provider_id||!*provider_id||!strcmp(provider_id,"legacy")||!str(model_id)||!*str(model_id))return false;
    }
    yyjson_val *width=yyjson_obj_get(profile,"translate_batch_size");
    yyjson_val *summary=yyjson_obj_get(profile,"translate_enable_summary");
    if((model_id&&!str(model_id))||(width&&!yyjson_is_null(width)&&!yyjson_is_uint(width))||
       (summary&&!yyjson_is_null(summary)&&!yyjson_is_bool(summary)))return false;
    p->translation_settings=json(vr_db_result_value(p->rows,0,11,NULL));
    yyjson_doc *rag=vr_subtitle_rag_snapshot(p);
    yyjson_val *settings=yyjson_doc_get_root(p->translation_settings),*r=yyjson_doc_get_root(rag);
    yyjson_val *parallel=yyjson_obj_get(profile,"translate_parallelism");
    if(openai&&!index&&parallel&&!yyjson_is_null(parallel)&&!yyjson_is_uint(parallel)){
        yyjson_doc_free(rag);return false;
    }
    bool ok=vr_rag_subtitle_supported(settings,r,openai&&!index);
    yyjson_doc_free(rag);
    return ok;
}

static const char *youtube_mode(yyjson_val *source) {
    const char *s=str(yyjson_obj_get(source,"youtube_subtitle_mode"));
    if (s) while (isspace((unsigned char)*s)) ++s;
    size_t n=s?strlen(s):0;
    while(n&&isspace((unsigned char)s[n-1])) --n;
    if(!n) return yyjson_is_false(yyjson_obj_get(source,"prefer_youtube_subtitles"))?"off":"target";
    if(n==3&&!strncasecmp(s,"off",3)) return "off";
    if(n==6&&!strncasecmp(s,"target",6)) return "target";
    if(n==11&&!strncasecmp(s,"auto_source",11)) return "auto_source";
    return NULL;
}

static bool put(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,yyjson_val *v) {
    return v?yyjson_mut_obj_add_val(d,o,key,yyjson_val_mut_copy(d,v)):yyjson_mut_obj_add_null(d,o,key);
}

/* Only snapshot execution inputs. In particular, never persist raw ASR,
 * translation or RAG settings: these may contain service credentials. */
static bool snapshot_fields(yyjson_mut_doc *d,yyjson_mut_val *snapshot,const char *name,
    yyjson_val *source,const char *const fields[]){
    yyjson_mut_val *out=yyjson_mut_obj_add_obj(d,snapshot,name);
    if(!out)return false;
    for(size_t i=0;fields[i];++i){
        yyjson_val *v=yyjson_obj_get(source,fields[i]);
        if(v&&!put(d,out,fields[i],v))return false;
    }
    return true;
}

static bool freeze_execution(yyjson_mut_doc *d,yyjson_mut_val *request,const vr_external_subtitle_profile *p){
    static const char *const fields[]={"translate_enabled","target_lang","bilingual","formats","asr_language",
        "translate_provider","translate_style","translate_batch_size","translate_parallelism","translate_enable_summary",
        "translate_max_retries","translate_model_provider_id","translate_model_id","translate_glossary",NULL};
    static const char *const defaults[]={"default_enable_summary","default_resume_checkpoints","default_auto_shrink",
        "default_auto_recover","default_batch_size","default_parallelism","default_max_retries","default_share_memory","default_merge_short_scenes",
        "summary_model_provider_id","summary_model_id","rag_enabled","rag_domain","rag_top_k","rag_min_score",
        "rag_auto_discover_terms","index_batch_size","index_context_chars","index_domain","index_glossary",
        "index_instruction","index_max_tokens","index_timeout_seconds","index_temperature",NULL};
    static const char *const retrieval[]={"enabled","collection","max_items","max_context_chars","max_research_steps",
        "max_web_searches","research_provider_id","research_model_id","research_blocking","use_embedding",
        "research_enabled","wiki_enabled","page_text_enabled","learn_pending",NULL};
    yyjson_doc *rag=vr_subtitle_rag_snapshot(p);
    yyjson_mut_val *snap=yyjson_mut_obj_add_obj(d,request,"execution_v1");
    yyjson_mut_val *asr=snap?yyjson_mut_obj_add_obj(d,snap,"asr"):NULL;
    const vr_external_whisper *w=&p->provider;
    bool ok=asr&&(w->backend==VR_ASR_GENERIC||yyjson_mut_obj_add_str(d,asr,"default_engine",w->automatic?"auto-local":w->engine))&&
        yyjson_mut_obj_add_str(d,asr,"default_model",w->model)&&yyjson_mut_obj_add_str(d,asr,"default_language",w->language)&&
        (!w->options||put(d,snap,"asr_options",w->options))&&
        snapshot_fields(d,snap,"profile",yyjson_doc_get_root(p->profile),fields)&&
        snapshot_fields(d,snap,"translation",yyjson_doc_get_root(p->translation_settings),defaults)&&
        snapshot_fields(d,snap,"rag",yyjson_doc_get_root(rag),retrieval);
    yyjson_doc_free(rag);
    return ok;
}

static bool request(vr_external_subtitle_profile *p,yyjson_val *flow,yyjson_val *profile,
    const char *mode,yyjson_val *render,vr_error *error) {
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *r=d?yyjson_mut_obj(d):NULL;
    char prefix[64];snprintf(prefix,sizeof(prefix),"sub/%s/",p->task);
    yyjson_mut_val *input=NULL,*asr=NULL,*translate=NULL,*output=NULL;
    yyjson_mut_val *render_out=d?yyjson_val_mut_copy(d,render):NULL;
    static const char *const tx_fields[]={"target_lang","provider","style","batch_size","parallelism","enable_summary","bilingual"};
    bool ok=r&&render_out&&yyjson_mut_obj_add_strcpy(d,r,"task_id",p->task)&&
        yyjson_mut_obj_add_bool(d,r,"runtime_profile",yyjson_is_true(yyjson_obj_get(flow,"legacy_auto_runtime_profile"))||
            yyjson_is_true(yyjson_obj_get(flow,"standalone_subtitle_runtime_profile")))&&
        yyjson_mut_obj_add_bool(d,r,"resume",yyjson_is_true(yyjson_obj_get(yyjson_obj_get(flow,"subtitle"),"resume")))&&
        (input=yyjson_mut_obj_add_obj(d,r,"input"))&&yyjson_mut_obj_add_str(d,input,"type","storage")&&
        yyjson_mut_obj_add_strcpy(d,input,"key",p->raw.key)&&
        yyjson_mut_obj_add_bool(d,r,"prefer_youtube_subtitles",strcmp(mode,"off")!=0)&&
        yyjson_mut_obj_add_str(d,r,"youtube_subtitle_mode",mode)&&
        (asr=yyjson_mut_obj_add_obj(d,r,"asr"))&&yyjson_mut_obj_add_str(d,asr,"engine",p->provider.engine)&&
        yyjson_mut_obj_add_strcpy(d,asr,"language",p->provider.language)&&yyjson_mut_obj_add_strcpy(d,asr,"model",p->provider.model)&&
        (translate=yyjson_mut_obj_add_obj(d,r,"translate"))&&yyjson_mut_obj_add_bool(d,translate,"enabled",p->translate)&&
        (output=yyjson_mut_obj_add_obj(d,r,"output"))&&put(d,output,"formats",yyjson_obj_get(profile,"formats"))&&
        yyjson_mut_obj_put(render_out,yyjson_mut_str(d,"primary_font_scale_percent"),yyjson_mut_uint(d,p->scales[0]))&&
        yyjson_mut_obj_put(render_out,yyjson_mut_str(d,"secondary_font_scale_percent"),yyjson_mut_uint(d,p->scales[1]))&&
        yyjson_mut_obj_add_val(d,output,"render",render_out)&&yyjson_mut_obj_add_obj(d,r,"artifacts")&&
        yyjson_mut_obj_add_strcpy(d,r,"output_prefix",prefix)&&freeze_execution(d,r,p);
    for(size_t i=0;ok&&i<sizeof(tx_fields)/sizeof(*tx_fields);++i){
        char field[48];
        snprintf(field,sizeof(field),"%s%s",i==0||i==6?"":"translate_",tx_fields[i]);
        ok=put(d,translate,tx_fields[i],yyjson_obj_get(profile,field));
    }
    if(ok){yyjson_mut_doc_set_root(d,r);p->request=yyjson_mut_write(d,0,NULL);ok=p->request!=NULL;}
    yyjson_mut_doc_free(d);
    if(!ok)vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"subtitle request allocation failed");
    return ok;
}

static bool cloud_path(const char *account,const char *model){
    if(!account||!*account||strlen(account)>128||!model||strncmp(model,"@cf/",4)||strlen(model)>256)return false;
    for(const char *c=account;*c;c++)if(!isalnum((unsigned char)*c)&&*c!='_'&&*c!='-')return false;
    for(const char *c=model;*c;c++){
        if(!isalnum((unsigned char)*c)&&!strchr("@/_.-",*c))return false;
        if(*c=='/'){
            size_t n=strcspn(c+1,"/");
            if(!n||(n==1&&c[1]=='.')||(n==2&&c[1]=='.'&&c[2]=='.'))return false;
        }
    }
    return true;
}

bool vr_subtitle_resolve_asr(vr_external_subtitle_profile *p,const char *raw,vr_error *error) {
    vr_json_document *stored=NULL,*projected=NULL;
    yyjson_doc *credentials=json(raw);
    yyjson_mut_doc *d=NULL;
    char *projected_json=NULL,*options_json=NULL;
    size_t n=0;
    bool ok=false;
    yyjson_val *obj=yyjson_doc_get_root(credentials);
    const char *saved=str(yyjson_obj_get(obj,"default_engine"));
    const char *generic=p->config->asr_endpoint;
    vr_external_whisper *w=&p->provider;
    if(!yyjson_is_obj(obj)||!vr_asr_stored_json_parse(raw,strlen(raw),PROFILE_LIMIT,&stored,error)||
       !vr_json_parse("{}",2,PROFILE_LIMIT,&projected,error)||
       !vr_subtitle_asr_project(projected,stored,true,error)||!vr_json_write(projected,&projected_json,&n,error))goto done;
    p->settings=json(projected_json);
    yyjson_val *effective=yyjson_doc_get_root(p->settings);
    const char *engine=str(yyjson_obj_get(effective,"default_engine"));
    if(!engine||!strcmp(engine,"mock")||(saved&&strcmp(saved,engine))){ok=true;goto done;}
    w->model=str(yyjson_obj_get(effective,"default_model"));
    if(!w->model||!*w->model)w->model="large-v3";
    const char *section="external_whisper",*env_key="SUBTITLE_EXTERNAL_WHISPER_API_KEY";
    if(!saved&&(!generic||!*generic)&&(!strcmp(engine,"cuda-whisper")||!strcmp(engine,"auto-local"))){
        const char *python=getenv("VIDEOROLL_V2_CUDA_ASR_PYTHON");
        if(access(python&&*python?python:"/DATA/videoroll-cuda-asr/venv/bin/python",X_OK)||
           access(vr_asr_cuda_bridge(),R_OK)){ok=true;goto done;}
    }
    w->engine=engine;
    if(!saved&&generic&&*generic){
        char *checked=vr_external_whisper_url(generic,error);
        if(!checked)goto done;
        free(checked);
        w->engine="external-whisper";w->backend=VR_ASR_GENERIC;
        p->endpoint=strdup(generic);
        w->model=str(yyjson_obj_get(obj,"default_model"))?str(yyjson_obj_get(effective,"default_model")):NULL;
        if(!w->model||!*w->model)w->model=p->config->asr_model;
        if(!w->model||!*w->model)w->model="whisper-large-v3-turbo";
        section=NULL;env_key="VIDEOROLL_V2_ASR_API_KEY";
    }else if(!strcmp(engine,"cuda-whisper")||!strcmp(engine,"auto-local")||!strcmp(engine,"openvino")){
        w->backend=!strcmp(engine,"openvino")?VR_ASR_OV:VR_ASR_CUDA;
        w->automatic=!strcmp(engine,"auto-local");
        if(w->automatic)w->engine="cuda-whisper";
        if(!strcmp(w->language,"auto"))w->language=str(yyjson_obj_get(effective,"default_language"));
        w->window=120;w->overlap=5;
        if(!w->language)goto invalid;
        ok=true;goto done;
    }else if(!strcmp(engine,"groq-whisper")){
        p->endpoint=strdup("https://api.groq.com/openai/v1/audio/transcriptions");
        section="groq_whisper";env_key="SUBTITLE_GROQ_WHISPER_API_KEY";
    }else if(!strcmp(engine,"cloudflare-workers-ai")){
        w->backend=VR_ASR_CF;w->window=30;
        const char *account=str(yyjson_obj_get(effective,"cloudflare_workers_ai_account_id"));
        const char *model=str(yyjson_obj_get(obj,"default_model"));
        if(!model||!*model)w->model=str(yyjson_obj_get(effective,"cloudflare_workers_ai_model"));
        if(!cloud_path(account,w->model))goto invalid;
        p->endpoint=malloc(512);
        if(!p->endpoint)goto oom;
        snprintf(p->endpoint,512,"https://api.cloudflare.com/client/v4/accounts/%s/ai/run/%s",account,w->model);
        section="cloudflare_workers_ai";env_key="SUBTITLE_CLOUDFLARE_API_KEY";
    }else{
        p->endpoint=vr_external_whisper_url(str(yyjson_obj_get(effective,"external_whisper_base_url")),error);
        if(!p->endpoint)goto done;
    }
    if(!p->endpoint)goto oom;
    if(!strncasecmp(p->endpoint,"https://api.groq.com/",21)||!strncasecmp(p->endpoint,"https://api.groq.com:",21)){
        w->backend=VR_ASR_GROQ;w->engine="groq-whisper";w->window=45;w->overlap=5;
        if(strcmp(w->model,"whisper-large-v3")&&strcmp(w->model,"whisper-large-v3-turbo"))goto invalid;
    }else if(w->backend==VR_ASR_GENERIC){w->window=45;w->overlap=4;}
    const char *cipher=section?str(yyjson_obj_get(yyjson_obj_get(obj,section),"api_key_enc")):NULL;
    if(cipher&&*cipher){
        if(!vr_secret_compat_decode(cipher,strlen(cipher),&p->secret,&p->secret_length,error))goto done;
        if(memchr(p->secret,0,p->secret_length))goto invalid;
        w->secret=p->secret;
    }else w->secret=section?getenv(env_key):p->config->asr_api_key;
    if((w->secret&&strpbrk(w->secret,"\r\n"))||
       ((w->backend==VR_ASR_GROQ||w->backend==VR_ASR_CF)&&
        (!w->secret||!w->secret[strspn(w->secret," \t")])))goto invalid;
    w->endpoint=p->endpoint;
    if(w->backend==VR_ASR_GENERIC||w->backend==VR_ASR_CF){ok=true;goto done;}
    static const char *const names[][2]={
        {"batch_size","batch_size"},{"vad_filter","vad_enabled"},{"vad_threshold","vad_threshold"},
        {"min_silence_duration_ms","min_silence_ms"},{"speech_pad_ms","speech_pad_ms"},
        {"condition_on_previous_text","condition_on_previous_text"},{"max_segment_seconds","max_segment_seconds"},
        {"max_segment_chars","max_segment_chars"},{"max_concurrency","max_concurrency"}};
    d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *options=d?yyjson_mut_obj(d):NULL;
    if(!options)goto oom;
    if(w->backend==VR_ASR_GROQ){
        if(!put(d,options,"groq_vad_enabled",yyjson_obj_get(effective,"openvino_vad_enabled"))||
           !put(d,options,"groq_vad_threshold",yyjson_obj_get(effective,"openvino_vad_threshold"))||
           !yyjson_mut_obj_add_uint(d,options,"groq_vad_revision",1))goto oom;
    }else for(size_t i=0;i<sizeof(names)/sizeof(*names);++i){
        char k[64];snprintf(k,sizeof(k),"external_whisper_%s",names[i][1]);
        if(!put(d,options,names[i][0],yyjson_obj_get(effective,k)))goto oom;
    }
    yyjson_mut_doc_set_root(d,options);
    options_json=yyjson_mut_write(d,0,NULL);
    p->options=json(options_json);
    if(!p->options)goto oom;
    p->provider.options=yyjson_doc_get_root(p->options);
    p->provider.endpoint=p->endpoint;
    ok=true;goto done;
invalid:
    vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"invalid ASR provider, model or credential");goto done;
oom:
    vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"ASR options allocation failed");
done:
    free(projected_json);free(options_json);yyjson_mut_doc_free(d);yyjson_doc_free(credentials);
    vr_json_document_free(stored);vr_json_document_free(projected);
    return ok;
}

/* Admission already holds the claim gate and the task and current workflow
 * locks. Recheck that the job is due and has no live lease before deferring
 * it. Zero rows (e.g. a concurrent job lock) is an ordinary no-claim result. */
static bool defer_invalid_override(vr_db_transaction *tx,const vr_external_subtitle_profile *p,vr_error *error){
    static const char sql[]=
        "WITH candidate AS (SELECT j.id FROM operation_inbox j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.task_id=$1::uuid AND j.workflow_id=$2::uuid AND w.task_id=j.task_id"
        " AND j.runtime_engine='rust-v2' AND j.stage='subtitle' AND j.generation=w.generation"
        " AND w.state='running' AND w.current_stage=j.stage AND j.attempt_count<j.max_attempts"
        " AND ((j.status='pending' AND j.available_at<=now()) OR"
        " (j.status='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp())))"
        " FOR UPDATE OF j SKIP LOCKED),"
        " deferred AS (UPDATE operation_inbox j SET status='pending',lease_token=NULL,lease_owner=NULL,"
        " lease_until=NULL,heartbeat_at=NULL,available_at=clock_timestamp()+interval '60 seconds',"
        " last_error=$3::text,updated_at=now() FROM candidate c WHERE j.id=c.id"
        " RETURNING j.id,j.task_id,j.workflow_id,j.operation_key,j.available_at),"
        " mirrored AS (UPDATE subtitle_jobs s SET status='queued',lease_owner=NULL,lease_until=NULL,"
        " heartbeat_at=NULL,updated_at=now() FROM deferred d WHERE s.id=d.id AND s.task_id=d.task_id"
        " AND s.operation_key=d.operation_key AND s.status='running'"
        " AND (s.lease_until IS NULL OR s.lease_until<=clock_timestamp()))"
        " INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.configuration_deferred',"
        " jsonb_build_object('stage','subtitle','reason',$3::text,'available_at',available_at) FROM deferred";
    const vr_error reason=*error;
    vr_error_clear(error);
    vr_db_result *row=NULL;
    bool ok=vr_db_transaction_query(tx,sql,3,(const char *const[]){p->task,p->workflow,reason.message},&row,error);
    vr_db_result_free(row);
    return ok;
}

bool vr_external_subtitle_admit(vr_db_transaction *tx,void *context,bool *eligible,vr_error *error) {
    vr_external_subtitle_profile *p=context;
    *eligible=false;
    if(!vr_db_transaction_query(tx,profile_sql,2,(const char *const[]){p->task,p->workflow},&p->rows,error))return false;
    if(!vr_db_result_rows(p->rows))return true;
    if(!vr_subtitle_external_policy(tx,p->workflow,p->config,NULL,error)){
        if(error->code!=VR_ERROR_CONFLICT)return false;
        vr_error_clear(error);return true;
    }
    const char *const flow_json=vr_db_result_value(p->rows,0,4,NULL),*const saved=vr_db_result_value(p->rows,0,5,NULL);
    yyjson_doc *flow=json(flow_json),*youtube=json(vr_db_result_value(p->rows,0,7,NULL)),*render_json=NULL;
    p->profile=json(vr_db_result_value(p->rows,0,6,NULL));
    yyjson_val *profile=yyjson_doc_get_root(p->profile),*configuration=yyjson_doc_get_root(flow);
    vr_dispatch_profile render={0};
    bool ok=true;
    const char *mode=youtube_mode(yyjson_doc_get_root(youtube));
    const char *source=vr_db_result_value(p->rows,0,8,NULL);

    if(!yyjson_is_obj(profile)||!yyjson_is_obj(configuration)||!yyjson_is_bool(yyjson_obj_get(profile,"translate_enabled"))||
       !mode||!source)goto done;
    p->youtube_mode=mode;
    p->youtube=!strcmp(source,"youtube")&&strcmp(mode,"off");
    p->source_url=vr_db_result_value(p->rows,0,10,NULL);
    p->raw_id=vr_db_result_value(p->rows,0,0,NULL);
    p->raw.key=vr_db_result_value(p->rows,0,1,NULL);
    p->raw.digest=vr_db_result_value(p->rows,0,2,NULL);
    p->raw_size=vr_db_result_value(p->rows,0,3,NULL);
    p->target=str(yyjson_obj_get(profile,"target_lang"));
    p->provider.language=str(yyjson_obj_get(profile,"asr_language"));
    yyjson_val *bilingual=yyjson_obj_get(profile,"bilingual"),*formats=yyjson_obj_get(profile,"formats"),*format;
    if(!p->raw_id||!p->raw.key||!p->raw.digest||!p->raw_size||!p->target||!p->provider.language||
       !yyjson_is_bool(bilingual)||!yyjson_is_arr(formats))goto done;
    p->translate=yyjson_is_true(yyjson_obj_get(profile,"translate_enabled"));
    if(p->translate&&!translation_eligible(p,profile)){
        if(!p->youtube||strcmp(mode,"target"))goto done;
        p->captions_only=true;
    }
    p->bilingual=yyjson_is_true(bilingual);
    size_t i,total;
    yyjson_arr_foreach(formats,i,total,format){
        const char *v=str(format);
        if(!v||(strcmp(v,"srt")&&strcmp(v,"ass")))goto done;
        if(!strcmp(v,"ass"))p->export_ass=true;
    }
    ok=vr_subtitle_resolve_asr(p,vr_db_result_value(p->rows,0,9,NULL),error);
    if(!ok||!p->provider.engine){
        if(!ok&&(error->code==VR_ERROR_OUT_OF_MEMORY||error->code==VR_ERROR_INTERNAL))goto done;
        ok=true;vr_error_clear(error);
        if(!p->youtube)goto done;
        p->captions_only=true;
        p->provider=(vr_external_whisper){.engine="youtube",.model="youtube",.language="auto"};
    }
    const char *options=vr_db_result_value(p->rows,0,13,NULL);
    if(options&&p->provider.options){
        yyjson_doc_free(p->options);
        p->options=json(options);
        p->provider.options=yyjson_doc_get_root(p->options);
        if(!yyjson_is_obj(p->provider.options))goto done;
    }
    if(p->provider.backend==VR_ASR_CF&&!strcmp(p->provider.language,"auto")&&
       !yyjson_obj_get(yyjson_obj_get(configuration,"subtitle"),"asr_language")){
        const char *lang=str(yyjson_obj_get(yyjson_doc_get_root(p->settings),"default_language"));
        if(lang&&*lang)p->provider.language=lang;
    }
    bool invalid_override=false;
    ok=vr_subtitle_render_profile_resolve(saved,flow_json,&render,p->scales,&invalid_override,error);
    if(!ok){
        /* Commit the deferral as an ineligible, unclaimed candidate; DB
         * errors still abort this transaction and the resident iteration. */
        if(invalid_override)ok=defer_invalid_override(tx,p,error);
        goto done;
    }
    render_json=json(render.json);
    ok=request(p,configuration,profile,mode,yyjson_doc_get_root(render_json),error);
    *eligible=ok;
done:
    free(render.json);yyjson_doc_free(render_json);yyjson_doc_free(flow);yyjson_doc_free(youtube);
    return ok;
}

void vr_external_subtitle_profile_free(vr_external_subtitle_profile *p) {
    if(p->raw.fd>=0)close(p->raw.fd);
    vr_db_result_free(p->rows);
    yyjson_doc_free(p->profile);yyjson_doc_free(p->settings);yyjson_doc_free(p->options);
    yyjson_doc_free(p->translation_settings);
    yyjson_doc_free(p->selection);yyjson_doc_free(p->local);free(p->pinned_model);free(p->model_path);free(p->local_identity);free(p->endpoint);free(p->request);vr_secret_compat_free(p->secret,p->secret_length);
}
