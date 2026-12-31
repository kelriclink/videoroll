#define _POSIX_C_SOURCE 200809L
#include "videoroll/bilibili_native_queue.h"
#include "videoroll/bilibili_wire_draft.h"
#include "videoroll/bili_p2_edit_core.h"
#include "videoroll/storage.h"
#include "bili_worker_credential_sink.h"
#include "bili_p2_native_private.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>

typedef struct {
    vr_db_pool *db;
    const vr_config *cfg;
    const atomic_bool *cancel;
    char marker[37],sha[65],bvid[33],binding[65];
    uint64_t size;
    char *payload;
    const vr_bili_p2_claim_view *claim;
    const struct stat *file;
    time_t next_hash_renewal;
} actor;

bool vr_bili_p2_current_actor(void *ctx,const char *marker,vr_error *e){
    (void)e;
    actor *a=ctx;
    return a&&a->cfg->native_bilibili_allowed&&!strcmp(a->marker,marker)&&(!a->cancel||!atomic_load(a->cancel));
}

/* Use the admission proof again, and bind the live object and claim clock
 * throughout upload. No pool checkout survives a credential or HTTP call. */
typedef enum { SOURCE_CAPTURE, SOURCE_CHECK, SOURCE_RENEW } source_action;
static bool source(actor *a,const vr_bili_p2_claim_view *v,source_action action,vr_error *e){
    static const char sql[]=
        "SELECT j.result_json->>'bvid',o.checksum_sha256,o.size_bytes::text,j.result_json#>>'{publication_binding,credential_sha256}'"
        " FROM operation_inbox j JOIN storage_object_refs f ON f.owner_id=j.id AND f.owner_type='native_bilibili_p2'"
        " AND f.role='p2_video' AND f.storage_key=j.p2_output_video_key JOIN storage_objects o ON o.storage_key=f.storage_key"
        " JOIN assets m ON m.task_id=j.task_id AND m.storage_key=o.storage_key AND m.kind='video_dubbed'"
        " WHERE j.id=$1::uuid AND j.task_id=$2::uuid AND j.p2_dubbing_job_id=$3::uuid AND o.storage_key=$4"
        " AND j.p2_state=$5 AND j.p2_claimed_at::text=$6 AND j.updated_at::text=$7 AND j.p2_title=$8"
        " AND j.p2_claimed_at>clock_timestamp()-interval '30 minutes' AND j.p2_aid::text=j.result_json->>'aid'"
        " AND j.status='succeeded' AND j.result_json @> '{\"confirmed\":true,\"native_bilibili\":true,\"parts\":1}'::jsonb"
        " AND o.state='live' AND o.size_bytes>0 AND o.checksum_sha256 ~ '^[0-9a-f]{64}$'"
        " AND (m.size_bytes IS NULL OR m.size_bytes=o.size_bytes) AND (coalesce(m.sha256,'')='' OR lower(m.sha256)=o.checksum_sha256)"
        " AND NOT EXISTS(SELECT 1 FROM app_settings WHERE (key='workflow.global_pause' AND value_json->'paused'='true'::jsonb)"
        " OR (key='publish.platforms' AND value_json->'bilibili'='false'::jsonb)) LIMIT 1";
    const char *args[]={v->publish,v->task,v->dubbing,v->key,v->state,v->claimed_at,v->updated_at,v->title};
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(v->historical||!vr_db_transaction_begin(a->db,&tx,e)||!vr_bili_p2_current_dubbing(tx,v,e)||
       !vr_db_transaction_query(tx,sql,8,args,&r,e)||vr_db_result_rows(r)!=1)goto done;
    const char *bv=vr_db_result_value(r,0,0,NULL),*sha=vr_db_result_value(r,0,1,NULL),
        *size=vr_db_result_value(r,0,2,NULL),*binding=vr_db_result_value(r,0,3,NULL);
    if(!bv||strlen(bv)>32||!sha||!size||!binding||strlen(binding)!=64)goto done;
    if(action==SOURCE_CAPTURE){
        strcpy(a->bvid,bv);strcpy(a->sha,sha);strcpy(a->binding,binding);a->size=strtoull(size,NULL,10);
    }
    ok=!strcmp(a->bvid,bv)&&!strcmp(a->sha,sha)&&!strcmp(a->binding,binding)&&a->size==strtoull(size,NULL,10);
    if(ok&&action==SOURCE_RENEW)ok=vr_bili_p2_renew_upload(v->upload_owner,&tx,a->cancel,e);
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool prepare(void *ctx,const vr_bili_p2_claim_view *v,vr_bili_p2_source_proof *p,vr_error *e){
    actor *a=ctx;
    if(!source(a,v,SOURCE_CAPTURE,e))return false;
    p->aid=v->aid;strcpy(p->bvid,a->bvid);return true;
}
static bool current(void *ctx,const vr_bili_p2_claim_view *v,const vr_bili_p2_source_proof *p,vr_error *e){
    return p->aid==v->aid&&source(ctx,v,SOURCE_CHECK,e);
}
typedef struct {char *cookie,*csrf;size_t n,m;const char *binding;} sink;
static bool consume(void *ctx,const char *cookie,size_t n,const char *csrf,size_t m,const char binding[65],vr_error *e){
    (void)e;sink *s=ctx;
    if(n>=s->n||m>=s->m||strcmp(binding,s->binding))return false;
    memcpy(s->cookie,cookie,n);s->cookie[n]=0;memcpy(s->csrf,csrf,m);s->csrf[m]=0;return true;
}
static bool credential(void *ctx,char *cookie,size_t n,char *csrf,size_t m,const atomic_bool *cancel,vr_error *e){
    actor *a=ctx;sink s={cookie,csrf,n,m,a->binding};
    return (!cancel||!atomic_load(cancel))&&vr_bili_followup_credential(a->db,a->cfg,a->claim->publish,a->claim->claimed_at,false,consume,&s,e)==200;
}
static bool authorize(void *ctx,vr_bili_wire_stage stage,const struct stat *file,const char *doc,size_t n,const atomic_bool *cancel,vr_error *e){
    actor *a=ctx;const vr_bili_p2_claim_view *v=a->claim;
    if(cancel&&atomic_load(cancel))return false;
    if(stage==VR_BILI_WIRE_EDIT){
        if(strcmp(v->state,"submitting")||!a->payload||doc!=a->payload||strlen(doc)!=n)return false;
    }else if(stage!=VR_BILI_WIRE_OWNER&&(stage>VR_BILI_WIRE_COMPLETE||!file||file!=a->file||strcmp(v->state,"uploading")))return false;
    return source(a,v,SOURCE_CHECK,e);
}
static bool progress(void *ctx,uint64_t completed,bool active,const atomic_bool *cancel,vr_error *e){
    actor *a=ctx;
    /* Wire progress runs on the owner thread after joining the part workers.
     * Never change the borrowed clocks from a concurrent authorize call. */
    return active&&completed<=a->size&&(!cancel||!atomic_load(cancel))&&source(a,a->claim,SOURCE_RENEW,e);
}
static bool hash_progress(void *ctx,vr_error *e){
    actor *a=ctx;
    struct timespec now;
    if((a->cancel&&atomic_load(a->cancel))||clock_gettime(CLOCK_MONOTONIC,&now))return false;
    if(now.tv_sec<a->next_hash_renewal)return true;
    if(!progress(a,0,true,a->cancel,e))return false;
    a->next_hash_renewal=now.tv_sec+60;
    return true;
}
static vr_bili_wire_operator wire(actor *a,const vr_bili_p2_claim_view *v){
    a->claim=v;return (vr_bili_wire_operator){authorize,credential,progress,a};
}
static vr_p2_edit_text text(const char *s){return (vr_p2_edit_text){s,strlen(s)};}
static bool owner(void *ctx,const vr_bili_p2_claim_view *v,vr_bili_p2_owner_stage stage,vr_bili_p2_owner_observation *out,vr_error *e){
    actor *a=ctx;vr_bili_wire_operator op=wire(a,v);char *raw=NULL;bool ok=false;yyjson_doc *d=NULL;
    if(vr_bili_wire_owner_draft(&op,v->aid,a->cancel,&raw,e)!=VR_BILI_WIRE_OK||!raw)goto done;
    d=yyjson_read(raw,strlen(raw),0);if(!d)goto done;
    yyjson_val *root=yyjson_doc_get_root(d),*archive=yyjson_obj_get(root,"archive"),*videos=yyjson_obj_get(root,"videos");
    if(!yyjson_equals_str(yyjson_obj_get(archive,"bvid"),a->bvid)||yyjson_arr_size(videos)>2)goto done;
    out->aid=v->aid;strcpy(out->bvid,a->bvid);out->pages=(unsigned)yyjson_arr_size(videos);
    out->p1_cid=yyjson_get_sint(yyjson_obj_get(yyjson_arr_get(videos,0),"cid"));
    out->p2_cid=yyjson_get_sint(yyjson_obj_get(yyjson_arr_get(videos,1),"cid"));
    if(stage==VR_BILI_P2_OWNER_BEFORE_EDIT&&out->pages==1){
        const char *detail=NULL;
        if(!v->filename||vr_bili_p2_edit_without_csrf(text(raw),v->aid,text(v->filename),v->cid,text(v->title),&a->payload,&detail)!=200)goto done;
    }
    ok=true;
done:
    yyjson_doc_free(d);free(raw);return ok;
}
static bool upload(void *ctx,const vr_bili_p2_claim_view *v,vr_bili_p2_upload_observation *out,vr_error *e){
    actor *a=ctx;vr_bili_wire_operator op=wire(a,v);vr_bili_wire_upload u={0};
    uint64_t size=0,hashed=0;char sha[65];struct stat st;const char *leaf=strrchr(v->key,'/');
    int fd=vr_storage_open_file(a->cfg->storage_root,v->key,&size,e);
    out->result=VR_BILI_P2_WIRE_NO_EFFECT;
    if(fd<0)return true;
    if(leaf&&size==a->size&&!fstat(fd,&st)&&vr_storage_fd_sha256_controlled(fd,sha,&hashed,hash_progress,a,e)&&hashed==size&&!strcmp(sha,a->sha)){
        a->file=&st;
        vr_bili_wire_outcome result=vr_bili_wire_upload_draft(&op,fd,&st,leaf+1,4,a->cancel,&u,e);
        a->file=NULL;
        if(result==VR_BILI_WIRE_OK){out->cid=u.cid;strcpy(out->filename,u.filename);out->result=VR_BILI_P2_WIRE_OK;}
        else if(result!=VR_BILI_WIRE_HELD)out->result=VR_BILI_P2_WIRE_UNCERTAIN;
    }
    close(fd);return true;
}
static bool edit(void *ctx,const vr_bili_p2_claim_view *v,vr_bili_p2_edit_observation *out,vr_error *e){
    actor *a=ctx;vr_bili_wire_operator op=wire(a,v);
    out->result=a->payload&&vr_bili_wire_edit_draft(&op,v->aid,a->payload,strlen(a->payload),a->cancel,e)==VR_BILI_WIRE_OK?
        VR_BILI_P2_WIRE_OK:VR_BILI_P2_WIRE_UNCERTAIN;
    return true;
}
bool vr_bili_p2_native_tick(vr_db_pool *db,const vr_config *cfg,const atomic_bool *cancel,bool *worked,vr_error *e){
    if(!db||!cfg||!cfg->native_bilibili_allowed||!worked)return false;
    *worked=false;if(cancel&&atomic_load(cancel))return true;
    actor a={.db=db,.cfg=cfg,.cancel=cancel};vr_db_result *r=NULL;
    /* A lost upload or edit may already have taken effect. Quarantine only
     * direct native claims, retaining any uploaded CID and media pin. */
    if(!vr_db_query_params(db,"WITH expired AS (UPDATE operation_inbox j SET p2_state='unknown',updated_at=now(),"
        " p2_last_error='P2 worker stopped; verify author-side CID before resolving'"
        " FROM vr2_workflows w WHERE w.id=j.workflow_id AND w.configuration ? 'bilibili_direct_v1'"
        " AND j.runtime_engine='rust-v2' AND j.stage='publish' AND j.p2_state IN ('uploading','submitting')"
        " AND j.result_json @> '{\"native_bilibili\":true,\"confirmed\":true,\"parts\":1}'::jsonb"
        " AND j.p2_claimed_at<now()-interval '30 minutes') SELECT gen_random_uuid()::text",0,NULL,&r,e))return false;
    const char *marker=vr_db_result_value(r,0,0,NULL);
    if(!marker||strlen(marker)!=36){vr_db_result_free(r);return false;}
    strcpy(a.marker,marker);vr_db_result_free(r);
    vr_bili_p2_worker_operator op={.current_actor=vr_bili_p2_current_actor,.prepare=prepare,.current_source=current,
        .observe_owner=owner,.observe_upload=upload,.observe_edit=edit,.context=&a};
    vr_bili_p2_pending *pending=NULL;vr_bili_p2_worker_result result;unsigned wait=0;
    do{
        result=vr_bili_p2_historical_step(db,a.marker,&op,cancel,&pending,&wait,e);
        if(result==VR_P2_WORKER_WAIT){
            struct timespec delay={wait/1000U,(long)(wait%1000U)*1000000L};
            nanosleep(&delay,NULL);
        }
    }while(result==VR_P2_WORKER_WAIT);
    free(a.payload);
    *worked=result!=VR_P2_WORKER_EMPTY&&result!=VR_P2_WORKER_HELD;
    if(result==VR_P2_WORKER_UNKNOWN_RETAINED)vr_error_set(e,VR_ERROR_CONFLICT,"P2 claim retained; verify before retry");
    return result==VR_P2_WORKER_EMPTY||result==VR_P2_WORKER_SETTLED||result==VR_P2_WORKER_SETTLED_RETAINED;
}
