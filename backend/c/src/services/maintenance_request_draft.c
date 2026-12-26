#define _POSIX_C_SOURCE 200809L
#include "videoroll/maintenance_request_draft.h"
#include "videoroll/json.h"
#include "videoroll/workdir_maintenance.h"
#include <time.h>
#include <stdlib.h>
#include <string.h>
#define PROGRESS_LIMIT (2U*1024U*1024U)
#define SCAN_LIMIT 20000U
#define MATCH_LIMIT 32U
static bool exact(const char *v,size_t n,const char *expect){return v&&n==strlen(expect)&&!memcmp(v,expect,n);}
vr_maintenance_route vr_maintenance_request_route_draft(const char *m,size_t mn,const char *p,size_t pn){
    bool get=exact(m,mn,"GET"),post=exact(m,mn,"POST");
    if(exact(p,pn,"/maintenance/storage/cleanup-terminal"))
        return get?VR_MAINTENANCE_TERMINAL_PROGRESS:post?VR_MAINTENANCE_TERMINAL_POST:VR_MAINTENANCE_NO_ROUTE;
    if(exact(p,pn,"/maintenance/workdir")&&get)return VR_MAINTENANCE_WORKDIR_GET;
    if(exact(p,pn,"/maintenance/workdir/cleanup")&&post)return VR_MAINTENANCE_WORKDIR_POST;
    return VR_MAINTENANCE_NO_ROUTE;
}
static bool hold(vr_error *e,const char *why){vr_error_set(e,VR_ERROR_CONFLICT,why);return false;}
bool vr_terminal_outer_more_draft(const vr_terminal_outer_summary *s){
    return s&&s->scanned_tasks<SCAN_LIMIT&&s->matched_tasks<MATCH_LIMIT;
}
bool vr_terminal_outer_scanned_draft(vr_terminal_outer_summary *s,bool *progress_due){
    if(!progress_due||!vr_terminal_outer_more_draft(s))return false;
    ++s->scanned_tasks;*progress_due=s->scanned_tasks%32U==0U;return true;
}
static bool plus(uint64_t *v,uint64_t n){if(*v>UINT64_MAX-n)return false;*v+=n;return true;}
bool vr_terminal_outer_accept_draft(vr_terminal_outer_summary *s,const vr_cleanup_fixture_receipt *r,vr_error *e){
    if(!s||!r||r->commit_uncertain||r->rollback_incomplete||r->finalize_incomplete)
        return hold(e,"terminal cleanup outcome uncertain; no final receipt");
    if(!r->committed){
        if(r->deleted_objects||r->deleted_assets||r->deleted_subtitles||r->native_objects||r->deleted_bytes)
            return hold(e,"terminal cleanup uncommitted receipt invalid");
        return true; /* no matched-task promotion */
    }
    if(!r->deleted_objects||r->native_objects>r->deleted_objects||
       r->deleted_assets>r->matched_assets||r->deleted_subtitles>r->matched_subtitles||
       s->matched_tasks>=MATCH_LIMIT||s->matched_tasks>=s->scanned_tasks)
        return hold(e,"terminal cleanup committed receipt incomplete");
    vr_terminal_outer_summary next=*s;
    if(!plus(&next.matched_tasks,1U)||!plus(&next.matched_assets,r->matched_assets)||
       !plus(&next.matched_subtitles,r->matched_subtitles)||!plus(&next.deleted_assets,r->deleted_assets)||
       !plus(&next.deleted_subtitles,r->deleted_subtitles)||!plus(&next.deleted_objects,r->deleted_objects)||
       !plus(&next.native_deleted_objects,r->native_objects))return hold(e,"terminal cleanup count overflow");
    next.deleted_bytes=next.deleted_bytes>UINT64_MAX-r->deleted_bytes?UINT64_MAX:next.deleted_bytes+r->deleted_bytes;
    /* B179 does not admit pending failures as committed removals. No
     * inferred pending records, no false count from retained objects. */
    *s=next;return true;
}
static bool clone_empty(vr_json_document **d,vr_error *e){
    vr_json_document *src=NULL;
    bool ok=vr_json_parse("{}",2U,2U,&src,e)&&vr_json_clone_object_last(src,vr_json_root_value(src),d,e);
    vr_json_document_free(src);return ok;
}
static bool output(vr_json_document *d,char **out,vr_error *e){
    size_t n=0;char *text=NULL;
    if(!vr_json_write(d,&text,&n,e)||!text||n>PROGRESS_LIMIT){free(text);return false;}
    *out=text;return true;
}
bool vr_terminal_progress_patch_draft(const vr_terminal_outer_summary *s,vr_maintenance_phase p,
    const char *owner,char **out,vr_error *e){
    if(!s||!out||*out||p<VR_MAINTENANCE_SHARED||p>VR_MAINTENANCE_FAILED)return false;
    const char *const phases[]={"shared","youdub","done","failed"};
    if(owner&&(p!=VR_MAINTENANCE_SHARED||strncmp(owner,"c-fixture:",10U)||strlen(owner)>=96U||
       s->scanned_tasks||s->matched_tasks||s->deleted_objects||s->deleted_bytes))return false;
    vr_json_document *d=NULL;bool ok=clone_empty(&d,e)&&
       vr_json_object_set_string(d,"phase",phases[p],strlen(phases[p]),e);
    if(ok&&p==VR_MAINTENANCE_SHARED)ok=vr_json_object_set_u64(d,"scanned_tasks",s->scanned_tasks,e);
    if(ok&&(p==VR_MAINTENANCE_SHARED||p==VR_MAINTENANCE_YOUDUB))ok=
        vr_json_object_set_u64(d,"matched_tasks",s->matched_tasks,e)&&
        vr_json_object_set_u64(d,"deleted_objects",s->deleted_objects,e)&&
        vr_json_object_set_u64(d,"deleted_bytes",s->deleted_bytes,e);
    if(ok&&owner)ok=vr_json_object_set_string(d,"owner",owner,strlen(owner),e)&&
        vr_json_object_set_u64(d,"youdub_cleaned_tasks",0,e)&&
        vr_json_object_set_u64(d,"youdub_deleted_dirs",0,e)&&vr_json_object_set_u64(d,"youdub_bytes",0,e);
    if(ok)ok=output(d,out,e);vr_json_document_free(d);return ok;
}
bool vr_terminal_progress_read_draft(const char *raw,size_t n,int64_t sec,uint32_t nanos,char **out,vr_error *e){
    if(!out||*out||(!raw&&n)||n>PROGRESS_LIMIT||nanos>=1000000000U)return false;
    vr_json_document *src=NULL,*dst=NULL;bool ok=false;
    if(raw&&!vr_json_parse(raw,n,PROGRESS_LIMIT,&src,e))goto done;
    vr_json_value root=src?vr_json_root_value(src):NULL;
    vr_json_value progress=src?vr_json_object_get_last_value(src,root,"manual_progress"):NULL;
    bool active=false;
    if(progress&&vr_json_value_is_object(src,progress)){
        vr_json_value owner=vr_json_object_get_last_value(src,progress,"owner");
        vr_json_value lock_owner=vr_json_object_get_last_value(src,root,"lock_owner");
        vr_json_value lock_until=vr_json_object_get_last_value(src,root,"lock_until");
        const char *until=NULL;size_t un=0;
        active=owner&&lock_owner&&vr_json_values_equal(src,owner,lock_owner)&&
            vr_json_value_is_string(src,lock_until,&until,&un)&&vr_workdir_cleanup_lock_active(until,un,sec,nanos);
        if(!vr_json_clone_object_last(src,progress,&dst,e))goto done;
        if(owner&&!vr_json_object_remove(dst,"owner",e))goto done;
    }else if(!clone_empty(&dst,e)||!vr_json_object_set_string(dst,"phase","idle",4U,e))goto done;
    ok=vr_json_object_set_bool(dst,"active",active,e)&&output(dst,out,e);
done:
    vr_json_document_free(src);vr_json_document_free(dst);return ok;
}


