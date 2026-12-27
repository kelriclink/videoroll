#define _POSIX_C_SOURCE 200809L
#include "videoroll/model_snapshot_staging.h"
#include "model_snapshot_domain_private.h"
#include <stdlib.h>
#include <string.h>
/* No private registered exclusive operator authority exists in this
 * source draft. Public booleans/callbacks cannot authorize actual work. */
static bool staging_authority(void){return false;}
#if defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) && VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING == 1
#include "videoroll/embedding_manifest_fixture.h" /* B109 explicit dependency */
#include <time.h>
#define BUF_CAP (1024U*1024U)
#define MANIFEST_CAP (2U*1024U*1024U)
#define SNAPSHOT_CAP UINT64_C(549755813888)
static int64_t monotonic_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool active(int64_t deadline,const atomic_bool *cancel){
    int64_t now=monotonic_ms();
    return now>=0&&now<deadline&&(!cancel||!atomic_load(cancel));
}
static bool enabled(void){
    const char *v=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    return v&&(!strcmp(v,"1")||!strcmp(v,"true"));
}
static bool qualified(const vr_snapshot_staging_ops *o){
    return o&&o->lock&&o->probe&&o->manifest&&o->stage&&o->blob_open&&o->file_create&&
        o->blob_read&&o->file_write&&o->file_sync_close&&o->blob_close&&o->backup_move&&
        o->promote&&o->restore&&o->backup_remove&&o->stage_remove&&o->inspect_promoted&&
        o->abort_handles&&o->unlock;
}
static void error(vr_snapshot_staging_result *r,unsigned status,const char *detail){
    r->status=status;r->detail=detail;
}
static void manifest_error(vr_snapshot_staging_result *r,const char *err){
    if(!strcmp(err,"path_invalid"))error(r,400,"invalid Hugging Face repository or file path");
    else if(!strcmp(err,"snapshot_limit"))error(r,413,"model snapshot exceeds 512 GiB");
    else if(!strcmp(err,"size_overflow"))error(r,413,"model snapshot size overflow");
    else if(!strcmp(err,"manifest_too_many"))error(r,413,"Hugging Face model has too many files");
    else if(!strcmp(err,"manifest_invalid")||!strcmp(err,"upstream_failed"))error(r,502,"upstream temporarily unavailable");
    else if(!strcmp(err,"virtual_collision")||!strcmp(err,"file_io")||!strcmp(err,"internal"))
        error(r,500,"internal server error");
    else error(r,503,"snapshot outside qualified source envelope");
}
/* Each callback must be an atomic confirmed operation. Unknown enum values
 * are treated as uncertainty. Never recover based on a guessed token. */
