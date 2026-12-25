#define _POSIX_C_SOURCE 200809L
#include "videoroll/explicit_after_render_publication_draft.h"
#include "videoroll/storage.h"
#include "videoroll/publish_media_locked_bridge_draft.h"
#include "videoroll/json.h"
#include "videoroll/crypto.h"
#include "subtitle_request.h"
#include <sys/stat.h>
#include <unistd.h>
#include <inttypes.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
#define MAX (2U*1024U*1024U)
#define KMAX 1024U
#define QUALIFIED(v) "octet_length((" v ")::text)<=2097152 AND NOT jsonb_path_exists((" v "),'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') AND NOT jsonb_path_exists((" v "),'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')"

typedef struct {
    char *configured,*request,*payload;
    char raw[KMAX+1U],raw_sha[65],video[KMAX+1U],video_sha[65],render_job[37],execution[37],asset[37],render_digest[65];
    uint64_t raw_size,video_size;
    bool remote;
} proof;
typedef struct {vr_db_pool *db;const vr_config *cfg;const proof *original;} recheck_context;
static bool active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static int fail(vr_error *e,int status,const char *s){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:status==409?VR_ERROR_CONFLICT:
      status==501||status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",s);return status;
}
static bool uuid(const char *s){char id[37];return s&&vr_subtitle_uuid(s,strlen(s),id)&&!strcmp(s,id);}
static bool sha(const char *s){
    if(!s||strlen(s)!=64U)return false;
    for(size_t i=0;i<64U;++i)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
static bool parent_ok(const vr_publish_auto_parent *p){
    return p&&uuid(p->task_id)&&uuid(p->workflow_id)&&uuid(p->job_id)&&uuid(p->lease_token)&&p->stage&&!strcmp(p->stage,"publish");
}
static bool query(vr_db_pool *db,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_query_params(db,sql,n,p,r,e);
}
static bool text(vr_db_result *r,size_t col,char *out,size_t cap){
    size_t n=0;const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,col,&n):NULL;
    if(!v||!n||n>=cap||memchr(v,0,n))return false;memcpy(out,v,n);out[n]=0;return true;
}
static int flag(vr_db_result *r,size_t col){
    const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,col,NULL):NULL;
    return v&&!strcmp(v,"t")?1:v&&!strcmp(v,"f")?0:-1;
}
static bool number(const char *s,uint64_t *n){
    if(!s||!*s)return false;
    uint64_t out=0;
    for(;*s;++s){if(*s<'0'||*s>'9')return false;unsigned v=(unsigned)(*s-'0');
        if(out>((uint64_t)INT64_MAX-v)/10U)return false;out=10U*out+v;}
    if(!out)return false;*n=out;return true;
}
static void proof_clear(proof *p){
    if(p->configured){vr_crypto_clear(p->configured,strlen(p->configured));free(p->configured);}
    if(p->request){vr_crypto_clear(p->request,strlen(p->request));free(p->request);}
    if(p->payload){vr_crypto_clear(p->payload,strlen(p->payload));free(p->payload);}
    memset(p,0,sizeof(*p));
}
static bool digest_active(void *opaque,vr_error *e){
    if(active(opaque))return true;
    fail(e,503,"after_render digest canceled");return false;
}
static bool stamp(const struct stat *a,const struct stat *b){
    return S_ISREG(a->st_mode)&&S_ISREG(b->st_mode)&&a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&
       a->st_size==b->st_size&&a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
       a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
/* Actual source descriptor proof, called only behind hard-off upstream
 * macro. No supplied digest trusted, no decoder/process, no file write. */
static bool file_digest(const char *root,const char *key,const atomic_bool *cancel,char out[65],uint64_t *size,vr_error *e){
    if(!active(cancel)||!key||strlen(key)>KMAX||!vr_storage_key_valid(key,strlen(key)))return false;
    uint64_t opened=0,hashed=0,named_size=0;struct stat before,after,named;
    int fd=vr_storage_open_file(root,key,&opened,e),other=-1;bool ok=false;
    if(fd<0||!opened||opened>(uint64_t)INT64_MAX||fstat(fd,&before)!=0||!S_ISREG(before.st_mode))goto done;
    if(!vr_storage_fd_sha256_controlled(fd,out,&hashed,digest_active,(void*)cancel,e)||hashed!=opened||
       fstat(fd,&after)!=0||!stamp(&before,&after)||!active(cancel))goto done;
    other=vr_storage_open_file(root,key,&named_size,e);
    if(other<0||named_size!=opened||fstat(other,&named)!=0||!stamp(&after,&named)||!sha(out))goto done;
    *size=hashed;ok=true;
done:if(other>=0)close(other);if(fd>=0)close(fd);
    if(!ok){*size=0;out[0]=0;}return ok;
}
static bool parent_live(vr_db_pool *db,const vr_publish_auto_parent *p,vr_db_result **r,vr_error *e){
    char gen[24];(void)snprintf(gen,sizeof(gen),"%" PRId32,p->generation);
    const char *v[]={p->job_id,p->workflow_id,p->task_id,p->lease_token,gen};
    return query(db,"SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id "
       "WHERE j.id=$1::uuid AND j.workflow_id=$2::uuid AND j.task_id=$3::uuid AND j.lease_token=$4::uuid AND j.generation=$5::integer "
       "AND w.generation=$5::integer AND w.task_id=$3::uuid AND j.stage='publish' AND w.current_stage='publish' AND j.state='running' "
       "AND w.state='running' AND isfinite(j.lease_until) AND j.lease_until>now() AND j.lease_until>clock_timestamp() "
       "AND t.runtime_owner='rust' AND t.source_license::text<>'unknown' AND t.stopped_status IS NULL AND t.status::text<>'canceled')",5,v,r,e)&&flag(*r,0)==1;
}
static int configured(vr_db_pool *db,const vr_publish_auto_parent *p,proof *out,vr_db_result **r,vr_error *e){
    char gen[24];(void)snprintf(gen,sizeof(gen),"%" PRId32,p->generation);
    const char *v[]={p->workflow_id,p->task_id,gen};
    if(!query(db,"SELECT CASE WHEN configuration ? 'after_render_publish' THEN 'explicit' ELSE 'absent' END,"
       "CASE WHEN " QUALIFIED("configuration->'after_render_publish'") " THEN (configuration->'after_render_publish')::text END,"
       "CASE WHEN jsonb_typeof(configuration->'after_render_input'->'key')='string' AND octet_length(configuration->'after_render_input'->>'key')<=1024 "
       " THEN configuration->'after_render_input'->>'key' END,"
       "CASE WHEN jsonb_typeof(configuration->'after_render_input'->'sha256')='string' AND octet_length(configuration->'after_render_input'->>'sha256')=64 "
       " THEN configuration->'after_render_input'->>'sha256' END FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer",3,v,r,e))return 500;
    char mode[16];if(!text(*r,0,mode,sizeof(mode)))return fail(e,409,"conflict: automatic publication workflow lost");
    if(!strcmp(mode,"absent"))return fail(e,501,"dynamic automatic publication profile preparation is separate");
    size_t n=0;const char *payload=vr_db_result_value(*r,0,1,&n);
    if(!payload||!n||n>MAX||memchr(payload,0,n))return fail(e,501,"after_render configured payload outside qualified bounds");
    out->configured=strndup(payload,n);if(!out->configured)return 500;
    if(!text(*r,2,out->raw,sizeof(out->raw))||!text(*r,3,out->raw_sha,sizeof(out->raw_sha))||!sha(out->raw_sha)||
       !vr_storage_key_valid(out->raw,strlen(out->raw)))
        return fail(e,409,"conflict: explicit publication missing original input digest");
    return 200;
}
static int original_input(vr_db_pool *db,const vr_config *cfg,const vr_publish_auto_parent *p,proof *out,
    const atomic_bool *cancel,vr_db_result **r,vr_error *e){
    const char *v[]={p->task_id,"video_raw"};
    if(!query(db,"SELECT CASE WHEN octet_length(storage_key)<=1024 THEN storage_key END,sha256,size_bytes::text FROM assets "
       "WHERE task_id=$1::uuid AND kind::text=$2 ORDER BY created_at DESC,id DESC LIMIT 1",2,v,r,e))return 500;
    char current[KMAX+1U],recorded[65],bytes[24],actual[65];uint64_t wanted=0;
    if(!text(*r,0,current,sizeof(current))||strcmp(current,out->raw)||!text(*r,1,recorded,sizeof(recorded))||strcmp(recorded,out->raw_sha)||
       !text(*r,2,bytes,sizeof(bytes))||!number(bytes,&wanted))
        return fail(e,409,"conflict: explicit after_render original video changed");
    if(!vr_publish_all_task_key_draft(p->task_id,out->raw))
        return fail(e,409,"conflict: explicit after_render original video changed");
    if(!strncmp(out->raw,"v2/",3U)){
        if(!query(db,"SELECT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$1 AND state='live' AND checksum_sha256=$2 AND size_bytes=$3::bigint)",3,
           (const char *const[]){out->raw,out->raw_sha,bytes},r,e))return 500;
        if(flag(*r,0)!=1)return fail(e,409,"conflict: explicit after_render original video changed");
    }
    if(!file_digest(cfg->storage_root,out->raw,cancel,actual,&out->raw_size,e)||strcmp(actual,out->raw_sha)||wanted!=out->raw_size)
        return fail(e,active(cancel)?409:503,"conflict: explicit after_render original video changed");
    return 200;
}
static int render_receipt(vr_db_pool *db,const vr_config *cfg,const vr_publish_auto_parent *p,proof *out,
    const atomic_bool *cancel,vr_db_result **r,vr_error *e){
    char gen[24];(void)snprintf(gen,sizeof(gen),"%" PRId32,p->generation);
    const char *v[]={p->workflow_id,p->task_id,gen};
    /* Only original required receipt projection. Exact full remote
     * e.output_json/j.result equality is checked inside DB, never
     * release unrelated render result fields. */
    if(!query(db,"SELECT id::text,CASE WHEN " QUALIFIED("result") " AND jsonb_typeof(result->'storage_key')='string' "
       "AND octet_length(result->>'storage_key')<=1024 THEN result->>'storage_key' END,"
       "COALESCE(result->'reused'='true'::jsonb,false),COALESCE(result->'remote_completed'='true'::jsonb,false),"
       "CASE WHEN jsonb_typeof(result->'sha256')='string' AND octet_length(result->>'sha256')=64 THEN result->>'sha256' END,"
       "CASE WHEN jsonb_typeof(result->'size_bytes')='number' AND result->>'size_bytes' ~ '^[1-9][0-9]{0,18}$' THEN result->>'size_bytes' END,"
       "CASE WHEN jsonb_typeof(result->'remote_execution_id')='string' AND octet_length(result->>'remote_execution_id')<=64 THEN result->>'remote_execution_id' END,"
       "CASE WHEN jsonb_typeof(result->'asset_id')='string' AND octet_length(result->>'asset_id')<=64 THEN result->>'asset_id' END,"
       "CASE WHEN " QUALIFIED("result") " THEN encode(sha256(convert_to(result::text,'UTF8')),'hex') END"
       " FROM vr2_jobs WHERE workflow_id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer AND stage='render' AND state='succeeded'",3,v,r,e))return 500;
    if(vr_db_result_rows(*r)!=1U||!text(*r,0,out->render_job,sizeof(out->render_job))||!uuid(out->render_job))
        return fail(e,409,"conflict: after_render requires this generation's successful render receipt");
    if(!text(*r,1,out->video,sizeof(out->video))||!vr_storage_key_valid(out->video,strlen(out->video)))
        return fail(e,409,"conflict: render receipt missing storage key");
    if(!text(*r,8,out->render_digest,sizeof(out->render_digest))||!sha(out->render_digest))
        return fail(e,409,"conflict: after_render render receipt missing exact value proof");
    yyjson_doc *request=out->request?yyjson_read(out->request,strlen(out->request),0):NULL;
    yyjson_val *requested=request?yyjson_obj_get(yyjson_doc_get_root(request),"video_key"):NULL;
    bool matches=requested&&(yyjson_is_null(requested)||yyjson_equals_str(requested,out->video));
    yyjson_doc_free(request);
    if(!matches)return fail(e,409,"conflict: after_render video must match this generation's render receipt");
    int reused=flag(*r,2),remote=flag(*r,3);
    if(reused!=0||remote<0)return fail(e,409,"conflict: after_render video must match this generation's render receipt");
    out->remote=remote==1;
    char recorded[65]={0},bytes[24]={0},raw_id[65];uint64_t wanted=0;
    if(out->remote){
        if(!text(*r,6,raw_id,sizeof(raw_id))||!vr_subtitle_uuid(raw_id,strlen(raw_id),out->execution))return fail(e,409,"conflict: remote render execution missing");
        if(!text(*r,7,raw_id,sizeof(raw_id))||!vr_subtitle_uuid(raw_id,strlen(raw_id),out->asset))return fail(e,409,"conflict: remote render asset receipt missing");
    }else if(!text(*r,4,recorded,sizeof(recorded))||!sha(recorded)||!text(*r,5,bytes,sizeof(bytes))||!number(bytes,&wanted))
        return fail(e,409,"conflict: after_render receipt media digest mismatch");
    /* Scope the key to this exact task/asset and live native object
     * BEFORE opening a path, just like original asset_key. */
    if(!vr_publish_all_task_key_draft(p->task_id,out->video)||
       !query(db,"SELECT EXISTS(SELECT 1 FROM assets a WHERE a.task_id=$1::uuid AND a.kind::text='video_final' AND a.storage_key=$2 "
          "AND (a.storage_key NOT LIKE 'v2/%' OR EXISTS(SELECT 1 FROM storage_objects o WHERE o.storage_key=a.storage_key AND o.state='live')))",2,
          (const char *const[]){p->task_id,out->video},r,e)||flag(*r,0)!=1)
        return fail(e,409,"conflict: after_render rendered asset ownership mismatch");
    if(!file_digest(cfg->storage_root,out->video,cancel,out->video_sha,&out->video_size,e))
        return fail(e,active(cancel)?409:503,"conflict: after_render receipt media digest mismatch");
    if(!out->remote&&(strcmp(recorded,out->video_sha)||wanted!=out->video_size))return fail(e,409,"conflict: after_render receipt media digest mismatch");
    char size_text[24];(void)snprintf(size_text,sizeof(size_text),"%" PRIu64,out->video_size);
    if(out->remote){
        const char *rp[]={out->execution,out->asset,p->task_id,p->workflow_id,out->render_job,out->video,out->video_sha,size_text,gen,out->render_digest};
        if(!query(db,"SELECT EXISTS(SELECT 1 FROM render_executions e JOIN assets a ON a.id=$2::uuid JOIN vr2_jobs j ON j.id=e.job_id "
           "WHERE e.id=$1::uuid AND e.task_id=$3::uuid AND e.workflow_id=$4::uuid AND e.runtime_engine='rust-v2' AND e.state='completed' "
           "AND j.id=$5::uuid AND j.task_id=$3::uuid AND j.workflow_id=$4::uuid AND j.generation=$9::integer AND j.stage='render' AND j.state='succeeded' "
           "AND e.output_json=j.result AND a.task_id=$3::uuid AND a.kind='video_final' AND a.storage_key=$6 AND a.sha256=$7 AND a.size_bytes=$8::bigint "
           "AND j.result->>'storage_key'=$6 AND j.result->'remote_completed'='true'::jsonb "
           "AND encode(sha256(convert_to(j.result::text,'UTF8')),'hex')=$10)",10,rp,r,e))return 500;
        if(flag(*r,0)!=1)return fail(e,409,"conflict: remote render receipt or asset digest mismatch");
    }
    /* Re-read the exact generation result digest after file hash even
     * for a local render; a different full result cannot be substituted. */
    if(!query(db,"SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid AND generation=$4::integer "
       "AND stage='render' AND state='succeeded' AND encode(sha256(convert_to(result::text,'UTF8')),'hex')=$5)",5,
       (const char *const[]){out->render_job,p->workflow_id,p->task_id,gen,out->render_digest},r,e)||flag(*r,0)!=1)
       return fail(e,409,"conflict: after_render render receipt changed during digest");
    const char *op[]={p->task_id,out->video,out->video_sha,size_text,p->workflow_id};
    if(!query(db,"SELECT EXISTS(SELECT 1 FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key "
       "JOIN storage_object_refs r ON r.storage_key=a.storage_key WHERE a.task_id=$1::uuid AND a.kind='video_final' AND a.storage_key=$2 "
       "AND a.sha256=$3 AND a.size_bytes=$4::bigint AND o.state='live' AND o.checksum_sha256=$3 AND o.size_bytes=$4::bigint "
       "AND r.owner_type='workflow' AND r.owner_id=$5::uuid AND r.role='video_final')",5,op,r,e))return 500;
    if(flag(*r,0)!=1)return fail(e,409,"conflict: after_render rendered asset ownership mismatch");
    return 200;
}
static int payload(proof *p,vr_error *e){
    yyjson_doc *d=p->request?yyjson_read(p->request,strlen(p->request),0):NULL;yyjson_mut_doc *m=NULL;char *raw=NULL;int status=500;
    yyjson_val *o=d?yyjson_doc_get_root(d):NULL,*video=yyjson_obj_get(o,"video_key");
    if(!yyjson_is_obj(o)||(!yyjson_is_null(video)&&!yyjson_equals_str(video,p->video))){
        status=fail(e,409,"conflict: after_render video must match this generation's render receipt");goto done;}
    m=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=m?yyjson_val_mut_copy(m,o):NULL;
    if(!root||!yyjson_mut_obj_put(root,yyjson_mut_str(m,"video_key"),yyjson_mut_strcpy(m,p->video)))goto done;
    yyjson_mut_doc_set_root(m,root);size_t n=0;raw=yyjson_mut_write(m,0,&n);
    if(!raw||!n||n>MAX)goto done;
    p->payload=raw;raw=NULL;status=200;
done:free(raw);yyjson_doc_free(d);yyjson_mut_doc_free(m);return status;
}
static int prove(vr_db_pool *db,const vr_config *cfg,const vr_publish_auto_parent *p,
    const atomic_bool *cancel,proof *out,vr_error *e){
    memset(out,0,sizeof(*out));vr_db_result *r=NULL;int status=500;
    if(!active(cancel)){status=fail(e,503,"after_render preparation canceled");goto done;}
    if(!parent_live(db,p,&r,e)){status=fail(e,409,"conflict: automatic publish stage lease lost");goto done;}
    status=configured(db,p,out,&r,e);if(status!=200)goto done;
    status=original_input(db,cfg,p,out,cancel,&r,e);if(status!=200)goto done;
    if(!vr_subtitle_validate_after_render_draft(out->configured,strlen(out->configured),&out->request,e)){status=400;goto done;}
    status=render_receipt(db,cfg,p,out,cancel,&r,e);if(status!=200)goto done;
    status=payload(out,e);if(status!=200)goto done;
    if(!parent_live(db,p,&r,e))status=fail(e,409,"conflict: automatic publish stage lease lost");
done:vr_db_result_free(r);if(status!=200)proof_clear(out);return status;
}
static int recheck(void *opaque,const vr_publish_auto_parent *p,const atomic_bool *cancel,vr_error *e){
    const recheck_context *c=opaque;proof current={0};int status=prove(c->db,c->cfg,p,cancel,&current,e);
    if(status==200){
        const proof *a=c->original,*b=&current;
        if(strcmp(a->configured,b->configured)||strcmp(a->payload,b->payload)||strcmp(a->raw,b->raw)||strcmp(a->raw_sha,b->raw_sha)||
           a->raw_size!=b->raw_size||strcmp(a->video,b->video)||strcmp(a->video_sha,b->video_sha)||a->video_size!=b->video_size||
           strcmp(a->render_job,b->render_job)||strcmp(a->render_digest,b->render_digest)||a->remote!=b->remote||strcmp(a->execution,b->execution)||strcmp(a->asset,b->asset))
            status=fail(e,409,"conflict: after_render original or rendered receipt changed during preparation");
    }
    proof_clear(&current);return status;
}
/* Same transaction as B118 task/flow/publish lease, never pool reads.
 * Source/config/render references are locked before the first batch write. */
static bool locked_row(vr_db_transaction *tx,const char *sql,int n,const char *const params[],vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,params,&r,e)&&vr_db_result_rows(r)==1U;
    vr_db_result_free(r);return ok;
}
static int locked_recheck(void *opaque,vr_db_transaction *tx,const vr_publish_auto_parent *p,const atomic_bool *cancel,vr_error *e){
    const recheck_context *c=opaque;if(!c||!tx||!parent_ok(p)||!active(cancel))return fail(e,501,"explicit automatic locked proof not qualified");
    const proof *a=c->original;char gen[24],raw_size[24],video_size[24];
    snprintf(gen,sizeof(gen),"%" PRId32,p->generation);snprintf(raw_size,sizeof(raw_size),"%" PRIu64,a->raw_size);snprintf(video_size,sizeof(video_size),"%" PRIu64,a->video_size);
    const char *w[]={p->workflow_id,p->task_id,gen,a->configured,a->raw,a->raw_sha};
    if(!locked_row(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer"
      " AND configuration->'after_render_publish'=$4::jsonb AND configuration->'after_render_input'->>'key'=$5"
      " AND configuration->'after_render_input'->>'sha256'=$6 AND state='running' AND current_stage='publish' FOR UPDATE",6,w,e))
        return fail(e,409,"conflict: explicit after_render configuration changed");
    const char *raw[]={p->task_id,a->raw,a->raw_sha,raw_size};
    if(!locked_row(tx,"SELECT a.id FROM assets a WHERE a.id=(SELECT id FROM assets WHERE task_id=$1::uuid AND kind='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1)"
       " AND a.task_id=$1::uuid AND a.kind='video_raw' AND a.storage_key=$2 AND a.sha256=$3 AND a.size_bytes=$4::bigint FOR UPDATE OF a",4,raw,e))
        return fail(e,409,"conflict: explicit after_render original video changed");
    const char *r[]={a->render_job,p->workflow_id,p->task_id,gen,a->render_digest,a->video};
    if(!locked_row(tx,"SELECT id FROM vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid AND generation=$4::integer"
       " AND stage='render' AND state='succeeded' AND encode(sha256(convert_to(result::text,'UTF8')),'hex')=$5"
       " AND result->>'storage_key'=$6 AND COALESCE(result->'reused'='true'::jsonb,false)=false FOR UPDATE",6,r,e))
        return fail(e,409,"conflict: after_render render receipt changed during preparation");
    const char *asset[]={p->task_id,a->video,a->video_sha,video_size,p->workflow_id};
    if(!locked_row(tx,"SELECT a.id FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key JOIN storage_object_refs r ON r.storage_key=a.storage_key"
       " WHERE a.task_id=$1::uuid AND a.kind='video_final' AND a.storage_key=$2 AND a.sha256=$3 AND a.size_bytes=$4::bigint"
       " AND o.state='live' AND o.checksum_sha256=$3 AND o.size_bytes=$4::bigint AND r.owner_type='workflow'"
       " AND r.owner_id=$5::uuid AND r.role='video_final' ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF a,o,r",5,asset,e))
        return fail(e,409,"conflict: after_render rendered asset ownership mismatch");
    if(a->remote){
        const char *rp[]={a->execution,a->asset,p->task_id,p->workflow_id,a->render_job,a->video,a->video_sha,video_size,gen,a->render_digest};
        if(!locked_row(tx,"SELECT e.id FROM render_executions e JOIN assets a ON a.id=$2::uuid JOIN vr2_jobs j ON j.id=e.job_id"
           " WHERE e.id=$1::uuid AND e.task_id=$3::uuid AND e.workflow_id=$4::uuid AND e.runtime_engine='rust-v2' AND e.state='completed'"
           " AND j.id=$5::uuid AND j.task_id=$3::uuid AND j.workflow_id=$4::uuid AND j.generation=$9::integer AND j.stage='render' AND j.state='succeeded'"
           " AND e.output_json=j.result AND a.task_id=$3::uuid AND a.kind='video_final' AND a.storage_key=$6 AND a.sha256=$7 AND a.size_bytes=$8::bigint"
           " AND j.result->>'storage_key'=$6 AND j.result->'remote_completed'='true'::jsonb"
           " AND encode(sha256(convert_to(j.result::text,'UTF8')),'hex')=$10 FOR UPDATE OF e,a,j",10,rp,e))
            return fail(e,409,"conflict: remote render receipt or asset digest mismatch");
    }
    return active(cancel)?200:fail(e,503,"automatic publication canceled");
}
int vr_explicit_after_render_publish_draft(vr_db_pool *db,const vr_config *cfg,const vr_publish_auto_parent *p,
    const vr_publish_all_proof_adapters *ops,const atomic_bool *cancel,vr_after_render_receipt *out,vr_error *e){
    if(!out||out->batch_id[0]||out->ticket[0]||out->already_awaiting||out->commit_uncertain)return fail(e,501,"after_render receipt output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1 || !defined(VR_ENABLE_QUALIFIED_EXPLICIT_AFTER_RENDER_PUBLICATION) || VR_ENABLE_QUALIFIED_EXPLICIT_AFTER_RENDER_PUBLICATION != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_ALL_PREPARATION) || VR_ENABLE_QUALIFIED_PUBLISH_ALL_PREPARATION != 1 || !defined(VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION) || VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION != 1
    (void)db;(void)cfg;(void)p;(void)ops;(void)cancel;
    return fail(e,501,"explicit after_render publication upstream is not enabled");
#endif
    if(!db||!cfg||!cfg->storage_root||!ops||!ops->media_stage||!ops->media_context||!ops->media_locked||!parent_ok(p))return fail(e,409,"conflict: invalid automatic publication parent");
    int authority=vr_publish_media_locked_runtime_verify_draft(ops,db,cfg,p->task_id,cancel,e);if(authority!=200)return authority;
    proof original={0};char *result=NULL;yyjson_doc *receipt=NULL;vr_db_result *r=NULL;
    int status=prove(db,cfg,p,cancel,&original,e);
    if(status!=200)goto done;
    status=ops->media_stage(ops->media_context,p->task_id,VR_PUBLISH_MEDIA_RAW,original.raw,original.raw_sha,original.raw_size,cancel,e);
    if(status!=200)goto done;
    status=ops->media_stage(ops->media_context,p->task_id,VR_PUBLISH_MEDIA_FINAL,original.video,original.video_sha,original.video_size,cancel,e);
    if(status!=200)goto done;
    recheck_context ctx={db,cfg,&original};
    status=vr_publish_all_prepare_auto_locked_draft(db,cfg,p,original.payload,strlen(original.payload),ops,recheck,locked_recheck,&ctx,cancel,&result,e);
    if(status!=200){
        /* B118 commit failure may be uncertain; never blindly retry. */
        if(status==500)out->commit_uncertain=true;goto done;
    }
    receipt=result&&strlen(result)<=MAX?yyjson_read(result,strlen(result),0):NULL;
    yyjson_val *batch_value=receipt?yyjson_obj_get(yyjson_doc_get_root(receipt),"batch_id"):NULL;
    const char *batch=yyjson_get_str(batch_value);
    if(!uuid(batch)||yyjson_get_len(batch_value)!=36U){status=fail(e,409,"conflict: after_render batch receipt missing");out->commit_uncertain=true;goto done;}
    memcpy(out->batch_id,batch,37U);(void)snprintf(out->ticket,sizeof(out->ticket),"native-batch:%s",batch);
    char gen[24];(void)snprintf(gen,sizeof(gen),"%" PRId32,p->generation);
    const char *v[]={p->job_id,p->workflow_id,p->task_id,gen,out->batch_id,out->ticket};
    /* Confirm the already atomic B118 awaiting transition. This is read
     * only: no second scheduler update or duplicate workflow event. */
    if(!query(db,"SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN tasks t ON t.id=j.task_id JOIN publish_batches b ON b.id=$5::uuid "
       "WHERE j.id=$1::uuid AND j.workflow_id=$2::uuid AND j.task_id=$3::uuid AND j.generation=$4::integer AND j.stage='publish' "
       "AND j.state='awaiting' AND j.external_ticket=$6 AND j.lease_token IS NULL AND j.lease_until IS NULL AND t.active_publish_batch_id=b.id "
       "AND b.task_id=$3::uuid AND b.request_json->>'runtime'='rust-mixed-v1' AND b.request_json->'auto_parent'=jsonb_build_object('workflow_id',$2::uuid,'job_id',$1::uuid,'generation',$4::integer) "
       "AND EXISTS(SELECT 1 FROM workflow_events ev WHERE ev.workflow_id=$2::uuid AND ev.job_id=$1::uuid AND ev.kind='job.awaiting' AND ev.details->>'ticket'=$6))",6,v,&r,e)||flag(r,0)!=1){
        status=fail(e,409,"conflict: automatic batch committed but awaiting confirmation unavailable");out->commit_uncertain=true;goto done;}
    out->already_awaiting=true;status=200;
done:proof_clear(&original);free(result);yyjson_doc_free(receipt);vr_db_result_free(r);return status;
}