/* Unminted private route owner. The numeric compile guard is not authority.
 * No public constructor, request flag, environment or arbitrary callback. */
struct vr_maintenance_request_owner { vr_db_pool *db; const vr_cleanup_operator_authority *root; };
static const vr_maintenance_request_owner *registered_owner=NULL;
static bool output_owner(const vr_maintenance_request_owner *owner,vr_db_pool *db,
    const vr_cleanup_operator_authority *root){
#if defined(VR_ENABLE_QUALIFIED_MAINTENANCE_REQUEST) && VR_ENABLE_QUALIFIED_MAINTENANCE_REQUEST == 1
    return owner&&owner==registered_owner&&owner->db==db&&owner->root==root&&root;
#else
    (void)owner;(void)db;(void)root;(void)registered_owner;return false;
#endif
}
static bool read_progress(vr_db_pool *db,vr_cleanup_fixture_fs *fs,char **out,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;struct timespec now;bool ok=false;
    if(!vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_TERMINAL,e)||
       !vr_db_transaction_begin(db,&tx,e)||!vr_cleanup_fixture_db_identity_tx_draft(fs,db,tx,e)||
       !vr_db_transaction_query(tx,"SELECT CASE WHEN octet_length(value_json::text)<=2097152 THEN value_json::text END"
           " FROM app_settings WHERE key='orchestrator.storage_resource_cleanup'",0,NULL,&r,e)||
       vr_db_result_rows(r)>1U||clock_gettime(CLOCK_REALTIME,&now))goto done;
    size_t n=0;const char *raw=vr_db_result_rows(r)?vr_db_result_value(r,0,0,&n):NULL;
    if(vr_db_result_rows(r)&&!raw)goto done;
    ok=vr_terminal_progress_read_draft(raw,n,(int64_t)now.tv_sec,(uint32_t)now.tv_nsec,out,e);
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool write_progress(vr_db_pool *db,vr_cleanup_fixture_fs *fs,const char *owner,
    const vr_terminal_outer_summary *s,vr_maintenance_phase phase,bool initial,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *patch=NULL;bool ok=false;
    if(!vr_cleanup_fixture_scope_lease_matches_draft(fs,db,owner,e)||
       !vr_terminal_progress_patch_draft(s,phase,initial?owner:NULL,&patch,e)||
       !vr_db_transaction_begin(db,&tx,e)||!vr_cleanup_fixture_db_identity_tx_draft(fs,db,tx,e))goto done;
    /* Original Rust progress WHERE owner only. This dormant maintenance
     * operator conservatively requires the exact live locally owned lease
     * and locks that same database row before mutating progress. */
    struct timespec now;size_t un=0;
    if(!vr_db_transaction_query(tx,"SELECT value_json->>'lock_until' FROM app_settings"
       " WHERE key='orchestrator.storage_resource_cleanup' AND value_json->>'lock_owner'=$1 FOR UPDATE",
       1,&owner,&r,e)||vr_db_result_rows(r)!=1U||clock_gettime(CLOCK_REALTIME,&now))goto done;
    const char *until=vr_db_result_value(r,0,0,&un);
    if(!until||!vr_workdir_cleanup_lock_active(until,un,(int64_t)now.tv_sec,(uint32_t)now.tv_nsec)||
       !vr_cleanup_fixture_scope_lease_matches_draft(fs,db,owner,e))goto done;
    vr_db_result_free(r);r=NULL;
    const char *params[]={owner,patch};unsigned long changed=0;
    if(!vr_db_transaction_query(tx,"UPDATE app_settings SET value_json=jsonb_set(value_json,'{manual_progress}',"
      "COALESCE(value_json->'manual_progress','{}'::jsonb)||$2::jsonb),updated_at=now()"
      " WHERE key='orchestrator.storage_resource_cleanup' AND value_json->>'lock_owner'=$1",
      2,params,&r,e)||!vr_db_result_affected_rows(r,&changed)||changed!=1U)goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok)vr_cleanup_fixture_scope_hold_lease_draft(fs,owner);
