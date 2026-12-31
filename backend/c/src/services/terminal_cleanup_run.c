#define _GNU_SOURCE
#include "videoroll/terminal_cleanup_run.h"
#include "videoroll/terminal_cleanup_lock.h"
#include "videoroll/terminal_cleanup_page.h"
#include "videoroll/terminal_cleanup_plan.h"
#include "videoroll/terminal_cleanup_fs.h"
#include "videoroll/terminal_cleanup_file.h"
#include "videoroll/terminal_cleanup_stage.h"
#include "videoroll/terminal_pending.h"
#include "videoroll/terminal_youdub_bridge.h"
#include <yyjson.h>
#include <fcntl.h>
#include <inttypes.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

typedef struct {
    uint64_t matched_tasks,matched_assets,matched_subtitles,deleted_assets,deleted_subtitles;
    uint64_t deleted_objects,pending_objects,deleted_bytes,native_deleted_objects;
    uint64_t youdub_tasks,youdub_dirs,youdub_bytes;
} terminal_summary;

enum { MAX_CLEANUP_TASKS = 32, YOUDUB_TIMEOUT_MS = 90000 };

static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static uint64_t plus(uint64_t a,uint64_t b){return UINT64_MAX-a<b?UINT64_MAX:a+b;}
static bool command(vr_db_transaction *tx,const char *sql,int count,const char *const params[],
                    unsigned long *affected,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,sql,count,params,&r,e);
    if(ok&&affected)ok=vr_db_result_affected_rows(r,affected);
    vr_db_result_free(r);
    return ok;
}
static void progress(vr_db_pool *db,const char *owner,const char *patch){
    vr_db_result *r=NULL;vr_error ignored;vr_error_clear(&ignored);
    const char *p[]={"orchestrator.storage_resource_cleanup",owner,patch};
    (void)vr_db_query_params(db,"UPDATE app_settings SET value_json=jsonb_set(value_json,'{manual_progress}',"
        "COALESCE(value_json->'manual_progress','{}'::jsonb)||$3::jsonb),updated_at=now() "
        "WHERE key=$1 AND value_json->>'lock_owner'=$2",3,p,&r,&ignored);
    vr_db_result_free(r);
}
static void progress_counts(vr_db_pool *db,const char *owner,uint64_t scanned,const terminal_summary *sum){
    char buf[256];
    int n=snprintf(buf,sizeof(buf),"{\"scanned_tasks\":%llu,\"matched_tasks\":%llu,\"deleted_objects\":%llu,\"deleted_bytes\":%llu}",
        (unsigned long long)scanned,(unsigned long long)sum->matched_tasks,
        (unsigned long long)sum->deleted_objects,(unsigned long long)sum->deleted_bytes);
    if(n>0&&(size_t)n<sizeof(buf))progress(db,owner,buf);
}
static bool response(const terminal_summary *s,char **out){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;
    bool ok=o&&yyjson_mut_obj_add_uint(d,o,"matched_tasks",s->matched_tasks)&&
        yyjson_mut_obj_add_uint(d,o,"matched_assets",s->matched_assets)&&
        yyjson_mut_obj_add_uint(d,o,"matched_subtitles",s->matched_subtitles)&&
        yyjson_mut_obj_add_uint(d,o,"deleted_assets",s->deleted_assets)&&
        yyjson_mut_obj_add_uint(d,o,"deleted_subtitles",s->deleted_subtitles)&&
        yyjson_mut_obj_add_uint(d,o,"deleted_objects",s->deleted_objects)&&
        yyjson_mut_obj_add_uint(d,o,"pending_objects",s->pending_objects)&&
        yyjson_mut_obj_add_uint(d,o,"deleted_bytes",plus(s->deleted_bytes,s->youdub_bytes))&&
        yyjson_mut_obj_add_uint(d,o,"native_deleted_objects",s->native_deleted_objects)&&
        yyjson_mut_obj_add_uint(d,o,"youdub_cleaned_tasks",s->youdub_tasks)&&
        yyjson_mut_obj_add_uint(d,o,"youdub_deleted_dirs",s->youdub_dirs);
    if(ok){yyjson_mut_doc_set_root(d,o);*out=yyjson_mut_write(d,0,NULL);ok=*out!=NULL;}
    yyjson_mut_doc_free(d);return ok;
}
static bool delete_rows(vr_db_transaction *tx,const char *task,const char *key,
                        unsigned long *assets,unsigned long *subs,vr_error *e){
    const char *p[]={task,key};
    return command(tx,"DELETE FROM subtitles WHERE task_id=$1::uuid AND storage_key=$2",2,p,subs,e)&&
           command(tx,"DELETE FROM assets WHERE task_id=$1::uuid AND storage_key=$2",2,p,assets,e);
}
typedef struct {vr_db_pool *db;vr_terminal_cleanup_lease *lease;} recovery_guard;
static bool renew_recovery(void *opaque,vr_error *e){
    recovery_guard *guard=opaque;
    return vr_terminal_cleanup_renew(guard->db,guard->lease,e);
}

