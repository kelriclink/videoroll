#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_overview_draft.h"
#include "videoroll/json.h"
#include "videoroll/index_echo_status.h"
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define OVERVIEW_CAP (4U*1024U*1024U)
#define UNIT_CAP (128U*1024U)
#define ENV_CAP 256U
/* Byte-for-byte original Rust system_resources.rs::OVERVIEW_SQL. No
 * task-list repair, writes, broad host resource sample or process call. */
static const char overview_sql[]=
    "\n"
    "WITH latest AS (\n"
    " SELECT DISTINCT ON(task_id) task_id,id,generation,state,current_stage,updated_at\n"
    " FROM vr2_workflows ORDER BY task_id,generation DESC,created_at DESC,id DESC\n"
    "), classified AS (\n"
    " SELECT t.id,t.status::text status,t.created_at,t.updated_at,w.updated_at AS workflow_updated_at,w.state AS workflow_state,\n"
    " CASE WHEN t.status::text='canceled' OR w.state IN ('canceled','paused') THEN 'stopped'\n"
    " WHEN w.state='unknown' OR w.state='failed' OR t.status::text='failed' THEN 'attention'\n"
    " WHEN w.state='running' THEN 'active'\n"
    " WHEN t.status::text='published' THEN 'published'\n"
    " WHEN w.state='succeeded' THEN 'completed'\n"
    " WHEN w.state IS NULL AND t.status::text NOT IN ('ready_for_review','rendered') THEN 'active'\n"
    " ELSE 'other' END AS bucket\n"
    " FROM tasks t LEFT JOIN latest w ON w.task_id=t.id\n"
    "), live AS (\n"
    " SELECT j.id,j.task_id,\n"
    " CASE WHEN j.stage='dubbing' AND j.result->'local_render_ready'='true'::jsonb THEN 'render' ELSE j.stage END stage,\n"
    " j.stage original_stage,CASE WHEN j.state='running' AND NOT COALESCE(j.lease_until>now(),false) THEN 'pending' ELSE j.state END state,\n"
    " j.started_at,j.created_at,j.updated_at,j.last_error,j.result,j.external_ticket,\n"
    " CASE WHEN j.stage='subtitle' THEN s.progress END subtitle_progress,\n"
    " CASE WHEN j.stage='download' THEN jsonb_build_object('progress',t.download_stage_percent,'speed',t.download_stage_speed,'eta_seconds',t.download_stage_eta_seconds) END download_progress,\n"
    " CASE WHEN j.stage='publish' THEN upload.progress END publish_progress,\n"
    " COALESCE(NULLIF(a.value_json->>'translated_title',''),NULLIF(a.value_json->>'source_title',''),NULLIF(t.publish_meta_json->>'title',''),t.source_url,'任务 '||left(t.id::text,8)) title\n"
    " FROM vr2_jobs j JOIN latest w ON w.id=j.workflow_id AND w.generation=j.generation\n"
    " JOIN tasks t ON t.id=j.task_id LEFT JOIN app_settings a ON a.key='task.title.'||t.id::text\n"
    " LEFT JOIN subtitle_jobs s ON s.id=j.id AND s.task_id=j.task_id AND j.stage='subtitle'\n"
    " LEFT JOIN LATERAL (SELECT p.upload_progress progress FROM publish_jobs p\n"
    "  WHERE j.stage='publish' AND p.task_id=t.id AND p.state::text='submitting' AND p.upload_active\n"
    "  ORDER BY p.updated_at DESC LIMIT 1) upload ON true\n"
    " WHERE w.state='running' AND t.runtime_owner='rust' AND t.status::text<>'canceled' AND j.state IN ('pending','running','awaiting')\n"
    "), stages AS (\n"
    " SELECT stage,count(*) FILTER(WHERE state='running') running,count(*) FILTER(WHERE state='pending') pending,\n"
    " count(*) FILTER(WHERE state='awaiting') awaiting FROM live GROUP BY stage\n"
    "), counts AS (\n"
    " SELECT count(*) FILTER(WHERE bucket='active') active,count(*) FILTER(WHERE bucket='attention') attention,\n"
    " count(*) FILTER(WHERE bucket='stopped') stopped,count(*) FILTER(WHERE status='published') published,\n"
    " count(*) FILTER(WHERE bucket='attention' AND workflow_state IS NOT NULL) native_attention,\n"
    " count(*) FILTER(WHERE workflow_state='succeeded') completed,count(*) total,\n"
    " count(*) FILTER(WHERE workflow_state='succeeded' AND workflow_updated_at>=date_trunc('day',now())) today_completed FROM classified\n"
    ")\n"
    "SELECT jsonb_build_object('sampled_at',now(),'counts',(SELECT to_jsonb(counts) FROM counts),\n"
    " 'stages',COALESCE((SELECT jsonb_agg(to_jsonb(stages)) FROM stages),'[]'::jsonb),\n"
    " 'attention_tasks',COALESCE((SELECT jsonb_agg(to_jsonb(x)) FROM (\n"
    " SELECT t.id,t.source_type::text source_type,t.source_url,t.source_license::text source_license,upper(t.status::text) status,t.priority,t.retry_count,t.error_code,t.error_message,t.created_at,t.updated_at,\n"
    " COALESCE(NULLIF(a.value_json->>'translated_title',''),NULLIF(a.value_json->>'source_title',''),t.publish_meta_json->>'title') display_title\n"
    " FROM classified c JOIN tasks t ON t.id=c.id LEFT JOIN app_settings a ON a.key='task.title.'||t.id::text\n"
    " WHERE c.bucket='attention' ORDER BY c.updated_at DESC LIMIT 6) x),'[]'::jsonb),\n"
    " 'jobs',COALESCE((SELECT jsonb_agg(to_jsonb(x)) FROM (SELECT id,task_id,title,stage,original_stage,state,started_at,created_at,updated_at,left(last_error,300) error,\n"
    " external_ticket IS NOT NULL AS external,subtitle_progress,download_progress,publish_progress,\n"
    " result->'translation_progress' translation_progress,\n"
    " result->'render_progress' render_progress,result->'dubbing_progress' dubbing_progress,result->'asr_assignment' asr_assignment\n"
    " FROM live ORDER BY (state='running') DESC,updated_at DESC LIMIT 40) x),'[]'::jsonb),\n"
    " 'local_render',jsonb_build_object(\n"
    " 'admitted',(SELECT count(*) FROM live WHERE stage='render' AND state='running' AND external_ticket IS NULL),\n"
    " 'encoding',(SELECT count(*) FROM live WHERE stage='render' AND state='running' AND external_ticket IS NULL AND result#>>'{render_progress,operation}' IS DISTINCT FROM 'waiting_hardware_render' AND result->'render_progress' IS NOT NULL),\n"
    " 'waiting',(SELECT count(*) FROM live WHERE stage='render' AND external_ticket IS NULL AND (state='pending' OR state='running' AND result#>>'{render_progress,operation}'='waiting_hardware_render')),\n"
    " 'queued',(SELECT count(*) FROM live WHERE stage='render' AND external_ticket IS NULL AND state='pending'),\n"
    " 'hardware_waiting',(SELECT count(*) FROM live WHERE stage='render' AND external_ticket IS NULL AND state='running' AND result#>>'{render_progress,operation}'='waiting_hardware_render'),\n"
    " 'failures_1h',(SELECT count(*) FROM vr2_jobs WHERE (stage='render' OR stage='dubbing' AND result->'local_render_ready'='true'::jsonb) AND state='failed' AND updated_at>now()-interval '1 hour')),\n"
    " 'gpu_deferred',(SELECT count(*) FROM live WHERE last_error='GPU not ready'),\n"
    " 'gpu_deferred_at',(SELECT max(updated_at) FROM live WHERE last_error='GPU not ready'),\n"
    " 'paused',COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false),\n"
    " 'download_limit',COALESCE((SELECT value_json FROM app_settings WHERE key='workflow.youtube_download_concurrency'),'null'::jsonb))\n";

