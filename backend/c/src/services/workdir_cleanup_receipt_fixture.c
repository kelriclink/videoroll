#include "videoroll/maintenance_cleanup_fixture.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define FRAME_MAX (4U*1024U*1024U)
#define ENTRY_CAP 20000U
static bool path_ok(const char *s,size_t n){
    if(!s||!n||n>265U||memchr(s,0,n))return false;
    const char *slash=memchr(s,'/',n);if(!slash||slash==s||slash==s+n-1)return false;
    size_t k=(size_t)(slash-s),tail=n-k-1U;
    if(!((k==8U&&!memcmp(s,"subtitle",8U))||(k==6U&&!memcmp(s,"render",6U))||(k==7U&&!memcmp(s,"youtube",7U))))return false;
    return !memchr(slash+1,'/',tail)&&!memchr(slash+1,'\\',tail)&&!(tail==1U&&slash[1]=='.')&&
        !(tail==2U&&slash[1]=='.'&&slash[2]=='.');
}
static bool error_path(yyjson_mut_doc *doc,yyjson_mut_val *errors,const char *path,size_t n,const char *reason){
    char msg[384];int written=snprintf(msg,sizeof(msg),"%.*s: %s",(int)n,path,reason);
    return written>0&&(size_t)written<sizeof(msg)&&yyjson_mut_arr_append(errors,yyjson_mut_strcpy(doc,msg));
}
bool vr_cleanup_fixture_workdir_receipt(const char *before,const char *after,vr_cleanup_dir_virtual action,
    void *ctx,const atomic_bool *cancel,char **json,vr_error *e){
    if(!json||*json)return false;
    if(!before||!after||!action||strlen(before)>FRAME_MAX||strlen(after)>FRAME_MAX)
        return false;
    yyjson_doc *a=yyjson_read(before,strlen(before),0),*b=yyjson_read(after,strlen(after),0);
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);bool ok=false;size_t deleted=0;uint64_t bytes=0;
    yyjson_val *entries=a?yyjson_obj_get(yyjson_doc_get_root(a),"entries"):NULL;
    if(!yyjson_is_arr(entries)||yyjson_arr_size(entries)>ENTRY_CAP||!b||!yyjson_is_obj(yyjson_doc_get_root(b))||!out)goto done;
    yyjson_mut_val *root=yyjson_val_mut_copy(out,yyjson_doc_get_root(b)),*paths=yyjson_mut_arr(out),*errors=yyjson_mut_arr(out);
    if(!root||!paths||!errors)goto done;
    size_t i,max;yyjson_val *entry;
    yyjson_arr_foreach(entries,i,max,entry){
        if(cancel&&atomic_load(cancel))goto done;
        if(!yyjson_is_true(yyjson_obj_get(entry,"reclaimable")))continue;
        if(deleted==50U){
            if(!yyjson_mut_arr_append(errors,yyjson_mut_str(out,"cleanup batch limited to 50 directories; retry for remaining paths")))goto done;
            break;
        }
        yyjson_val *node=yyjson_obj_get(entry,"rel_path");
        const char *path=yyjson_is_str(node)?yyjson_get_str(node):"";size_t n=yyjson_is_str(node)?yyjson_get_len(node):0U;
        if(!path_ok(path,n)){
            if(n>265U||memchr(path,0,n)||!error_path(out,errors,path,n,"invalid workdir path"))goto done;
            continue;
        }
        yyjson_val *size_node=yyjson_obj_get(entry,"size_bytes");
        uint64_t size=yyjson_is_uint(size_node)?yyjson_get_uint(size_node):0U;
        vr_cleanup_dir_result result;
        if(!action(path,size,&result,ctx))goto done;
        if(result==VR_CLEANUP_DIR_DELETED){
            ++deleted;bytes=UINT64_MAX-bytes<size?UINT64_MAX:bytes+size;
            if(!yyjson_mut_arr_append(paths,yyjson_mut_strncpy(out,path,n)))goto done;
        }else if(result==VR_CLEANUP_DIR_CHANGED){
            if(!error_path(out,errors,path,n,"changed during cleanup; retained"))goto done;
        }else if(result==VR_CLEANUP_DIR_UNSAFE){
            if(!error_path(out,errors,path,n,"directory replaced or unsafe; retained"))goto done;
        }else if(result==VR_CLEANUP_DIR_ERROR){
            if(!error_path(out,errors,path,n,"synthetic cleanup error"))goto done;
        }else if(result!=VR_CLEANUP_DIR_MISSING)goto done;
    }
    /* Original reply is the after-scan object plus four replacement
     * receipt fields, not counters appended as duplicate object keys. */
    if(!yyjson_mut_obj_put(root,yyjson_mut_str(out,"deleted_dirs"),yyjson_mut_uint(out,deleted))||
       !yyjson_mut_obj_put(root,yyjson_mut_str(out,"deleted_bytes"),yyjson_mut_uint(out,bytes))||
       !yyjson_mut_obj_put(root,yyjson_mut_str(out,"deleted_paths"),paths)||
       !yyjson_mut_obj_put(root,yyjson_mut_str(out,"errors"),errors))goto done;
    yyjson_mut_doc_set_root(out,root);size_t length=0;*json=yyjson_mut_write(out,0,&length);
    ok=*json&&length<=FRAME_MAX;