static bool record_youdub(vr_db_transaction *tx,const vr_terminal_cleanup_lease *lease,
                          const vr_terminal_youdub_candidate *candidate,
                          const vr_youdub_bridge_result *result,const char *kind,vr_error *error){
    char dirs[32],bytes[32];
    snprintf(dirs,sizeof(dirs),"%" PRIu64,result->deleted_dirs);
    snprintf(bytes,sizeof(bytes),"%" PRIu64,result->deleted_bytes);
    bool unknown=!strcmp(kind,"storage.youdub_cache_unknown");
    const char *params[]={candidate->flow,candidate->job,candidate->native,
                          unknown?NULL:dirs,unknown?NULL:bytes,lease->owner,kind};
    unsigned long affected=0;
    /* Keep ownership locked from the receipt write through its commit. */
    if(!command(tx,
        "WITH owned AS MATERIALIZED (SELECT 1 FROM app_settings"
        " WHERE key='orchestrator.storage_resource_cleanup' AND value_json->>'lock_owner'=$6"
        " AND (value_json->>'lock_until')::timestamptz>clock_timestamp() FOR UPDATE)"
        " INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),$1::uuid,$2::uuid,$7::text,"
        " jsonb_build_object('native_id',$3::text,'deleted_dirs',$4::numeric,'deleted_bytes',$5::numeric)"
        " FROM owned",7,params,&affected,error))return false;
    if(affected==1U)return true;
    vr_error_set(error,VR_ERROR_CONFLICT,"terminal cleanup lease lost before YouDub receipt");
    return false;
}