typedef enum {OBS_MISSING=0,OBS_VALUE,OBS_HELD} observation_kind;
typedef struct {observation_kind kind;size_t len;char value[ENV_CAP];} env_observation;
typedef struct {observation_kind kind;size_t len;char stdout_bytes[UNIT_CAP];} unit_observation;
typedef enum {
    ENV_SUBTITLE,ENV_DUBBING,ENV_RENDER,ENV_PUBLISH,ENV_YOUDUB_PARALLEL,
    ENV_DUBBING_CPU_EXTRA,ENV_DUBBING_BACKEND,ENV_COUNT
} env_index;
typedef struct {
    env_observation env[ENV_COUNT];
    unit_observation services[2];
} overview_observation;
typedef bool (*observe_fn)(void *context,const atomic_bool *cancelled,overview_observation *out);
struct vr_system_overview_owner {
    vr_db_pool *db;
    uint32_t worker_count;
    pthread_mutex_t lock;
    atomic_bool poisoned; /* initialized false; retain owner/cache on unlock uncertainty */
    observe_fn observe;
    void *context;
    char *cached;
    size_t cached_len;
    struct timespec cached_at;
};
static void *alternate_unit(void *flag){
    return vr_worker_unit_state(true,flag);
}

static bool observe_host(void *context,const atomic_bool *cancel,overview_observation *obs){
    (void)context;
    static const char *const keys[ENV_COUNT]={
        "VIDEOROLL_V2_SUBTITLE_SLOTS","VIDEOROLL_V2_DUBBING_SLOTS","VIDEOROLL_V2_RENDER_SLOTS",
        "VIDEOROLL_V2_PUBLISH_SLOTS","VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL",
        "VIDEOROLL_V2_DUBBING_CPU_EXTRA","VIDEOROLL_V2_DUBBING_BACKEND"
    };
    for(size_t i=0;i<ENV_COUNT;i++){
        const char *s=getenv(keys[i]);
        env_observation *v=&obs->env[i];
        v->kind=s?OBS_VALUE:OBS_MISSING;
        if(!s)continue;
        v->len=strnlen(s,ENV_CAP+1);
        if(v->len>ENV_CAP)return false;
        memcpy(v->value,s,v->len);
    }
    pthread_t thread;
    if(pthread_create(&thread,NULL,alternate_unit,(void *)cancel))return false;
    char *primary=vr_worker_unit_state(false,cancel);
    void *alternate=NULL;
    pthread_join(thread,&alternate);
    char *states[]={primary,alternate};
    for(size_t i=0;i<2;i++){
        unit_observation *v=&obs->services[i];
        v->kind=OBS_MISSING;
        if(states[i]&&strcmp(states[i],"unknown")&&strlen(states[i])<=UNIT_CAP){
            v->kind=OBS_VALUE;
            v->len=strlen(states[i]);
            memcpy(v->stdout_bytes,states[i],v->len);
        }
        free(states[i]);
    }
    return true;
}