done:
    if(!ok){free(*json);*json=NULL;vr_error_set(e,VR_ERROR_CONFLICT,"synthetic workdir receipt incomplete");}
    yyjson_doc_free(a);yyjson_doc_free(b);yyjson_mut_doc_free(out);return ok;
}

/* Actual synthetic workdir orchestration uses the already-reviewed
 * original scanner and candidate stamp. No production caller/link. */
#include "videoroll/workdir_maintenance.h"
typedef struct {
    char path[266];uint64_t size;vr_cleanup_dir_result result;
} recorded_dir;
typedef struct {
    vr_db_pool *db;vr_cleanup_fixture_fs *fs;vr_workdir_cleanup_lease *lease;
    const char *root;const atomic_bool *cancel;yyjson_doc *before;
    size_t count,index;bool uncertain;recorded_dir entries[ENTRY_CAP];
} workdir_run;
static yyjson_val *find_path(yyjson_doc *doc,const char *path){
    yyjson_val *entries=yyjson_obj_get(yyjson_doc_get_root(doc),"entries");
    size_t i,n;yyjson_val *v;
    if(!yyjson_is_arr(entries))return NULL;
    yyjson_arr_foreach(entries,i,n,v)
        if(yyjson_equals_str(yyjson_obj_get(v,"rel_path"),path))return v;
    return NULL;
}
static bool matches(yyjson_doc *original,const char *path,const char *current,uint64_t size){
    yyjson_doc *d=yyjson_read(current,strlen(current),0);if(!d)return false;
    yyjson_val *a=find_path(original,path),*b=find_path(d,path);
    yyjson_val *at=yyjson_obj_get(a,"modified_at"),*bt=yyjson_obj_get(b,"modified_at");
    bool ok=a&&b&&yyjson_is_true(yyjson_obj_get(b,"reclaimable"))&&
      yyjson_is_uint(yyjson_obj_get(b,"size_bytes"))&&yyjson_get_uint(yyjson_obj_get(b,"size_bytes"))==size&&
      yyjson_is_str(at)&&yyjson_is_str(bt)&&yyjson_equals(at,bt);
    yyjson_doc_free(d);return ok;
}
static bool actual_dir(const char *path,uint64_t size,vr_cleanup_dir_result *result,void *opaque){
    workdir_run *run=opaque;
    if(run->uncertain||run->count>=ENTRY_CAP||(run->cancel&&atomic_load(run->cancel)))return false;
    vr_workdir_candidate *candidate=NULL;char *initial=NULL;vr_error item;vr_error_clear(&item);
    vr_cleanup_fixture_stage *stage=NULL;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    *result=VR_CLEANUP_DIR_CHANGED;
    if(!vr_cleanup_fixture_db_marker(run->db,run->fs,&item)||!run->lease->held)return false;
    /* Read initial classification and descriptor stamp BEFORE the
     * exclusive producer tx. No pool checkout or lease renewal inside it. */
    if(!vr_workdir_candidate_begin(run->db,run->lease,run->root,path,run->cancel,&candidate,&initial,&item)||
       !matches(run->before,path,initial,size))goto done;
    if(!vr_db_transaction_begin(run->db,&tx,&item)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,&r,&item))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL lock_timeout='250ms'",0,NULL,&r,&item)||
       !vr_cleanup_fixture_producer_fence_draft(run->db,run->fs,tx,VR_CLEANUP_SCOPE_WORKDIR,run->cancel,&item)||
       !vr_cleanup_fixture_fence_lease_draft(run->fs,tx,run->lease->owner,&item)||
       !vr_workdir_candidate_recheck_tx_draft(run->db,run->fs,tx,run->lease,candidate,run->cancel,&item))goto done;
    *result=VR_CLEANUP_DIR_UNSAFE;
    if(!vr_cleanup_fixture_stage_key(run->fs,path,run->cancel,&stage,&item))goto done;
    /* Read-only workdir classification has no business-row change; the
     * committed exclusive snapshot still fences the quarantine transition. */
    if(!vr_cleanup_fixture_fence_lease_draft(run->fs,tx,run->lease->owner,&item)||
       !vr_cleanup_fixture_db_identity_tx_draft(run->fs,run->db,tx,&item)||
       (run->cancel&&atomic_load(run->cancel))||
       !vr_cleanup_fixture_fence_commit_begin_draft(run->fs,tx,&item))goto done;
    bool committed=vr_db_transaction_commit(tx,&item);tx=NULL;
    if(!vr_cleanup_fixture_fence_commit_end_draft(run->fs,committed,&item)||!committed){
        run->uncertain=true;*result=VR_CLEANUP_DIR_ERROR;goto done;
    }
    uint64_t actual=0;
    if(!vr_cleanup_fixture_finalize(&stage,&actual,&item)){
        run->uncertain=true;*result=VR_CLEANUP_DIR_ERROR;goto done;
    }
    *result=VR_CLEANUP_DIR_DELETED;