static bool done(vr_snapshot_op value,bool *uncertain){
    if(value==VR_SNAPSHOT_OP_DONE)return true;
    if(value!=VR_SNAPSHOT_OP_NO_EFFECT)*uncertain=true;
    return false;
}
#endif
static bool stage_execute(const vr_whisper_snapshot_plan *plan,
    bool owner,bool writer_lock,const vr_snapshot_staging_ops *ops,int64_t deadline,
    const atomic_bool *cancel,vr_snapshot_staging_result *r,bool domain_authorized){
    if(!r||r->retained_tx||r->ownership_uncertain||r->promoted)return false;
    *r=(vr_snapshot_staging_result){.status=503,.detail="snapshot staging not qualified"};
    if(!domain_authorized&&!staging_authority())return false;
#if !defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) || VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING != 1
    (void)plan;(void)owner;(void)writer_lock;(void)ops;(void)deadline;(void)cancel;return false;
#else
    if(!owner||!writer_lock||!enabled()||!qualified(ops)||!active(deadline,cancel)||!plan)return false;
    const vr_snapshot_request_result *tuple=vr_whisper_snapshot_tuple(plan);
    const char *manifest_url=vr_whisper_snapshot_manifest_url(plan);
    if(!tuple||!tuple->ready||!manifest_url)return false;
    if(vr_snapshot_plan_is_embedding(plan)){
#if !defined(VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT) || VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT != 1
        return false;
#else
        if(!vr_snapshot_plan_embedding_root(plan))return false;
#endif
    }
    void *ctx=ops->context,*tx=NULL;
    bool uncertain=false,prior=false,stage=false,backup=false,blob=false,file=false;
    char *raw=NULL,*url=NULL,*ledger=NULL;size_t len=0;
    unsigned char *buf=NULL;uint64_t total=0,size=0,streamed=0;
    vr_embedding_manifest_plan *manifest=NULL;
    const char *err=NULL;
    vr_snapshot_op ret=ops->lock(ctx,plan,deadline,cancel,&tx);
    if(ret!=VR_SNAPSHOT_OP_DONE||!tx){
        if(ret!=VR_SNAPSHOT_OP_NO_EFFECT||tx)uncertain=true;
        goto finish;
    }
    if(!active(deadline,cancel)||!done(ops->probe(ctx,tx,&prior),&uncertain))goto finish;
    if(prior&&!tuple->force){error(r,503,"model already exists; set force=true to overwrite");goto finish;}
    if(!active(deadline,cancel))goto finish;
    if(!done(ops->manifest(ctx,tx,manifest_url,deadline,cancel,&raw,&len),&uncertain)){
        error(r,502,"upstream temporarily unavailable");goto finish;
    }
    if(!raw||len>MANIFEST_CAP){error(r,503,"snapshot manifest outside qualified bound");goto finish;}
    err=vr_embedding_manifest_begin(raw,len,cancel,&manifest);
    if(err){manifest_error(r,err);goto finish;}
    free(raw);raw=NULL;
    if(!active(deadline,cancel))goto finish;
    if(!done(ops->stage(ctx,tx),&uncertain)){error(r,500,"stage creation unconfirmed");goto finish;}
    stage=true;
    buf=malloc(BUF_CAP);if(!buf){error(r,500,"internal server error");goto finish;}
    while(!vr_embedding_manifest_done(manifest)){
        vr_embedding_manifest_file entry={0};
        if(!active(deadline,cancel))goto finish;
        err=vr_embedding_manifest_next(manifest,&entry);
        if(err){manifest_error(r,err);goto finish;}
        if(!vr_whisper_snapshot_blob_url(plan,entry.path,entry.path_len,&url))goto finish;
        if(!active(deadline,cancel))goto finish;
        if(!done(ops->blob_open(ctx,tx,url,entry.path,entry.path_len,SNAPSHOT_CAP-streamed,deadline,cancel),&uncertain)){
            error(r,502,"upstream temporarily unavailable");goto finish;
        }
        blob=true;free(url);url=NULL;
        if(!active(deadline,cancel))goto finish;
        if(!done(ops->file_create(ctx,tx,entry.path,entry.path_len),&uncertain)){
            error(r,500,"stage file creation unconfirmed");goto finish;
        }
        file=true;
        err=vr_embedding_manifest_response(manifest,entry.index,true,true);
        if(err){manifest_error(r,err);goto finish;}
        for(;;){
            if(!active(deadline,cancel))goto finish;
            size_t n=0;bool eof=false;
            if(!done(ops->blob_read(ctx,tx,buf,BUF_CAP,&n,&eof,deadline,cancel),&uncertain)){
                error(r,502,"upstream temporarily unavailable");goto finish;
            }
            if(n>BUF_CAP||(!n&&!eof)||(n&&eof)){
                uncertain=true;goto finish;
            }
            if(eof)break;
            if((uint64_t)n>SNAPSHOT_CAP-streamed){error(r,413,"model snapshot exceeds 512 GiB");goto finish;}
            err=vr_embedding_manifest_chunk(manifest,entry.index,(uint64_t)n);
            if(err){manifest_error(r,err);goto finish;}
            if(!active(deadline,cancel))goto finish;
            if(!done(ops->file_write(ctx,tx,buf,n),&uncertain)){
                error(r,500,"stage file write unconfirmed");goto finish;
            }
            streamed+=(uint64_t)n;
        }
        if(!active(deadline,cancel))goto finish;
        if(!done(ops->file_sync_close(ctx,tx),&uncertain)){
            error(r,500,"stage file sync unconfirmed");goto finish;
        }
        file=false;
        if(!done(ops->blob_close(ctx,tx),&uncertain)){
            error(r,502,"upstream close unconfirmed");goto finish;
        }
        blob=false;
        err=vr_embedding_manifest_sync(manifest,entry.index,true);
        if(err){manifest_error(r,err);goto finish;}
    }
    err=vr_embedding_manifest_take(manifest,&total,&ledger);
    if(err){manifest_error(r,err);goto finish;}
    if(total!=streamed){error(r,500,"snapshot stream ledger mismatch");goto finish;}
    if(!active(deadline,cancel))goto finish;
    /* For a prior destination, first own a backup token. If promotion
     * provably did not move stage then restore exactly that old token. */
    if(prior){
        if(!done(ops->backup_move(ctx,tx),&uncertain)){error(r,500,"backup move unconfirmed");goto finish;}
        backup=true;
    }
    if(!active(deadline,cancel))goto finish;
    if(!done(ops->promote(ctx,tx),&uncertain)){error(r,500,"stage promotion unconfirmed");goto finish;}
    stage=false;r->promoted=true;
    /* After confirmed promotion never roll back a new destination on a
     * cleanup/inspection/cancellation failure. Keep any uncertain ownership. */
    if(backup){
        if(!done(ops->backup_remove(ctx,tx),&uncertain)){
            uncertain=true;error(r,500,"old backup cleanup unconfirmed");goto finish;
        }
        backup=false;
    }
    if(!active(deadline,cancel))goto finish;
    if(!done(ops->inspect_promoted(ctx,tx,&size),&uncertain)||size!=total){
        error(r,500,"model size inspection failed");goto finish;
    }
    if(!active(deadline,cancel))goto finish;
    error(r,200,NULL);r->size=size;
finish:
    free(raw);free(url);free(ledger);free(buf);vr_embedding_manifest_free(manifest);
    if(tx&&!uncertain){
        if((blob||file)&&!ops->abort_handles(ctx,tx))uncertain=true;
        if(!uncertain&&backup&&!r->promoted){
            if(ops->restore(ctx,tx)==VR_SNAPSHOT_OP_DONE)backup=false;
            else uncertain=true;
        }
        if(!uncertain&&stage){
            if(ops->stage_remove(ctx,tx)==VR_SNAPSHOT_OP_DONE)stage=false;
            else uncertain=true;
        }
        if(!uncertain&&!ops->unlock(ctx,tx))uncertain=true;
        else if(!uncertain)tx=NULL;
    }
    if(uncertain){r->ownership_uncertain=true;r->retained_tx=tx;r->size=0;
        error(r,503,"snapshot ownership retained; operator recovery required");}
    return r->status==200&&!uncertain;
#endif
}