static bool cleanup_youdub(vr_db_pool *db,const vr_config *config,const atomic_bool *cancel,
                           vr_terminal_cleanup_lease *lease,terminal_summary *sum,vr_error *error){
    struct stat st;
    if(!config->youdub_runtime||!config->youdub_python||!config->youdub_bridge||
       stat(config->youdub_runtime,&st)!=0||!S_ISDIR(st.st_mode))return true;
    vr_terminal_youdub_page page={0};
    if(!vr_terminal_youdub_candidates(db,cancel,&page,error))return false;
    recovery_guard guard={db,lease};
    for(size_t i=0;i<page.count&&sum->youdub_tasks<MAX_CLEANUP_TASKS;i++){
        const vr_terminal_youdub_candidate *candidate=&page.rows[i];
        vr_db_transaction *locked=NULL;
        if(!alive(cancel)||!vr_terminal_youdub_lock(db,candidate,cancel,&locked,error))return false;
        if(!locked)continue;

        vr_youdub_bridge_result result={0};
        vr_youdub_bridge_status status=vr_terminal_youdub_bridge(config,candidate,cancel,
            renew_recovery,&guard,YOUDUB_TIMEOUT_MS,&result,error);
        if(status==VR_YOUDUB_BRIDGE_NOT_ELIGIBLE){
            if(!vr_db_transaction_rollback_checked(locked))return false;
            continue;
        }
        if(status==VR_YOUDUB_BRIDGE_NOT_STARTED||status==VR_YOUDUB_BRIDGE_CANCELLED||
           status==VR_YOUDUB_BRIDGE_LEASE_LOST){
            vr_db_transaction_rollback(locked);
            if(status==VR_YOUDUB_BRIDGE_NOT_STARTED)
                vr_error_set(error,VR_ERROR_UNAVAILABLE,"YouDub cleanup could not start");
            return false;
        }
        /* Only the completed event excludes a job from future scans. Persist
         * known effects even if cancellation raced the final receipt. */
        const char *kind=status==VR_YOUDUB_BRIDGE_COMPLETED?"storage.youdub_cache_cleaned":
                         status==VR_YOUDUB_BRIDGE_PARTIAL?"storage.youdub_cache_partial":
                         status==VR_YOUDUB_BRIDGE_FAILED?"storage.youdub_cache_failed":
                         "storage.youdub_cache_unknown";
        if(!vr_terminal_cleanup_renew(db,lease,error)||
           !record_youdub(locked,lease,candidate,&result,kind,error)){
            vr_db_transaction_rollback(locked);
            return false;
        }
        if(!vr_db_transaction_commit(locked,error))return false;
        if(status!=VR_YOUDUB_BRIDGE_COMPLETED){
            vr_error_set(error,VR_ERROR_UNAVAILABLE,kind);
            return false;
        }

        sum->youdub_tasks++;
        sum->youdub_dirs=plus(sum->youdub_dirs,result.deleted_dirs);
        sum->youdub_bytes=plus(sum->youdub_bytes,result.deleted_bytes);
        char patch[192];
        int n=snprintf(patch,sizeof(patch),"{\"youdub_cleaned_tasks\":%" PRIu64
            ",\"youdub_deleted_dirs\":%" PRIu64 ",\"youdub_bytes\":%" PRIu64 "}",
            sum->youdub_tasks,sum->youdub_dirs,sum->youdub_bytes);
        if(n>0&&(size_t)n<sizeof(patch))progress(db,lease->owner,patch);
    }
    return alive(cancel);
}
static bool settle_stages(vr_db_pool *db,vr_terminal_cleanup_lease *lease,int rootfd,
                          vr_terminal_stage *stages,size_t count,bool restore,vr_error *e){
    int64_t renew_at=0;
    bool ok=true;
    for(size_t i=0;i<count;i++){
        if(!stages[i].moved)continue;
        struct timespec now;
        if(clock_gettime(CLOCK_MONOTONIC,&now))return false;
        if((int64_t)now.tv_sec>=renew_at){
            if(!vr_terminal_cleanup_renew(db,lease,e))return false;
            renew_at=(int64_t)now.tv_sec+lease->ttl_seconds/3;
        }
        if(!vr_terminal_stage_settle(rootfd,&stages[i],restore,e))ok=false;
    }
    return ok;
}
static bool verify_stages(vr_db_pool *db,vr_terminal_cleanup_lease *lease,int rootfd,
                          vr_terminal_stage *stages,size_t count,vr_error *e){
    int64_t renew_at=0;
    for(size_t i=0;i<count;i++){
        if(!stages[i].moved)continue;
        struct timespec now;
        if(clock_gettime(CLOCK_MONOTONIC,&now))return false;
        if((int64_t)now.tv_sec>=renew_at){
            if(!vr_terminal_cleanup_renew(db,lease,e))return false;
            renew_at=(int64_t)now.tv_sec+lease->ttl_seconds/3;
        }
        if(!vr_terminal_stage_verify(rootfd,&stages[i],e))return false;
    }
    return true;
}
/* The caller owns the task row and shared-reference table locks until commit. */
static bool task(vr_db_pool *db,int rootfd,const char *task_id,unsigned long long scan,
                 const vr_terminal_orphans *orphans,const atomic_bool *cancel,
                 vr_terminal_cleanup_lease *lease,terminal_summary *total,vr_error *e){
    vr_db_transaction *tx=NULL;vr_cleanup_task_plan plan={0};
    vr_terminal_stage *stages=NULL;
    terminal_summary item={0};bool ok=false,changed=false,committed=false;
    if(!alive(cancel)||!vr_db_transaction_begin(db,&tx,e)||
       !command(tx,"SET LOCAL statement_timeout='5s'",0,NULL,NULL,e)||
       !command(tx,"SET LOCAL lock_timeout='250ms'",0,NULL,NULL,e))goto done;
    if(!vr_terminal_cleanup_plan_locked(tx,task_id,(const char *const *)orphans->keys,
                                        orphans->count,cancel,&plan,e)){
        if(e->code==VR_ERROR_LOCK_BUSY)ok=true;
        goto done;
    }
    if(!plan.parent_selected||!plan.parent_terminal||plan.parent_busy||!plan.reference_fence_observed){
        ok=true;goto done;
    }
    item.matched_assets=plan.assets;item.matched_subtitles=plan.subtitles;
    stages=calloc(plan.count,sizeof(*stages));
    if(!stages)goto done;
    struct timespec tick;
    if(clock_gettime(CLOCK_MONOTONIC,&tick))goto done;
    int64_t renew_at=(int64_t)tick.tv_sec+lease->ttl_seconds/3;
    for(size_t i=0;i<plan.count;i++){
        if(!alive(cancel)||clock_gettime(CLOCK_MONOTONIC,&tick))goto done;
        if((int64_t)tick.tv_sec>=renew_at){
            if(!vr_terminal_cleanup_renew(db,lease,e))goto done;
            renew_at=(int64_t)tick.tv_sec+lease->ttl_seconds/3;
        }
        vr_cleanup_key *entry=&plan.keys[i];
        if(entry->kind==VR_CLEANUP_HOLD)continue;
        unsigned long assets=0,subs=0;uint64_t bytes=0;
        if(entry->kind==VR_CLEANUP_NATIVE_SNAPSHOT){
            if(!command(tx,"SAVEPOINT terminal_native_object",0,NULL,NULL,e))goto done;
            const char *key[]={entry->key};
            unsigned long updated=0;
            bool sql=delete_rows(tx,task_id,entry->key,&assets,&subs,e)&&
                command(tx,"DELETE FROM storage_object_refs WHERE storage_key=$1",1,key,NULL,e)&&
                command(tx,"UPDATE storage_objects SET state='deleted',lease_until=NULL,updated_at=now() "
                           "WHERE storage_key=$1 AND state='live'",1,key,&updated,e)&&updated==1U;
            vr_terminal_file_result file=sql?vr_terminal_stage_file(rootfd,lease->owner,scan*VR_CLEANUP_KEYS+i,entry->key,cancel,&stages[i],&bytes,e):VR_TERMINAL_FILE_ERROR;
            if(file!=VR_TERMINAL_FILE_REMOVED&&file!=VR_TERMINAL_FILE_MISSING){
                if(!command(tx,"ROLLBACK TO SAVEPOINT terminal_native_object",0,NULL,NULL,e)||
                   !command(tx,"RELEASE SAVEPOINT terminal_native_object",0,NULL,NULL,e))goto done;
                if(file==VR_TERMINAL_FILE_CANCELLED||file==VR_TERMINAL_FILE_ERROR)goto done;
                continue;
            }
            if(!command(tx,"RELEASE SAVEPOINT terminal_native_object",0,NULL,NULL,e))goto done;
            item.native_deleted_objects++;item.deleted_objects++;item.deleted_bytes=plus(item.deleted_bytes,bytes);
        }else{
            vr_terminal_file_result file=vr_terminal_stage_file(rootfd,lease->owner,scan*VR_CLEANUP_KEYS+i,entry->key,cancel,&stages[i],&bytes,e);
            if(file==VR_TERMINAL_FILE_UNSAFE)continue;
            if(file==VR_TERMINAL_FILE_ERROR||file==VR_TERMINAL_FILE_CANCELLED)goto done;
            if(file==VR_TERMINAL_FILE_FAILED){
                if(!vr_terminal_pending_record(tx,entry->key,e))goto done;
                item.pending_objects++;
            }else{
                item.deleted_objects++;
                item.deleted_bytes=plus(item.deleted_bytes,bytes);
            }
            if(!delete_rows(tx,task_id,entry->key,&assets,&subs,e))goto done;
        }
        changed=true;
        item.deleted_assets=plus(item.deleted_assets,assets);
        item.deleted_subtitles=plus(item.deleted_subtitles,subs);
    }
    if(!changed){ok=true;goto done;}
    if(!alive(cancel)||!verify_stages(db,lease,rootfd,stages,plan.count,e)||
       !vr_terminal_cleanup_renew(db,lease,e))goto done;
    committed=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!committed)goto done;
    if(!settle_stages(db,lease,rootfd,stages,plan.count,false,e))goto done;
    total->matched_tasks++;
    total->matched_assets=plus(total->matched_assets,item.matched_assets);
    total->matched_subtitles=plus(total->matched_subtitles,item.matched_subtitles);
    total->deleted_assets=plus(total->deleted_assets,item.deleted_assets);
    total->deleted_subtitles=plus(total->deleted_subtitles,item.deleted_subtitles);
    total->deleted_objects=plus(total->deleted_objects,item.deleted_objects);
    total->native_deleted_objects=plus(total->native_deleted_objects,item.native_deleted_objects);
    total->pending_objects=plus(total->pending_objects,item.pending_objects);
    total->deleted_bytes=plus(total->deleted_bytes,item.deleted_bytes);
    ok=true;