vr_system_overview_owner *vr_overview_create(vr_db_pool *db,uint32_t workers){
    vr_system_overview_owner *o=calloc(1,sizeof(*o));
    if(!o)return NULL;
    if(pthread_mutex_init(&o->lock,NULL)){free(o);return NULL;}
    o->db=db;
    o->worker_count=workers;
    o->observe=observe_host;
    atomic_init(&o->poisoned,false);
    return o;
}
void vr_overview_destroy(vr_system_overview_owner *o){
    if(!o||atomic_load(&o->poisoned)||pthread_mutex_destroy(&o->lock))return;
    free(o->cached);
    free(o);
}
static bool authorized(const vr_system_overview_owner *o){return o&&o->observe==observe_host;}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static bool current(const vr_system_overview_owner *o,vr_db_pool *db,uint32_t workers,observe_fn observe,void *context){
    return authorized(o)&&o&&o->db==db&&o->worker_count==workers&&o->observe==observe&&o->context==context&&
        !atomic_load(&o->poisoned);
}
static bool equals(const char *p,size_t n,const char *literal){
    return p&&n==strlen(literal)&&!memcmp(p,literal,n);
}
/* Rust str::parse::<i64>: optional ASCII sign, no whitespace, exact range. */
static bool int64_text(const char *p,size_t n,int64_t *value){
    if(!p||!n)return false;
    size_t at=0;bool negative=false;
    if(p[at]=='+'||p[at]=='-'){negative=p[at]=='-';if(++at==n)return false;}
    const uint64_t limit=negative?(uint64_t)INT64_MAX+1U:(uint64_t)INT64_MAX;
    uint64_t magnitude=0;
    for(;at<n;at++){
        unsigned char c=(unsigned char)p[at];if(c<'0'||c>'9')return false;
        uint64_t digit=(uint64_t)(c-'0');if(magnitude>(limit-digit)/10U)return false;
        magnitude=magnitude*10U+digit;
    }
    *value=negative?(magnitude==limit?INT64_MIN:-(int64_t)magnitude):(int64_t)magnitude;
    return true;
}
static int64_t clamp(int64_t n,int64_t lo,int64_t hi){return n<lo?lo:n>hi?hi:n;}
static bool valid_utf8(const char *s,size_t n){
    for(size_t i=0;i<n;){
        unsigned char lead=(unsigned char)s[i++];
        if(lead<0x80U)continue;
        size_t count=0;uint32_t code=0,min=0;
        if(lead>=0xc2U&&lead<=0xdfU){count=1;code=lead&0x1fU;min=0x80U;}
        else if(lead>=0xe0U&&lead<=0xefU){count=2;code=lead&0xfU;min=0x800U;}
        else if(lead>=0xf0U&&lead<=0xf4U){count=3;code=lead&7U;min=0x10000U;}
        else return false;
        if(count>n-i)return false;
        for(size_t j=0;j<count;j++){unsigned char next=(unsigned char)s[i++];if((next&0xc0U)!=0x80U)return false;code=(code<<6)|(next&0x3fU);}
        if(code<min||code>0x10ffffU||(code>=0xd800U&&code<=0xdfffU))return false;
    }
    return true;
}
static bool valid_observation(const overview_observation *o){
    for(size_t i=0;i<ENV_COUNT;i++){
        const env_observation *v=&o->env[i];
        if(v->kind==OBS_MISSING){if(v->len)return false;}
        else if(v->kind!=OBS_VALUE||v->len>ENV_CAP||!valid_utf8(v->value,v->len)||memchr(v->value,0,v->len))return false;
    }
    for(size_t i=0;i<2;i++){
        const unit_observation *v=&o->services[i];
        if(v->kind==OBS_MISSING){if(v->len)return false;}
        else if(v->kind!=OBS_VALUE||v->len>UNIT_CAP)return false;
    }
    return true;
}
static int64_t env_i64(const env_observation *v,int64_t fallback,int64_t lo,int64_t hi){
    int64_t n=0;return clamp(v->kind==OBS_VALUE&&int64_text(v->value,v->len,&n)?n:fallback,lo,hi);
}
static bool env_equals(const env_observation *v,const char *literal){
    return v->kind==OBS_VALUE&&equals(v->value,v->len,literal);
}
typedef enum {UNIT_UNKNOWN,UNIT_OFFLINE,UNIT_ONLINE} unit_state;
/* Rust unit_online: split_once '=' on lines; last duplicate wins; no trim.
 * Rust lines() strips CR only before LF; invalid UTF8 host stdout is None. */
