#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_process_claim_bridge.h"
#include "videoroll/agent_verification.h"
#include "videoroll/storage.h"
#include "videoroll/crypto.h"
#include "videoroll/secret_compat.h"
#include "sau_process_bridge_internal.h"
#include "sau_native_runtime.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <yyjson.h>
#define META_MAX (2U*1024U*1024U)
#define SECRET_MAX (2U*1024U*1024U+11U)
#define STATE_MAX (1024U*1024U)
typedef struct vr_sau_process_bridge_retained {
    vr_db_pool *db;const vr_config *cfg;char marker[37];unsigned timeout;
    const vr_sau_process_bridge_operator *ops;vr_sau_process_bridge_operator owned_ops;const atomic_bool *cancel;
    vr_sau_worker_claim_proof *claim;vr_sau_process_draft *process;
    vr_sau_private_runtime runtime;
    char *metadata,*name,*stored,*canonical;size_t metadata_n,stored_n,canonical_n;
    int video,cover;struct stat video_stat,cover_stat;char stored_hash[65];
    bool preflight_called,preflight_ok,material_prepared,refresh_written,runtime_attempted;
    vr_sau_draft_outcome before;vr_sau_observed_exit observed;
} bridge;
static bool registry_authority(void){return vr_sau_runtime_current();}
static bool native_flags(void){
    const char *check=getenv("VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK"),*pub=getenv("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH"),
       *legacy=getenv("VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX");
    return check&&!strcmp(check,"true")&&pub&&!strcmp(pub,"true")&&(!legacy||strcmp(legacy,"true"));
}
static bool enabled(void){
#if defined(VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE) && VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE == 1
    return registry_authority();
#else
    return false;
#endif
}
static bool active(bridge *b){return enabled()&&native_flags()&&(!b->cancel||!atomic_load(b->cancel));}
static bool hold(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static bool hash(const void *p,size_t n,const char *expected){
    unsigned char d[32];char out[65];if(!p||!expected||strlen(expected)!=64U||!vr_crypto_sha256(p,n,d))return false;
    for(size_t i=0;i<32U;i++)(void)snprintf(out+i*2U,3,"%02x",d[i]);vr_crypto_clear(d,sizeof(d));return !strcmp(out,expected);
}
static bool uuid(const char *s){unsigned char b[16];return s&&strlen(s)==36U&&vr_agent_uuid_parse(s,36,b);}
static bool owned_scope(const char *marker){
    if(!enabled()||!uuid(marker))return false;
#ifdef VR_SAU_NATIVE_RUNTIME
    return vr_sau_runtime_marker(marker);
#else
    if(vr_sau_runtime_current()&&!vr_sau_runtime_marker(marker))return false;
    static const char *paths[][2]={{"/proc/self/ns/net","/proc/1/ns/net"},{"/proc/self/ns/mnt","/proc/1/ns/mnt"}};
    for(size_t i=0;i<2;i++){char a[128],b[128];ssize_t n=readlink(paths[i][0],a,sizeof(a)),m=readlink(paths[i][1],b,sizeof(b));
       if(n<=0||m<=0||n>=(ssize_t)sizeof(a)||m>=(ssize_t)sizeof(b)||(n==m&&!memcmp(a,b,(size_t)n)))return false;}
    return true;
#endif
}
static bool key_owner(const char *task,const char *key){
    if(!uuid(task)||!key||strlen(key)>1024U||strncmp(key,"v2/",3)||!vr_storage_key_valid(key,strlen(key)))return false;
    const char *category=key+3,*slash=strchr(category,'/');if(!slash)return false;
    static const char *const names[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};bool known=false;
    for(size_t i=0;i<7U;i++)if(strlen(names[i])==(size_t)(slash-category)&&!memcmp(category,names[i],strlen(names[i])))known=true;
    const char *owner=slash+1,*leaf=strchr(owner,'/');return known&&leaf&&leaf[1]&&(size_t)(leaf-owner)==36U&&!memcmp(owner,task,36U);
}
static bool guard(void *context,vr_error *e){return active(context)?true:hold(e,"SAU owned media proof interrupted");}
static bool compatible_fd(int fd,const struct stat *st){
    struct stat a;return fd>=0&&fstat(fd,&a)==0&&S_ISREG(a.st_mode)&&S_ISREG(st->st_mode)&&a.st_dev==st->st_dev&&a.st_ino==st->st_ino&&
       a.st_mode==st->st_mode&&a.st_uid==st->st_uid&&a.st_gid==st->st_gid&&a.st_nlink==st->st_nlink&&a.st_size==st->st_size&&
       a.st_mtim.tv_sec==st->st_mtim.tv_sec&&a.st_mtim.tv_nsec==st->st_mtim.tv_nsec&&a.st_ctim.tv_sec==st->st_ctim.tv_sec&&a.st_ctim.tv_nsec==st->st_ctim.tv_nsec;
}
static bool current(bridge *b,const vr_sau_worker_claim_view *v,const char *started,vr_db_result **material,vr_error *e){
    if(material)*material=NULL;
    if(!active(b)||!owned_scope(b->marker)||!v||!v->work||!v->work->account_valid||
       !b->ops->exclusive_actor(b->ops->context,v,b->cancel,e))return false;
    const vr_sau_draft_work *w=v->work;char remaining[16];(void)snprintf(remaining,sizeof(remaining),"%u",b->timeout+30U);
    const char *p[]={w->task,w->account,w->job,w->event,w->platform,w->key,w->owner,w->generation,*w->batch?w->batch:NULL,
       v->metadata_sha256,v->account_name_sha256,v->stored_credential_sha256,v->rotated_at,started,b->marker,remaining};
    vr_db_result *r=NULL;bool ok=false;
    static const char sql[]="SELECT CASE WHEN $14::timestamptz IS NULL AND octet_length(j.meta_json::text)<=2097152 THEN j.meta_json::text END,"
       " CASE WHEN $14::timestamptz IS NULL AND octet_length(a.name)<=1024 THEN a.name END,"
        " CASE WHEN $14::timestamptz IS NULL AND octet_length(a.secrets_encrypted) BETWEEN 1 AND 2097163 THEN a.secrets_encrypted END"
       " FROM tasks t JOIN accounts a ON a.id=$2::uuid JOIN publish_jobs j ON j.task_id=t.id AND j.account_id=a.id"
       " JOIN operation_inbox i ON i.operation_key=j.operation_key JOIN outbox_events o ON o.operation_key=j.operation_key"
#ifdef VR_SAU_NATIVE_RUNTIME
        " WHERE inet_server_addr() IS NULL AND $15::text IS NOT NULL"
#else
        " WHERE current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS(SELECT 1 FROM app_settings WHERE key='b106.synthetic.sau-publish' AND value_json=to_jsonb($15::text))"
#endif
       " AND t.id=$1::uuid AND t.runtime_owner='rust' AND t.source_license::text<>'unknown' AND t.status::text<>'canceled' AND t.stopped_status IS NULL AND t.restart_generation=$8::integer"
       " AND a.platform::text=$5::text AND a.is_active AND a.check_state='valid' AND encode(sha256(convert_to(a.name,'UTF8')),'hex')=$11::text"
       " AND encode(sha256(convert_to(a.secrets_encrypted,'UTF8')),'hex')=$12::text AND a.rotated_at IS NOT DISTINCT FROM $13::timestamptz"
       " AND NOT EXISTS(SELECT 1 FROM operation_inbox login WHERE login.runtime_engine='rust-sau-login' AND login.status IN ('pending','processing')"
       " AND login.request_json->>'platform'=a.platform::text AND login.request_json->>'account_name'=a.name)"
       " AND j.id=$3::uuid AND j.platform::text=$5::text AND j.operation_key=$6::text AND j.batch_id IS NOT DISTINCT FROM $9::uuid"
       " AND j.state='submitting' AND j.started_at IS NOT DISTINCT FROM $14::timestamptz AND j.finished_at IS NULL AND j.lease_owner=$7::text"
       " AND isfinite(j.lease_until) AND j.lease_until>clock_timestamp()+($16::bigint*interval '1 second')"
       " AND COALESCE(j.external_id,'')='' AND COALESCE(j.external_url,'')='' AND COALESCE(j.bvid,'')='' AND COALESCE(j.aid,'')=''"
       " AND encode(sha256(convert_to(j.meta_json::text,'UTF8')),'hex')=$10::text"
       " AND o.id=$4::uuid AND o.status='native_running' AND o.lease_owner=$7::text AND o.delivered_at IS NULL"
       " AND o.event_type='publish.dispatch' AND o.aggregate_type='publish_job' AND o.aggregate_id=j.id::text"
       " AND o.task_name='social_publisher.process_job' AND o.args_json->'args'=jsonb_build_array(j.id::text)"
       " AND isfinite(o.lease_until) AND o.lease_until>clock_timestamp()+($16::bigint*interval '1 second')"
       " AND i.runtime_engine='rust-sau-publish' AND i.status='processing' AND i.request_json->>'job_id'=j.id::text AND i.lease_owner=$7::text"
       " AND i.lease_token IS NULL AND i.completed_at IS NULL AND isfinite(i.lease_until) AND i.lease_until>clock_timestamp()+($16::bigint*interval '1 second')"
       " AND NOT EXISTS(SELECT 1 FROM outbox_events x WHERE x.operation_key=o.operation_key AND x.id<>o.id)";
    if(!vr_db_query_params(b->db,sql,16,p,&r,e)||vr_db_result_rows(r)!=1U)goto done;
    if(material){*material=r;r=NULL;}ok=true;
done:vr_db_result_free(r);return ok;
}
static bool cell(vr_db_result *r,size_t col,size_t cap,char **out,size_t *length){
    size_t n=0;const char *s=vr_db_result_value(r,0,col,&n);if(!s||!n||n>cap||memchr(s,0,n))return false;
    char *copy=malloc(n+1U);if(!copy)return false;memcpy(copy,s,n);copy[n]=0;*out=copy;*length=n;return true;
}
static bool media_open(bridge *b,const vr_sau_worker_claim_view *v,const char *key,bool cover,int *fd,struct stat *identity,vr_error *e){
    if(!active(b)||!key_owner(v->work->task,key)||!current(b,v,NULL,NULL,e))return false;
    vr_db_result *r=NULL;bool ok=false;const char *p[]={v->work->task,key,cover?"true":"false"};
    if(!vr_db_query_params(b->db,"SELECT o.checksum_sha256,o.size_bytes::text FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key AND o.state='live'"
       " WHERE a.task_id=$1::uuid AND a.storage_key=$2::text AND (($3::boolean AND a.kind='cover_image') OR (NOT $3::boolean AND a.kind::text IN ('video_raw','video_final','video_dubbed')))"
       " AND (a.sha256 IS NULL OR a.sha256='' OR lower(a.sha256)=o.checksum_sha256) AND (a.size_bytes IS NULL OR a.size_bytes=o.size_bytes)"
       " AND EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=o.storage_key AND r.owner_type='task' AND r.owner_id=a.task_id AND r.role=a.kind::text)"
       " ORDER BY a.created_at DESC,a.id DESC LIMIT 1",3,p,&r,e)||vr_db_result_rows(r)!=1U)goto done;
    const char *sha=vr_db_result_value(r,0,0,NULL),*size=vr_db_result_value(r,0,1,NULL);char *end=NULL;errno=0;
    if(!sha||strlen(sha)!=64U||!size||!*size||*size=='-')goto done;
    uintmax_t expected=strtoumax(size,&end,10);if(errno||!end||*end||!expected||expected>INT64_MAX)goto done;
    uint64_t opened=0,actual=0;char hash_out[65];*fd=vr_storage_open_file(b->cfg->storage_root,key,&opened,e);
    if(*fd<0||opened!=(uint64_t)expected||fstat(*fd,identity)!=0||!S_ISREG(identity->st_mode)||identity->st_size<=0||
       !vr_storage_fd_sha256_controlled(*fd,hash_out,&actual,guard,b,e)||actual!=opened||strcmp(sha,hash_out)||!compatible_fd(*fd,identity))goto done;
    ok=active(b);
done:vr_db_result_free(r);return ok;
}
static bool canonical_copy(void *context,const char *state,size_t n,vr_error *e){
    bridge *b=context;if(!active(b)||!state||!n||n>STATE_MAX||b->canonical||memchr(state,0,n))return false;
    b->canonical=malloc(n+1U);if(!b->canonical)return false;memcpy(b->canonical,state,n);b->canonical[n]=0;b->canonical_n=n;(void)e;return true;
}
static const char *text(yyjson_val *v){
    if(!yyjson_is_str(v))return "";const char *s=yyjson_get_str(v);return s&&strlen(s)==yyjson_get_len(v)?s:NULL;
}
static bool prepare(void *context,const vr_sau_worker_claim_view *v,vr_sau_process_material *material,const atomic_bool *cancel,vr_error *e){
    bridge *b=context;(void)cancel;vr_db_result *r=NULL;yyjson_doc *d=NULL;char *decoded=NULL;size_t decoded_n=0,name_n=0;bool ok=false;
    b->before=VR_SAU_DRAFT_BEFORE_FENCE;
    if(!current(b,v,NULL,&r,e)||!cell(r,0,META_MAX,&b->metadata,&b->metadata_n)||
       !cell(r,1,1024U,&b->name,&name_n)||!cell(r,2,SECRET_MAX,&b->stored,&b->stored_n)||
       !hash(b->metadata,b->metadata_n,v->metadata_sha256)||!hash(b->name,name_n,v->account_name_sha256)||
       !hash(b->stored,b->stored_n,v->stored_credential_sha256))goto done;
    memcpy(b->stored_hash,v->stored_credential_sha256,65U);
    /* Original owned media path and kind first, no credential to runtime
     * until immutable selected asset and exact metadata are qualified. */
    b->before=VR_SAU_DRAFT_BEFORE_MEDIA;d=yyjson_read(b->metadata,b->metadata_n,0);if(!d)goto done;
    yyjson_val *root=yyjson_doc_get_root(d);const char *video=text(yyjson_obj_get(yyjson_obj_get(root,"video"),"key")),
        *cover=text(yyjson_obj_get(yyjson_obj_get(root,"cover"),"key"));
    if(!video||!*video||!cover||!media_open(b,v,video,false,&b->video,&b->video_stat,e))goto done;
    if(*cover&&strcmp(v->work->platform,"douyin")&&!media_open(b,v,cover,true,&b->cover,&b->cover_stat,e))goto done;
    b->before=VR_SAU_DRAFT_BEFORE_CREDENTIAL;
    if(!vr_secret_compat_decode(b->stored,b->stored_n,&decoded,&decoded_n,e)||!decoded||!decoded_n||
       !vr_sau_canonical_process_consume_private((const unsigned char*)decoded,decoded_n,canonical_copy,b,e)||
       !b->canonical||!active(b))goto done;
    b->runtime_attempted=true;
    if(!b->ops->runtime(b->ops->context,v,&b->runtime,b->cancel,e)||!current(b,v,NULL,NULL,e))goto done;
    *material=(vr_sau_process_material){.executable_fd=b->runtime.executable_fd,.cwd_fd=b->runtime.cwd_fd,.cookies_fd=b->runtime.cookies_fd,
       .video_fd=b->video,.cover_fd=b->cover,.executable=b->runtime.executable,.cwd=b->runtime.cwd,.cookies=b->runtime.cookies,
       .video=b->video_stat,.cover=b->cover_stat,.metadata_json=b->metadata,.metadata_length=b->metadata_n,.raw_account_name=b->name,
       .stored_credential_sha256=b->stored_hash,.storage_state=(const unsigned char*)b->canonical,.storage_state_length=b->canonical_n,.timeout_seconds=b->timeout};
    b->material_prepared=true;ok=true;
done:
    vr_secret_compat_free(decoded,decoded_n);yyjson_doc_free(d);vr_db_result_free(r);return ok?true:hold(e,"SAU original media or credential preparation held");
}
static void release_material(void *context,vr_sau_process_material *material){
    bridge *b=context;(void)material;
    if(b->video>=0){close(b->video);b->video=-1;}if(b->cover>=0){close(b->cover);b->cover=-1;}
    if(b->canonical){vr_crypto_clear(b->canonical,b->canonical_n);free(b->canonical);b->canonical=NULL;b->canonical_n=0;}
    free(b->metadata);b->metadata=NULL;free(b->name);b->name=NULL;
    if(b->runtime_attempted){b->ops->release_runtime_handles(b->ops->context,&b->runtime);b->runtime_attempted=false;}
    b->runtime=(vr_sau_private_runtime){.executable_fd=-1,.cwd_fd=-1,.cookies_fd=-1};
}
static bool authorize_started(void *context,const vr_sau_worker_claim_view *v,const char *started,const atomic_bool *cancel,vr_error *e){
    (void)cancel;return started&&*started&&current(context,v,started,NULL,e);
}
static bool attach_child(void *context,pid_t child,const vr_sau_worker_claim_view *v,vr_error *e){bridge *b=context;return active(b)&&b->ops->attach_child(b->ops->context,child,v,e);}
static bool claim_reaper(void *context,const vr_sau_worker_claim_view *v,void **opaque,vr_error *e){bridge *b=context;return active(b)&&b->ops->claim_reaper(b->ops->context,v,opaque,e);}
static bool check_reaper(void *context,void *opaque,const vr_sau_worker_claim_view *v,vr_error *e){
    bridge *b=context;/* Cleanup still required after cancellation. */return enabled()&&b->ops->check_reaper(b->ops->context,opaque,v,e);
}
static void release_reaper(void *context,void *opaque){bridge *b=context;b->ops->release_reaper(b->ops->context,opaque);}
static bool prove_cleanup(void *context,pid_t child,const vr_sau_worker_claim_view *v,vr_error *e){bridge *b=context;return enabled()&&b->ops->prove_cleanup(b->ops->context,child,v,e);}
static bool capture(void *context,vr_db_transaction *tx,const char *marker,const vr_sau_draft_work *w,vr_error *e){
    bridge *b=context;return active(b)&&!b->claim&&vr_sau_worker_claim_capture_draft(tx,marker,w,&b->claim,e);
}
static bool preflight(void *context,const vr_sau_worker_claim_view *v,const atomic_bool *cancel,vr_error *e){
    bridge *b=context;b->preflight_called=true;b->preflight_ok=vr_sau_process_preflight_draft(b->process,v,cancel,e);return b->preflight_ok;
}
static bool observe(void *context,const vr_sau_worker_claim_view *v,const char *started,vr_sau_observed_exit *out,const atomic_bool *cancel,vr_error *e){
    bridge *b=context;
    if(!vr_sau_process_observer_draft(b->process,v,started,out,cancel,e))return false;
    b->observed=*out;return true;
}
typedef struct {bridge *b;vr_db_transaction *tx;const vr_sau_worker_claim_view *v;} refresh_context;
static bool write_refresh(void *context,const char *canonical,size_t length,vr_error *e){
    refresh_context *x=context;bridge *b=x->b;const vr_sau_worker_claim_view *v=x->v;
    if(!active(b)||!b->stored||!hash(b->stored,b->stored_n,v->stored_credential_sha256)||
       !canonical||length<12U||length>2U*STATE_MAX+11U||strncmp(canonical,"dbplain:v1:",11U)||memchr(canonical,0,length))return false;
    /* Original exact conditional write: 0 rows if account rotated/disabled
     * is successful old-execution settlement; no updated_at/rotation change. */
    vr_db_result *r=NULL;unsigned long changed=0;
    const char *p[]={v->work->account,canonical,v->rotated_at,b->stored};
    bool ok=vr_db_transaction_query(x->tx,"UPDATE accounts SET secrets_encrypted=$2::text WHERE id=$1::uuid AND is_active AND check_state='valid'"
       " AND rotated_at IS NOT DISTINCT FROM $3::timestamptz AND secrets_encrypted=$4::text",4,p,&r,e)&&
       vr_db_result_affected_rows(r,&changed)&&changed<=1U;
    vr_db_result_free(r);if(ok)b->refresh_written=true;return ok;
}
static bool refresh(void *context,vr_db_transaction *tx,const vr_sau_worker_claim_view *v,const char *started,vr_error *e){
    bridge *b=context;if(!active(b)||!b->observed.refreshed_credential_available||b->refresh_written)return false;
    refresh_context x={b,tx,v};return vr_sau_process_consume_refresh_draft(b->process,v,started,write_refresh,&x,e);
}

static void wipe_bridge(bridge *b){
    if(b->stored){vr_secret_compat_free(b->stored,b->stored_n);b->stored=NULL;b->stored_n=0;}
    if(b->canonical){vr_crypto_clear(b->canonical,b->canonical_n);free(b->canonical);b->canonical=NULL;b->canonical_n=0;}
    free(b->metadata);b->metadata=NULL;free(b->name);b->name=NULL;
    if(b->video>=0){close(b->video);b->video=-1;}if(b->cover>=0){close(b->cover);b->cover=-1;}
}
static void dispose(bridge *b){
    if(!b)return;wipe_bridge(b);vr_sau_worker_claim_proof_free(b->claim);vr_crypto_clear(b,sizeof(*b));free(b);
}
bool vr_sau_process_bridge_retained_close(vr_sau_process_bridge_retained **ref,vr_error *e){
    if(!enabled()||!ref||!*ref)return hold(e,"SAU retained process authority unavailable");
    bridge *b=*ref;
    if(b->process&&!vr_sau_process_draft_close(&b->process,e))return hold(e,"SAU retained process requires explicit reconciliation");
    dispose(b);*ref=NULL;return true;
}
vr_sau_process_bridge_result vr_sau_process_claim_bridge_draft(vr_db_pool *db,const vr_config *cfg,const char *marker,unsigned timeout,
    const vr_sau_process_bridge_operator *ops,const atomic_bool *cancel,vr_sau_process_bridge_retained **retained,vr_error *e){
    if(!enabled()||!native_flags()||!db||!cfg||!cfg->storage_root||!*cfg->storage_root||!owned_scope(marker)||!timeout||timeout>14400U||!ops||
       !ops->runtime||!ops->release_runtime_handles||!ops->exclusive_actor||!ops->attach_child||!ops->claim_reaper||
       !ops->check_reaper||!ops->release_reaper||!ops->prove_cleanup||!retained||*retained){
        hold(e,"SAU process bridge registry authority unavailable");return VR_SAU_BRIDGE_HELD;
    }
    bridge *b=calloc(1,sizeof(*b));if(!b)return VR_SAU_BRIDGE_HELD;
    b->db=db;b->cfg=cfg;memcpy(b->marker,marker,37U);b->timeout=timeout;b->owned_ops=*ops;b->ops=&b->owned_ops;b->cancel=cancel;
    b->video=b->cover=-1;b->runtime=(vr_sau_private_runtime){.executable_fd=-1,.cwd_fd=-1,.cookies_fd=-1};
    vr_sau_process_operator proc={prepare,release_material,authorize_started,attach_child,claim_reaper,check_reaper,release_reaper,prove_cleanup,b};
    const char *phase="construct process";
    vr_sau_process_bridge_result result=VR_SAU_BRIDGE_HELD;vr_sau_draft_claim_result got;vr_sau_draft_work work;
    vr_sau_refresh_commit_proof *ticket=NULL;vr_sau_worker_claim_view snapshot={0};const char *started=NULL;
    if(!vr_sau_process_draft_new(&proc,&b->process,e))goto done;
    phase="claim and capture immutable ledger proof";
    if(!vr_sau_publish_claim_with_capture_draft(db,true,marker,timeout,cancel,&got,&work,capture,b,e)){
        result=VR_SAU_BRIDGE_UNKNOWN_RETAINED;goto done;}
    if(got==VR_SAU_DRAFT_EMPTY){result=VR_SAU_BRIDGE_EMPTY;goto done;}
    if(got==VR_SAU_DRAFT_ACKNOWLEDGED){result=VR_SAU_BRIDGE_ACK;goto done;}
    if(got!=VR_SAU_DRAFT_CLAIMED)goto done;
    if(!work.account_valid){
        if(vr_sau_publish_finish_draft(db,marker,&work,VR_SAU_DRAFT_BEFORE_ACCOUNT,cancel,e))result=VR_SAU_BRIDGE_BEFORE_SETTLED;
        else result=VR_SAU_BRIDGE_UNKNOWN_RETAINED;goto done;
    }
    if(!b->claim){result=VR_SAU_BRIDGE_UNKNOWN_RETAINED;goto done;}
    phase="preflight and durable start marker";
    if(!vr_sau_worker_mark_started_draft(db,marker,b->claim,timeout,preflight,b,cancel,e)){
        if(vr_sau_runtime_current())fprintf(stderr,"SAU publication preflight called=%d prepared=%d material=%d category=%u\n",b->preflight_called,b->preflight_ok,b->material_prepared,(unsigned)b->before);
        /* Successful preflight may have crossed marker commit. If the
         * actual material was prepared but B150 failed argv/exclusive-cookie
         * validation, exact before error category is not yet qualified;
         * hold rather than inventing media/credential fault. Earlier known
         * failed material proof may use existing before-start fence. */
        if(!b->preflight_ok&&!b->material_prepared&&vr_sau_process_draft_close(&b->process,e)&&
           vr_sau_publish_finish_draft(db,marker,&work,b->preflight_called?b->before:VR_SAU_DRAFT_BEFORE_FENCE,cancel,e))result=VR_SAU_BRIDGE_BEFORE_SETTLED;
        else result=VR_SAU_BRIDGE_UNKNOWN_RETAINED;goto done;
    }
    phase="committed start snapshot";
    if(!vr_sau_worker_started_snapshot_draft(b->claim,&snapshot,&started,e)){result=VR_SAU_BRIDGE_UNKNOWN_RETAINED;goto done;}
    phase="child execution and exact cleanup";
    if(!vr_sau_process_launch_draft(b->process,&snapshot,started,cancel,e)){result=VR_SAU_BRIDGE_UNKNOWN_RETAINED;goto done;}
    phase="terminal receipt and credential refresh transaction";
    if(!vr_sau_worker_finish_with_refresh_draft(db,marker,b->claim,observe,b,refresh,b,&ticket,cancel,e)){result=VR_SAU_BRIDGE_UNKNOWN_RETAINED;goto done;}
    result=VR_SAU_BRIDGE_OBSERVED_SETTLED;
    phase="committed credential cleanup";
    if(b->observed.refreshed_credential_available&&(!ticket||!b->refresh_written||
       !vr_sau_process_refresh_committed_draft(b->process,&snapshot,started,ticket,e)))result=VR_SAU_BRIDGE_SETTLED_CLEANUP_RETAINED;
done:
    if(vr_sau_runtime_current()&&(result==VR_SAU_BRIDGE_UNKNOWN_RETAINED||result==VR_SAU_BRIDGE_SETTLED_CLEANUP_RETAINED))
        fprintf(stderr,"SAU publication evidence retained at %s\n",phase);
    vr_sau_worker_refresh_commit_free(ticket);
    if(b->process&&!vr_sau_process_draft_close(&b->process,e)){
        /* Preserve heap owner + process context, no dangling stack
         * callback and no credential bytes retained for automatic retry.
         * Caller must keep trusted runtime context alive until resolved. */
        wipe_bridge(b);b->cancel=NULL;
        *retained=b;
        return result==VR_SAU_BRIDGE_OBSERVED_SETTLED||result==VR_SAU_BRIDGE_SETTLED_CLEANUP_RETAINED?
            VR_SAU_BRIDGE_SETTLED_CLEANUP_RETAINED:VR_SAU_BRIDGE_UNKNOWN_RETAINED;
    }
    dispose(b);return result;
}