done:free(patch);vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
/* Actual outer shared-loop source. The dispatcher cannot reach this before
 * a qualified full YouDub operator is installed. No partial API success.
 * Execute every selected candidate even when it has no relational rows:
 * B179 exact task plan accounts for owned orphans and registered native
 * objects, avoiding a separate untrusted path existence probe. */
static bool terminal_shared(vr_db_pool *db,vr_cleanup_fixture_fs *fs,const char *owner,
    const atomic_bool *cancel,vr_terminal_outer_summary *s,vr_error *e){
    vr_cleanup_page page;char at[80]={0},id[37]={0};
    while(vr_terminal_outer_more_draft(s)){
        if((cancel&&atomic_load(cancel))||!vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_TERMINAL,e)||
           !vr_cleanup_fixture_db_marker(db,fs,e)||!vr_cleanup_fixture_page(db,*at?at:NULL,*id?id:NULL,cancel,&page,e))return false;
        if(!page.count)return true;
        for(size_t i=0;i<page.count&&vr_terminal_outer_more_draft(s);++i){
            const vr_cleanup_page_row *row=&page.rows[i];bool due=false;
            if((cancel&&atomic_load(cancel))||!vr_terminal_outer_scanned_draft(s,&due))return false;
            if(!strcmp(at,row->updated)&&!strcmp(id,row->id))return hold(e,"terminal cleanup cursor did not advance");
            memcpy(at,row->updated,sizeof(at));memcpy(id,row->id,sizeof(id));
            if(due&&!write_progress(db,fs,owner,s,VR_MAINTENANCE_SHARED,false,e))return false;
            uint64_t matched=s->matched_tasks;vr_cleanup_fixture_receipt receipt={0};
            if(!vr_cleanup_fixture_execute_task(db,fs,owner,row->id,cancel,&receipt,e)||
               !vr_terminal_outer_accept_draft(s,&receipt,e))return false;
            if(s->matched_tasks!=matched&&!write_progress(db,fs,owner,s,VR_MAINTENANCE_SHARED,false,e))return false;
        }
        if(page.count<VR_CLEANUP_PAGE)return true;
    }
    return true;
}
/* No YouDub ownership/SQLite/native attached receipt operator is available.
 * Must refuse before even acquiring the terminal lease, not return zero
 * counters or mutate shared storage then fail intentionally. */