static unit_state unit_online(const unit_observation *v){
    if(v->kind!=OBS_VALUE||!valid_utf8(v->stdout_bytes,v->len))return UNIT_UNKNOWN;
    const char *load=NULL,*active=NULL;size_t load_n=0,active_n=0;
    for(size_t i=0;i<v->len;){
        size_t end=i;while(end<v->len&&v->stdout_bytes[end]!='\n')end++;
        size_t last=end;if(end<v->len&&last>i&&v->stdout_bytes[last-1]=='\r')last--;
        const char *line=v->stdout_bytes+i;
        const char *eq=memchr(line,'=',last-i);
        if(eq){
            size_t k=(size_t)(eq-line),n=last-i-k-1;
            if(equals(line,k,"LoadState")){load=eq+1;load_n=n;}
            else if(equals(line,k,"ActiveState")){active=eq+1;active_n=n;}
        }
        i=end+(end<v->len?1U:0U);
    }
    if(!equals(load,load_n,"loaded"))return UNIT_UNKNOWN;
    if(equals(active,active_n,"active"))return UNIT_ONLINE;
    if(equals(active,active_n,"inactive")||equals(active,active_n,"failed")||
        equals(active,active_n,"activating")||equals(active,active_n,"deactivating"))return UNIT_OFFLINE;
    return UNIT_UNKNOWN;
}
static bool within(struct timespec start,struct timespec end,time_t seconds){
    if(end.tv_sec<start.tv_sec||(end.tv_sec==start.tv_sec&&end.tv_nsec<start.tv_nsec))return false;
    time_t diff=end.tv_sec-start.tv_sec;
    return diff<seconds||(diff==seconds&&end.tv_nsec<start.tv_nsec);
}
static bool depth_ok(const char *p,size_t n){
    unsigned depth=0;bool string=false,escape=false;
    for(size_t i=0;i<n;i++){
        char c=p[i];if(string){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')string=false;continue;}
        if(c=='"')string=true;
        else if(c=='{'||c=='['){if(++depth>127)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !depth&&!string&&!escape;
}
static bool db_snapshot(vr_db_pool *db,const atomic_bool *cancelled,char **body,size_t *length,vr_error *error){
    struct timespec start,finished;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    bool started=clock_gettime(CLOCK_MONOTONIC,&start)==0;
    if(!started||!alive(cancelled)||
       !vr_db_transaction_begin(db,&tx,error)||
       !vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&r,error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='4s'",0,NULL,&r,error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!alive(cancelled)||!vr_db_transaction_query(tx,overview_sql,0,NULL,&r,error)||
       vr_db_result_type(r)!=VR_DB_RESULT_ROWS||vr_db_result_rows(r)!=1||vr_db_result_columns(r)!=1||
       clock_gettime(CLOCK_MONOTONIC,&finished)||!within(start,finished,4)||!alive(cancelled))goto done;
    size_t n=0;const char *text=vr_db_result_value(r,0,0,&n);
    if(!text||!n||n>OVERVIEW_CAP||memchr(text,0,n)||!depth_ok(text,n))goto done;
    char *copy=malloc(n+1);if(!copy)goto done;
    memcpy(copy,text,n);copy[n]=0;*body=copy;*length=n;ok=true;
done:
    /* Rust wraps the DB read in a four-second timeout (502); a received
     * SQL/connection error before that deadline is its generic DB 500.
     * Keep independently unqualified local projection failures as holds. */
    bool timed_out=!ok&&started&&clock_gettime(CLOCK_MONOTONIC,&finished)==0&&!within(start,finished,4);
    vr_db_result_free(r);
    bool release_ok=!tx||vr_db_transaction_rollback_checked(tx);
    if(ok&&!release_ok){
        free(*body);*body=NULL;*length=0;
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"overview read transaction release uncertain");
        return false;
    }
    /* Preserve the original query failure even if its connection also had
     * to be quarantined. The owner mutex's lock-busy hold is separate. */
    if(timed_out)vr_error_set(error,VR_ERROR_UNAVAILABLE,"overview database query timed out");
    else if(!ok&&error->code==VR_ERROR_LOCK_BUSY)vr_error_set(error,VR_ERROR_INTERNAL,"overview database lock error");
    else if(!ok&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_UNAVAILABLE,"overview database projection held");
    return ok;
}
static int64_t download_limit(const vr_json_document *doc,vr_json_value value){
    vr_json_value v=vr_json_object_get_value(doc,value,"max_concurrent");int64_t n=0;const char *text=NULL;size_t len=0;
    if(vr_json_value_i64(doc,v,&n)||(vr_json_value_is_string(doc,v,&text,&len)&&int64_text(text,len,&n)))return clamp(n,1,16);
    return 2;
}
/* vr_json_root_value exposes immutable nodes only. A mutated/cloned
 * object must serialize/reparse before copying its actual content. */
static bool copy_mutated(vr_json_document *dest,const char *key,const vr_json_document *source,vr_error *error){
    char *text=NULL;size_t n=0;vr_json_document *immutable=NULL;
    bool ok=vr_json_write(source,&text,&n,error)&&n<=OVERVIEW_CAP&&
        vr_json_parse(text,n,OVERVIEW_CAP,&immutable,error)&&vr_json_root_is_object(immutable)&&
        vr_json_object_copy_value_last(dest,key,immutable,vr_json_root_value(immutable),error);
    free(text);vr_json_document_free(immutable);return ok;
}
static bool project(const char *raw,size_t raw_len,const overview_observation *o,uint32_t workers,
                    char **body,size_t *length,vr_error *error){
    vr_json_document *doc=NULL,*cap=NULL,*local=NULL;bool ok=false,paused=false;
    if(!vr_json_parse(raw,raw_len,OVERVIEW_CAP,&doc,error)||!vr_json_root_is_object(doc))goto done;
    vr_json_value root=vr_json_root_value(doc),local_value=vr_json_object_get_value(doc,root,"local_render");
    if(!vr_json_value_is_object(doc,local_value)||!vr_json_object_bool(doc,"paused",&paused)||
       !vr_json_clone_object_last(doc,local_value,&local,error)||!vr_json_parse("{}",2,2,&cap,error))goto done;
    int64_t download=download_limit(doc,vr_json_object_get_value(doc,root,"download_limit"));
    int64_t subtitle=env_i64(&o->env[ENV_SUBTITLE],3,1,32);
    int64_t dubbing=env_i64(&o->env[ENV_DUBBING],1,1,2);
    if(env_equals(&o->env[ENV_YOUDUB_PARALLEL],"1")&&!env_equals(&o->env[ENV_DUBBING_BACKEND],"index-echo"))
        dubbing+=env_i64(&o->env[ENV_DUBBING_CPU_EXTRA],1,0,1);
    int64_t render=env_i64(&o->env[ENV_RENDER],1,1,6);
    int64_t publish=env_i64(&o->env[ENV_PUBLISH],1,1,32);
    if(!vr_json_object_set_i64(cap,"download",download,error)||!vr_json_object_set_i64(cap,"subtitle",subtitle,error)||
       !vr_json_object_set_i64(cap,"dubbing",dubbing,error)||!vr_json_object_set_i64(cap,"render",render,error)||
       !vr_json_object_set_i64(cap,"publish",publish,error))goto done;
    unit_state a=unit_online(&o->services[0]),b=unit_online(&o->services[1]);
    unit_state online=a==UNIT_ONLINE||b==UNIT_ONLINE?UNIT_ONLINE:a==UNIT_OFFLINE||b==UNIT_OFFLINE?UNIT_OFFLINE:UNIT_UNKNOWN;
    if(online==UNIT_UNKNOWN){
        if(!vr_json_object_set_null(local,"online",error)||!vr_json_object_set_null(local,"accepting",error))goto done;
    }else if(!vr_json_object_set_bool(local,"online",online==UNIT_ONLINE,error)||
             !vr_json_object_set_bool(local,"accepting",online==UNIT_ONLINE&&!paused,error))goto done;
    if(!vr_json_object_set_i64(local,"capacity",render,error)||!vr_json_object_set_u64(local,"worker_slots",workers,error)||
       !vr_json_object_remove(doc,"download_limit",error)||
       !copy_mutated(doc,"capacities",cap,error)||
       !copy_mutated(doc,"local_render",local,error)||
       !vr_json_write(doc,body,length,error)||!*body||!*length||*length>OVERVIEW_CAP)goto done;
    ok=true;
done:
    vr_json_document_free(doc);vr_json_document_free(cap);vr_json_document_free(local);
    if(!ok&&*body){free(*body);*body=NULL;*length=0;}
    return ok;
}
static char *copy_body(const char *raw,size_t len){
    if(!raw||!len||len>OVERVIEW_CAP)return NULL;
    char *p=malloc(len+1);if(p){memcpy(p,raw,len);p[len]=0;}return p;
}
bool vr_system_overview_read(vr_system_overview_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    char **body,size_t *length,vr_error *error){
    if(!authorized(o)){vr_error_set(error,VR_ERROR_UNAVAILABLE,"overview owner not qualified");return false;}
    if(!o||!db||db!=o->db||!body||*body||!length||*length||!error||!o->observe||
       o->worker_count<1||o->worker_count>32||atomic_load(&o->poisoned)||!alive(cancelled)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid overview owner");return false;
    }
    const uint32_t workers=o->worker_count;observe_fn observe=o->observe;void *context=o->context;
    struct timespec deadline,now,start,finish;
    if(clock_gettime(CLOCK_REALTIME,&deadline)){vr_error_set(error,VR_ERROR_UNAVAILABLE,"overview lock clock unavailable");return false;}
    deadline.tv_sec+=6;
    if(pthread_mutex_timedlock(&o->lock,&deadline)){vr_error_set(error,VR_ERROR_LOCK_BUSY,"overview snapshot busy");return false;}
    bool ready=false;char *raw=NULL,*projected=NULL,*copy=NULL;size_t raw_len=0,projected_len=0,selected_len=0;
    overview_observation *obs=NULL;
    if(!current(o,db,workers,observe,context)||!alive(cancelled)||clock_gettime(CLOCK_MONOTONIC,&now))goto done;
    if(o->cached&&within(o->cached_at,now,3)){
        copy=copy_body(o->cached,o->cached_len);
        if(!copy||!alive(cancelled)||!current(o,db,workers,observe,context))goto done;
        selected_len=o->cached_len;ready=true;goto done;
    }
    if(!db_snapshot(db,cancelled,&raw,&raw_len,error)||!alive(cancelled))goto done;
    obs=calloc(1,sizeof(*obs));if(!obs)goto done;
    /* An observer omitting a field does not turn it into a known default or
     * missing command. All nine observations require explicit classification. */
    for(size_t i=0;i<ENV_COUNT;i++)obs->env[i].kind=OBS_HELD;
    for(size_t i=0;i<2;i++)obs->services[i].kind=OBS_HELD;
    if(clock_gettime(CLOCK_MONOTONIC,&start)||!current(o,db,workers,observe,context)||!observe(context,cancelled,obs)||
       /* Each systemctl child has a two-second timeout. Permit bounded
        * spawn/reap overhead so a timed-out child is an unknown observation,
        * not a failed dashboard response. */
       clock_gettime(CLOCK_MONOTONIC,&finish)||!within(start,finish,3)||!alive(cancelled)||
       !current(o,db,workers,observe,context)||!valid_observation(obs)||
       !project(raw,raw_len,obs,workers,&projected,&projected_len,error))goto done;
    copy=copy_body(projected,projected_len);
    if(!copy||!alive(cancelled)||!current(o,db,workers,observe,context)||clock_gettime(CLOCK_MONOTONIC,&finish))goto done;
    free(o->cached);o->cached=projected;o->cached_len=projected_len;o->cached_at=finish;projected=NULL;
    selected_len=projected_len;ready=true;
done:
    free(obs);free(raw);free(projected);
    /* A failed unlock is uncertain lock ownership. Keep owner/cache, poison
     * permanently, discard only independent client copy, no second unlock
     * or retry; never expose output before verified release. */
    if(pthread_mutex_unlock(&o->lock)){
        atomic_store(&o->poisoned,true);free(copy);
        vr_error_set(error,VR_ERROR_INTERNAL,"overview owner release uncertain");return false;
    }
    if(ready&&copy&&alive(cancelled)&&current(o,db,workers,observe,context)){
        *body=copy;*length=selected_len;return true;
    }
    free(copy);
    if(error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_UNAVAILABLE,"overview snapshot held");
    return false;
}