bool vr_whisper_snapshot_stage_execute(const vr_whisper_snapshot_plan *plan,
    bool owner,bool writer_lock,const vr_snapshot_staging_ops *ops,int64_t deadline,
    const atomic_bool *cancel,vr_snapshot_staging_result *r){
    return stage_execute(plan,owner,writer_lock,ops,deadline,cancel,r,false);
}
bool vr_whisper_snapshot_stage_execute_domain(vr_snapshot_domain_run *run,
    const vr_whisper_snapshot_plan *plan,const vr_snapshot_staging_ops *ops,
    int64_t deadline,const atomic_bool *cancel,vr_snapshot_staging_result *r){
#if defined(VR_WITH_MANAGED_MODEL_DOMAIN) && VR_WITH_MANAGED_MODEL_DOMAIN == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) && VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING == 1
    bool authority=vr_snapshot_domain_run_verify(run,plan,ops,deadline,cancel);
    return stage_execute(plan,authority,authority,ops,deadline,cancel,r,authority);
#else
    (void)run;(void)plan;(void)ops;(void)deadline;(void)cancel;
    if(r&&!r->retained_tx&&!r->ownership_uncertain&&!r->promoted)
        *r=(vr_snapshot_staging_result){.status=503,.detail="domain snapshot staging not qualified"};
    return false;
#endif
}