static bool youdub_qualified(void){return false;}
static bool terminal_post(vr_db_pool *db,vr_cleanup_fixture_fs *fs,const atomic_bool *cancel,vr_error *e){
    if(!youdub_qualified())return hold(e,"terminal YouDub cleanup operator not qualified");
    char owner[96]={0};vr_terminal_outer_summary summary={0};
    if(!vr_cleanup_fixture_terminal_acquire(db,fs,owner,e))return false;
    bool ok=write_progress(db,fs,owner,&summary,VR_MAINTENANCE_SHARED,true,e)&&
        terminal_shared(db,fs,owner,cancel,&summary,e)&&write_progress(db,fs,owner,&summary,VR_MAINTENANCE_YOUDUB,false,e);
    /* Future qualified YouDub execution + original final receipt and done
     * are mandatory. There is no synthetic success or public callback. */
    if(ok)hold(e,"terminal YouDub completion not qualified");
    if(vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_TERMINAL,e)){
        vr_error cleanup;vr_error_clear(&cleanup);
        if(!write_progress(db,fs,owner,&summary,VR_MAINTENANCE_FAILED,false,&cleanup)||
           !vr_cleanup_fixture_terminal_release(db,fs,owner,&cleanup))vr_cleanup_fixture_scope_hold_lease_draft(fs,owner);
    }
    return false;
}
bool vr_maintenance_dispatch_draft(vr_db_pool *db,const vr_maintenance_request_owner *owner,
    const vr_cleanup_operator_authority *authority,vr_maintenance_route route,const atomic_bool *cancel,
    vr_cleanup_fixture_fs **scope,char **response,vr_error *e){
    if(!scope||*scope||!response||*response||!output_owner(owner,db,authority)||
       (cancel&&atomic_load(cancel)))return hold(e,"maintenance request owner not qualified");
    bool terminal=route==VR_MAINTENANCE_TERMINAL_PROGRESS||route==VR_MAINTENANCE_TERMINAL_POST;
    if(!terminal&&route!=VR_MAINTENANCE_WORKDIR_GET&&route!=VR_MAINTENANCE_WORKDIR_POST)
        return hold(e,"maintenance route not qualified");
    if(route==VR_MAINTENANCE_TERMINAL_POST&&!youdub_qualified())
        return hold(e,"terminal YouDub cleanup operator not qualified");
    /* Legacy report reopens by pathname; no descriptor-owned preview
     * scanner has been integrated yet. Hold before opening anything. */
    if(route==VR_MAINTENANCE_WORKDIR_GET)return hold(e,"workdir owned preview scanner not qualified");
    const char *root=NULL;
    if(!vr_cleanup_fixture_fs_bind_draft(db,authority,terminal?VR_CLEANUP_SCOPE_TERMINAL:VR_CLEANUP_SCOPE_WORKDIR,scope,&root,e))return false;
    bool ok=false;
    if(terminal)ok=route==VR_MAINTENANCE_TERMINAL_PROGRESS?read_progress(db,*scope,response,e):terminal_post(db,*scope,cancel,e);
    else{
        const char *configured=getenv("VIDEOROLL_V2_WORK_DIR");if(!configured)configured=getenv("WORK_DIR");
        if(root&&configured&&!strcmp(root,configured)&&vr_cleanup_fixture_scope_verify_draft(*scope,db,VR_CLEANUP_SCOPE_WORKDIR,e)&&
           vr_cleanup_fixture_db_marker(db,*scope,e))
            ok=vr_cleanup_fixture_execute_workdir(db,*scope,cancel,response,e);
    }
    if(!vr_cleanup_fixture_fs_close_checked_draft(scope,e))ok=false;
    if(!ok){free(*response);*response=NULL;}return ok;
}