done:
    if(stages&&!committed){
        bool any=false;
        for(size_t i=0;i<plan.count;i++)any|=stages[i].moved;
        if(any){
            vr_error restore;vr_error_clear(&restore);
            if(!lease->held||!settle_stages(db,lease,rootfd,stages,plan.count,true,&restore))ok=false;
        }
    }
    free(stages);
    vr_terminal_cleanup_plan_clear(&plan);
    if(tx)vr_db_transaction_rollback(tx);
    return ok;
}

int vr_terminal_cleanup_execute(vr_db_pool *db,const vr_config *config,const atomic_bool *cancel,
                                char **body,const char **detail,vr_error *e){
    if(!db||!config||!body||!detail||!e)return 500;
    *body=NULL;*detail="internal server error";vr_error_clear(e);
    vr_terminal_cleanup_lease lease={0};
    int code=vr_terminal_cleanup_acquire(db,&lease,detail,e);
    if(code!=200)return code;
    code=500;*detail="internal server error";
    terminal_summary sum={0};uint64_t scanned=0;
    char after_time[80]={0},after_id[37]={0};
    char *root=NULL;int rootfd=-1;bool complete=false;
    char initial[320];
    int initial_n=snprintf(initial,sizeof(initial),"{\"owner\":\"%s\",\"phase\":\"shared\","
        "\"scanned_tasks\":0,\"matched_tasks\":0,\"deleted_objects\":0,\"deleted_bytes\":0,"
        "\"youdub_cleaned_tasks\":0,\"youdub_deleted_dirs\":0,\"youdub_bytes\":0}",lease.owner);
    if(initial_n>0&&(size_t)initial_n<sizeof(initial))progress(db,lease.owner,initial);
    root=config->storage_root?realpath(config->storage_root,NULL):NULL;
    if(!root)goto done;
    rootfd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(rootfd<0)goto done;
    recovery_guard guard={db,&lease};
    if(!vr_terminal_stage_recover(rootfd,cancel,renew_recovery,&guard,e)){
        *detail="terminal cleanup recovery requires inspection";
        goto done;
    }
    while(alive(cancel)&&scanned<20000U&&sum.matched_tasks<MAX_CLEANUP_TASKS){
        vr_terminal_cleanup_page page={0};
        if(!vr_terminal_cleanup_renew(db,&lease,e)||
           !vr_terminal_cleanup_page_read(db,after_id[0]?after_time:NULL,after_id[0]?after_id:NULL,cancel,&page,e))goto done;
        if(!page.count)break;
        for(size_t i=0;i<page.count&&scanned<20000U&&sum.matched_tasks<MAX_CLEANUP_TASKS;i++){
            if(!alive(cancel)||!vr_terminal_cleanup_renew(db,&lease,e))goto done;
            snprintf(after_time,sizeof(after_time),"%s",page.rows[i].updated);
            snprintf(after_id,sizeof(after_id),"%s",page.rows[i].id);
            scanned++;
            vr_terminal_orphans orphans={0};vr_error item;vr_error_clear(&item);
            if(!vr_terminal_orphans_scan_at(rootfd,page.rows[i].id,cancel,&orphans,&item)){
                vr_terminal_orphans_clear(&orphans);
                if(!alive(cancel))goto done;
                continue;
            }
            uint64_t previous=sum.matched_tasks;
            if(!task(db,rootfd,page.rows[i].id,(unsigned long long)scanned,&orphans,cancel,&lease,&sum,e)){
                vr_terminal_orphans_clear(&orphans);goto done;
            }
            vr_terminal_orphans_clear(&orphans);
            if(scanned%32U==0U||sum.matched_tasks!=previous)progress_counts(db,lease.owner,scanned,&sum);
        }
    }
    if(!alive(cancel))goto done;
    progress_counts(db,lease.owner,scanned,&sum);
    progress(db,lease.owner,"{\"phase\":\"youdub\"}");
    if(!cleanup_youdub(db,config,cancel,&lease,&sum,e))goto done;
    if(!response(&sum,body))goto done;
    complete=true;code=200;*detail=NULL;
done:
    if(rootfd>=0)close(rootfd);
    free(root);
    progress(db,lease.owner,complete?"{\"phase\":\"done\"}":"{\"phase\":\"failed\"}");
    vr_error release;vr_error_clear(&release);
    if(!vr_terminal_cleanup_release(db,&lease,&release)){
        if(complete){free(*body);*body=NULL;*e=release;code=500;*detail="terminal cleanup lease release failed";}
    }
    return code;
}