done:
    vr_db_result_free(r);
    if(tx){
        if(stage&&!vr_cleanup_fixture_restore(&stage,&item)){run->uncertain=true;*result=VR_CLEANUP_DIR_ERROR;}
        vr_cleanup_fixture_fence_rollback_draft(run->fs,tx);vr_db_transaction_rollback(tx);
    }
    if(stage){run->uncertain=true;vr_cleanup_fixture_scope_hold_draft(run->fs);vr_cleanup_fixture_stage_hold(&stage);}
    vr_workdir_candidate_free(candidate);free(initial);
    if(!vr_cleanup_fixture_scope_verify_draft(run->fs,run->db,VR_CLEANUP_SCOPE_WORKDIR,&item))run->uncertain=true;
    if(run->uncertain||!run->lease->held||(run->cancel&&atomic_load(run->cancel)))return false;
    recorded_dir *rptr=&run->entries[run->count++];size_t len=strlen(path);
    if(len>=sizeof(rptr->path))return false;
    memcpy(rptr->path,path,len+1U);rptr->size=size;rptr->result=*result;return true;
}
static bool replay_dir(const char *path,uint64_t size,vr_cleanup_dir_result *result,void *opaque){
    workdir_run *run=opaque;if(run->index>=run->count)return false;
    recorded_dir *r=&run->entries[run->index++];
    if(strcmp(path,r->path)||size!=r->size)return false;*result=r->result;return true;
}
bool vr_cleanup_fixture_execute_workdir(vr_db_pool *db,vr_cleanup_fixture_fs *fs,const atomic_bool *cancel,char **receipt,vr_error *e){
    if(!receipt||*receipt)return false;
    const char *root=vr_cleanup_fixture_fs_marker(fs);
    const char *configured=getenv("VIDEOROLL_V2_WORK_DIR");if(!configured)configured=getenv("WORK_DIR");
    if(!root||!configured||strcmp(root,configured)||!vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_WORKDIR,e)||!vr_cleanup_fixture_db_marker(db,fs,e))
        return false;
    vr_workdir_cleanup_lease lease={0};const char *detail=NULL;
    bool acquire_uncertain=false;int acquired=vr_workdir_cleanup_acquire_owned_draft(db,fs,&lease,&detail,&acquire_uncertain,e);
    if(acquired!=200){if(acquire_uncertain)vr_cleanup_fixture_scope_hold_lease_draft(fs,lease.owner);return false;}
    char *before=NULL,*after=NULL,*scratch=NULL;bool ok=false;
    workdir_run *run=calloc(1,sizeof(*run));
    if(!run)goto done;
    run->db=db;run->fs=fs;run->lease=&lease;run->root=root;run->cancel=cancel;
    if(!vr_workdir_maintenance_json(db,cancel,&before,e)||strlen(before)>FRAME_MAX||
       !(run->before=yyjson_read(before,strlen(before),0))||
       !vr_cleanup_fixture_workdir_receipt(before,before,actual_dir,run,cancel,&scratch,e)||
       !vr_workdir_cleanup_renew(db,&lease,e)||
       !vr_workdir_maintenance_json(db,cancel,&after,e)||
       !vr_cleanup_fixture_workdir_receipt(before,after,replay_dir,run,cancel,receipt,e)||
       run->index!=run->count)goto done;
    ok=true;
done:;
    bool held=run&&run->uncertain;
    if(run){yyjson_doc_free(run->before);free(run);}
    free(before);free(after);free(scratch);
    vr_error release;vr_error_clear(&release);
    /* An unresolved quarantine/commit cannot release the ownership
     * lease; supervisor must reconcile the durable journal before resume. */
    if(held){vr_cleanup_fixture_scope_hold_lease_draft(fs,lease.owner);ok=false;}
    else if(!vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_WORKDIR,&release)){
        vr_cleanup_fixture_scope_hold_lease_draft(fs,lease.owner);ok=false;
    }else if(!vr_workdir_cleanup_release_owned_draft(db,fs,&lease,&release)){vr_cleanup_fixture_scope_hold_lease_draft(fs,lease.owner);if(ok)*e=release;ok=false;}
    if(!ok){free(*receipt);*receipt=NULL;}
    return ok;
}
