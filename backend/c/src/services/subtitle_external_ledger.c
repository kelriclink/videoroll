#define _POSIX_C_SOURCE 200809L
#include "subtitle_external_ledger.h"
#include "subtitle_worker_memory.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PAUSE_SQL "COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)"

bool vr_subtitle_check(vr_subtitle_execution *s,bool force,vr_error *error) {
    struct timespec now;
    bool held=false;
    if(s->wave_cancel&&atomic_load_explicit(s->wave_cancel,memory_order_relaxed)){
        vr_error_set(error,VR_ERROR_CONFLICT,"subtitle translation wave interrupted");return false;
    }
    if(clock_gettime(CLOCK_MONOTONIC,&now)!=0){
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"subtitle lease clock unavailable");return false;
    }
    if(!force&&s->checked.tv_sec&&now.tv_sec-s->checked.tv_sec<2)return true;
    if(!vr_download_queue_paused(s->db,&s->paused,error))goto database;
    if(!s->paused&&!vr_native_subtitle_heartbeat(s->db,s->lease.job_id,s->lease.lease_token,
        s->config->job_lease_seconds,&held,error))goto database;
    s->stale=!s->paused&&!held;
    if(s->paused||s->stale){
        vr_error_set(error,VR_ERROR_CONFLICT,s->paused?"subtitle queue paused":"subtitle lease no longer held");return false;
    }
    s->checked=now;
    return true;
database:
    s->db_failed=true;return false;
}

bool vr_subtitle_guard(void *context,vr_error *error){return vr_subtitle_check(context,false,error);}

static bool query(vr_subtitle_execution *s,vr_db_transaction *tx,const char *sql,int n,
    const char *const *p,vr_db_result **r,vr_error *error){
    if(vr_db_transaction_query(tx,sql,n,p,r,error))return true;
    s->db_failed=true;return false;
}

static bool command(vr_subtitle_execution *s,vr_db_transaction *tx,const char *sql,int n,
    const char *const *p,bool one,vr_error *error){
    vr_db_result *r=NULL;
    unsigned long rows=0;
    bool ok=query(s,tx,sql,n,p,&r,error);
    if(ok&&(!vr_db_result_affected_rows(r,&rows)||(one&&rows!=1UL))){
        vr_error_set(error,VR_ERROR_CONFLICT,"subtitle ledger update did not match its owner");ok=false;
    }
    vr_db_result_free(r);return ok;
}

static bool lock_row(vr_subtitle_execution *s,vr_db_transaction *tx,const char *sql,int n,
    const char *const *p,vr_error *error){
    vr_db_result *r=NULL;
    bool ok=query(s,tx,sql,n,p,&r,error);
    if(ok&&vr_db_result_rows(r)!=1U){
        vr_error_set(error,VR_ERROR_CONFLICT,"subtitle source or lease changed");ok=false;
    }
    vr_db_result_free(r);return ok;
}

static bool begin(vr_subtitle_execution *s,vr_db_transaction **out,bool mirror,vr_error *error){
    const vr_native_subtitle_lease *l=&s->lease;
    const vr_external_subtitle_profile *a=&s->profile;
    vr_db_transaction *tx=NULL;
    vr_db_result *r=NULL;
    char gen[16];snprintf(gen,sizeof(gen),"%d",l->generation);
    const char *p[]={l->task_id,l->workflow_id,gen,l->job_id,l->lease_token,l->operation_key};
    if(!vr_subtitle_check(s,true,error))return false;
    if(!vr_db_transaction_begin(s->db,&tx,error)){s->db_failed=true;return false;}
    if(!lock_row(s,tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'"
        " AND stopped_status IS NULL AND status NOT IN ('canceled','publishing','published') FOR UPDATE",1,p,error)||
       !lock_row(s,tx,"SELECT id FROM vr2_workflows w WHERE task_id=$1::uuid AND id=$2::uuid AND generation=$3::int"
        " AND state='running' AND current_stage='subtitle' AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer"
        " WHERE newer.task_id=w.task_id AND newer.generation>w.generation) FOR UPDATE",3,p,error)||
       !lock_row(s,tx,"SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid AND generation=$3::int"
        " AND id=$4::uuid AND lease_token=$5::uuid AND operation_key=$6 AND stage='subtitle' AND state='running'"
        " AND lease_until>clock_timestamp() FOR UPDATE",6,p,error))goto done;
    if(!query(s,tx,"SELECT " PAUSE_SQL,0,NULL,&r,error))goto done;
    const char *paused=vr_db_result_value(r,0,0,NULL);
    if(!paused||strcmp(paused,"f")){
        s->paused=paused&&!strcmp(paused,"t");
        vr_error_set(error,VR_ERROR_CONFLICT,s->paused?"subtitle queue paused":"invalid subtitle queue pause state");goto done;
    }
    vr_db_result_free(r);r=NULL;
    if(mirror&&!lock_row(s,tx,"SELECT id FROM subtitle_jobs WHERE task_id=$1::uuid AND id=$2::uuid AND operation_key=$3"
        " AND status='running' AND lease_owner=$4 AND lease_until>clock_timestamp() AND request_json#>>'{input,key}'=$5 FOR UPDATE",
        5,(const char *const[]){l->task_id,l->job_id,l->operation_key,l->lease_token,a->raw.key},error))goto done;
    if(!lock_row(s,tx,"SELECT id FROM assets a WHERE task_id=$1::uuid AND id=$2::uuid AND kind='video_raw'"
        " AND storage_key=$3 AND sha256=$4 AND size_bytes=$5::bigint"
        " AND a.id=(SELECT x.id FROM assets x WHERE x.task_id=a.task_id AND x.kind='video_raw'"
        " ORDER BY x.created_at DESC,x.id DESC LIMIT 1) FOR SHARE",5,
        (const char *const[]){l->task_id,a->raw_id,a->raw.key,a->raw.digest,a->raw_size},error)||
       !vr_render_asset_unchanged(s->config,&a->raw,error)||
       !query(s,tx,"SELECT state,task_id=$1::uuid FROM storage_workdirs WHERE path_key='v2/sub/'||$1::uuid::text FOR UPDATE",1,p,&r,error))goto done;
    if(vr_db_result_rows(r)&&
        (strcmp(vr_db_result_value(r,0,0,NULL),"retained")||strcmp(vr_db_result_value(r,0,1,NULL),"t"))){
        vr_error_set(error,VR_ERROR_CONFLICT,"subtitle work directory is fenced");goto done;
    }
    if(!vr_subtitle_external_policy(tx,l->workflow_id,s->config,NULL,error))goto done;
    *out=tx;tx=NULL;
done:
    vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    return !tx;
}

/* Commit failure may be a lost response. Preserve every installed inode in
 * that case so a durable asset row can never refer to a file we removed. */
static bool finish(vr_subtitle_execution *s,vr_db_transaction *tx,bool ready,
    vr_storage_new_file *const *files,size_t count,vr_error *error){
    bool ok=false,keep=false;
    if(ready){
        keep=true;
        ok=vr_db_transaction_commit(tx,error);
        if(!ok)s->commit_uncertain=true;
    }else{
        keep=!vr_db_transaction_rollback_checked(tx);
        if(keep)s->db_failed=true;
    }
    for(size_t i=0;i<count;++i){
        vr_error ignored={0};
        if(files[i])(void)vr_storage_new_file_finish(files[i],keep,&ignored);
    }
    return ok;
}

static bool write_or_reuse(vr_subtitle_execution *s,const vr_subtitle_file *f,
    vr_storage_new_file **file,vr_error *error){
    const char *root=s->config->storage_root;
    if(vr_storage_install_new(root,f->key,f->data,f->length,file,error))return true;
    if(error->code!=VR_ERROR_CONFLICT&&error->system_errno!=EEXIST)return false;
    char sha[65];uint64_t bytes=0;
    if(!vr_storage_file_sha256(root,f->key,sha,&bytes,error))return false;
    if(bytes!=f->length||strcmp(sha,f->digest)){
        vr_error_set(error,VR_ERROR_CONFLICT,"existing subtitle artifact has different bytes");return false;
    }
    vr_error_clear(error);return true;
}

bool vr_subtitle_mirror_start(vr_subtitle_execution *s,vr_error *error){
    const vr_native_subtitle_lease *l=&s->lease;
    vr_db_transaction *tx=NULL;
    char key[144];
    snprintf(key,sizeof(key),"log/%s/subtitle_%s.log",l->task_id,l->job_id);
    if(!begin(s,&tx,false,error))return false;
    bool ready=command(s,tx,"INSERT INTO subtitle_jobs(id,task_id,status,progress,request_json,logs_key,"
        " operation_key,created_at,lease_owner,lease_until,heartbeat_at)"
        " SELECT j.id,j.task_id,'running',5,$3::jsonb,$4,j.operation_key,j.created_at,j.lease_token::text,j.lease_until,now()"
        " FROM vr2_jobs j WHERE j.id=$1::uuid AND j.lease_token=$2::uuid AND j.lease_until>clock_timestamp()"
        " ON CONFLICT(id) DO UPDATE SET status='running',progress=EXCLUDED.progress,error_message=NULL,lease_owner=EXCLUDED.lease_owner,"
        " request_json=subtitle_jobs.request_json|| (EXCLUDED.request_json-'artifacts'),"
        " lease_until=EXCLUDED.lease_until,heartbeat_at=now(),updated_at=now()"
        " WHERE subtitle_jobs.task_id=EXCLUDED.task_id AND subtitle_jobs.operation_key=EXCLUDED.operation_key"
        " AND subtitle_jobs.status IN ('queued','running') AND subtitle_jobs.logs_key=EXCLUDED.logs_key"
        " AND subtitle_jobs.request_json#>>'{input,key}'=EXCLUDED.request_json#>>'{input,key}'"
        " AND (subtitle_jobs.lease_until IS NULL OR subtitle_jobs.lease_until<=clock_timestamp())",4,
        (const char *const[]){l->job_id,l->lease_token,s->profile.request,key},true,error);
    if(ready&&s->profile.provider.automatic){
        vr_db_result *r=NULL;
        ready=query(s,tx,"SELECT result#>>'{asr_assignment,model}' FROM vr2_jobs WHERE id=$1::uuid"
            " AND result#>>'{asr_assignment,engine}'='cuda-whisper'"
            " AND result#>'{asr_assignment,generation}'=to_jsonb(generation)",1,(const char *const[]){l->job_id}, &r,error);
        const char *prior=ready&&vr_db_result_rows(r)?vr_db_result_value(r,0,0,NULL):NULL;
        if(prior&&*prior){
            s->profile.pinned_model=strdup(prior);
            if(!s->profile.pinned_model){vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"ASR assignment allocation failed");ready=false;}
            else s->profile.provider.model=s->profile.pinned_model;
        }
        vr_db_result_free(r);
    }
    return finish(s,tx,ready,NULL,0,error);
}

bool vr_subtitle_record_assignment(vr_subtitle_execution *s,vr_error *error){
    const vr_native_subtitle_lease *l=&s->lease;
    const vr_external_whisper *asr=&s->profile.provider;
    vr_db_transaction *tx=NULL;
    if(!begin(s,&tx,true,error))return false;
    const char *reason=s->profile.pinned_model?"resume_pinned":asr->automatic?"cuda_only":"explicit";
    bool ready=command(s,tx,"UPDATE vr2_jobs SET result=COALESCE(result,'{}'::jsonb)||jsonb_build_object('asr_assignment',"
        "jsonb_build_object('engine',$3::text,'model',$4::text,'generation',generation,'mode',$5::text,'reason',$6::text)"
        "||CASE WHEN $5::text='auto-local' THEN jsonb_build_object('device','cuda') ELSE '{}'::jsonb END),updated_at=now()"
        " WHERE id=$1::uuid AND lease_token=$2::uuid AND state='running' AND lease_until>clock_timestamp()",6,
        (const char *const[]){l->job_id,l->lease_token,asr->engine,asr->model,asr->automatic?"auto-local":"explicit",reason},true,error);
    return finish(s,tx,ready,NULL,0,error);
}

void vr_subtitle_log(vr_subtitle_execution *s,vr_subtitle_log_stage stage){
    vr_subtitle_log_window(s,stage,0,0);
}

void vr_subtitle_log_window(vr_subtitle_execution *s,vr_subtitle_log_stage stage,unsigned index,unsigned count){
    static const char *const messages[]={
        [VR_SUBTITLE_LOG_START]="asr: native subtitle job started",
        [VR_SUBTITLE_LOG_EXTRACT]="ffmpeg: extract audio (mono PCM, 16000 Hz)",
        [VR_SUBTITLE_LOG_AUDIO_REUSED]="resume: found existing audio_wav asset",
        [VR_SUBTITLE_LOG_AUDIO_READY]="ffmpeg: audio extracted",
        [VR_SUBTITLE_LOG_ASR]="asr: window",
        [VR_SUBTITLE_LOG_ASR_REUSED]="asr: resume window",
        [VR_SUBTITLE_LOG_ASR_RETRY]="asr: retry window",
        [VR_SUBTITLE_LOG_OUTPUT]="subtitle artifacts prepared",
        [VR_SUBTITLE_LOG_NO_SPEECH]="no credible speech; preparing original video handoff",
        [VR_SUBTITLE_LOG_FAILURE]="ERROR: subtitle processing failed; see task error"
    };
    if((unsigned)stage>=sizeof(messages)/sizeof(*messages)||s->stale||s->paused||s->db_failed||s->commit_uncertain)return;
    const vr_native_subtitle_lease *l=&s->lease;
    char key[144],stamp[32],record[192];
    struct timespec now;
    struct tm utc;
    if(clock_gettime(CLOCK_REALTIME,&now)!=0||!gmtime_r(&now.tv_sec,&utc)||
       !strftime(stamp,sizeof(stamp),"%Y-%m-%dT%H:%M:%SZ",&utc))return;
    int n=index&&count?snprintf(record,sizeof(record),"%s %s %u/%u\n",stamp,messages[stage],index,count):
        snprintf(record,sizeof(record),"%s %s\n",stamp,messages[stage]);
    if(n<=0||(size_t)n>=sizeof(record))return;
    snprintf(key,sizeof(key),"log/%s/subtitle_%s.log",l->task_id,l->job_id);
    vr_subtitle_execution observer=*s;
    vr_error ignored={0};
    vr_db_transaction *tx=NULL;
    vr_storage_new_file *file=NULL;
    const char *root=s->config->storage_root;
    if(!begin(&observer,&tx,true,&ignored))return;
    bool ready=lock_row(&observer,tx,
        "SELECT 1 FROM subtitle_jobs WHERE id=$1::uuid AND logs_key=$2 AND lease_until>clock_timestamp()"
        " AND NOT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$2)"
        " AND NOT EXISTS(SELECT 1 FROM assets WHERE storage_key=$2 AND"
        " (sha256 IS NOT NULL OR task_id<>$3::uuid OR kind<>'log'))",
        3,(const char *const[]){l->job_id,key,l->task_id},&ignored);
    bool exists=false,regular=false,nonempty=false;
    if(ready)ready=vr_storage_probe_leaf(root,key,&exists,&regular,&nonempty,&ignored);
    if(ready)ready=exists?(regular&&vr_storage_append_log(root,key,record,(size_t)n,&ignored)):
        vr_storage_install_new(root,key,record,(size_t)n,&file,&ignored);
    if(ready)ready=command(&observer,tx,"INSERT INTO assets(id,task_id,kind,storage_key)"
        " SELECT gen_random_uuid(),$1::uuid,'log',$2 WHERE NOT EXISTS(SELECT 1 FROM assets"
        " WHERE task_id=$1::uuid AND kind='log' AND storage_key=$2)",2,
        (const char *const[]){l->task_id,key},false,&ignored);
    (void)finish(&observer,tx,ready,&file,1,&ignored);
}

static bool progress(vr_subtitle_execution *s,vr_db_transaction *tx,const char *value,
    const char *name,const char *key,vr_error *error){
    const vr_native_subtitle_lease *l=&s->lease;
    return command(s,tx,"UPDATE subtitle_jobs m SET progress=GREATEST(m.progress,$3::integer),"
        " lease_until=j.lease_until,heartbeat_at=now(),updated_at=now(),request_json=CASE WHEN $4::text IS NULL"
        " THEN m.request_json ELSE jsonb_set(m.request_json,'{artifacts}',COALESCE(m.request_json->'artifacts','{}'::jsonb)"
        " ||jsonb_build_object($4::text,$5::text)) END FROM vr2_jobs j WHERE m.id=j.id AND j.id=$1::uuid"
        " AND j.lease_token=$2::uuid AND m.lease_owner=$2::uuid::text AND j.lease_until>clock_timestamp()",5,
        (const char *const[]){l->job_id,l->lease_token,value,name,key},true,error);
}

/* Bump when the mono 16 kHz PCM extraction contract changes. */
#define AUDIO_EXTRACT_REVISION "1"

bool vr_subtitle_audio_reuse(vr_subtitle_execution *s,int *fd,uint64_t *size,vr_error *error){
    vr_db_result *r=NULL;
    const vr_native_subtitle_lease *l=&s->lease;
    const char *const p[]={l->job_id,l->task_id,l->lease_token,s->profile.raw.key,
        s->profile.raw.digest,s->profile.raw_size};
    *fd=-1;*size=0;
    /* Use a transaction result so hashing can heartbeat even on a one-slot pool. */
    vr_db_transaction *tx=NULL;
    if(!vr_db_transaction_begin(s->db,&tx,error)){s->db_failed=true;return false;}
    bool ok=query(s,tx,"SELECT a.storage_key,a.sha256,a.size_bytes::text FROM subtitle_jobs m JOIN assets a"
        " ON a.task_id=m.task_id AND a.storage_key=m.request_json#>>'{artifacts,audio_key}' AND a.kind='audio_wav'"
        " WHERE m.id=$1::uuid AND m.task_id=$2::uuid AND m.lease_owner=$3 AND m.request_json#>>'{input,key}'=$4"
        " AND m.request_json->'artifacts' @> jsonb_build_object('audio_sha256',a.sha256,"
        " 'source_video_key',$4::text,'source_video_sha256',$5::text,'source_video_size',$6::bigint,"
        " 'audio_extract_revision'," AUDIO_EXTRACT_REVISION ")"
        " ORDER BY a.created_at DESC,a.id DESC LIMIT 1",6,p,&r,error);
    vr_db_transaction_rollback(tx);
    if(ok&&vr_db_result_rows(r)){
        vr_render_asset a={.fd=-1,.key=vr_db_result_value(r,0,0,NULL),.digest=vr_db_result_value(r,0,1,NULL)};
        if(vr_render_asset_verify(s->config,&a,vr_db_result_value(r,0,2,NULL),true,vr_subtitle_guard,s,error)){
            *fd=a.fd;*size=(uint64_t)a.identity.st_size;
        }else{
            if(a.fd>=0)close(a.fd);
            ok=!s->paused&&!s->stale&&!s->db_failed&&
                (error->code==VR_ERROR_CONFLICT||error->code==VR_ERROR_NOT_FOUND);
            if(ok)vr_error_clear(error);
        }
    }
    vr_db_result_free(r);return ok;
}

static bool register_asset(vr_subtitle_execution *s,vr_db_transaction *tx,const char *kind,
    const char *key,const char *digest,uint64_t size,vr_error *error){
    bool ok=vr_register_workflow_asset(tx,&s->lease,kind,key,digest,size,error);
    if(!ok&&error->code==VR_ERROR_INTERNAL)s->db_failed=true;
    return ok;
}

bool vr_subtitle_audio_publish(vr_subtitle_execution *s,vr_storage_new_stream **stream,
    const char *key,const char *digest,uint64_t size,int *fd,vr_error *error){
    vr_db_transaction *tx=NULL;
    vr_storage_new_file *file=NULL;
    if(!begin(s,&tx,true,error))return false;
    bool ready=vr_storage_new_stream_publish(stream,&file,fd,error);
    if(!ready&&(error->code==VR_ERROR_CONFLICT||error->system_errno==EEXIST)){
        /* The existing WAV may be large. Release the queue locks and keep
         * renewing the lease during hashing. Recheck the verified inode
         * under the new transaction before registering it. */
        (void)finish(s,tx,false,NULL,0,error);
        if(s->db_failed)return false;
        char size_text[32];
        snprintf(size_text,sizeof(size_text),"%" PRIu64,size);
        vr_render_asset existing={.fd=-1,.key=key,.digest=digest};
        if(!vr_render_asset_verify(s->config,&existing,size_text,true,vr_subtitle_guard,s,error)||
           !begin(s,&tx,true,error)){
            if(existing.fd>=0)close(existing.fd);
            return false;
        }
        ready=vr_render_asset_unchanged(s->config,&existing,error);
        if(ready)*fd=existing.fd;
        else close(existing.fd);
    }
    /* Publish provenance atomically with the asset and audio_key. Legacy WAVs
     * without this proof must be extracted again, even if their hash is valid. */
    ready=ready&&register_asset(s,tx,"audio_wav",key,digest,size,error)&&
        command(s,tx,"UPDATE subtitle_jobs SET request_json=jsonb_set(request_json,'{artifacts}',"
            " COALESCE(request_json->'artifacts','{}')||jsonb_build_object('audio_sha256',$3::text,"
            " 'source_video_key',$4::text,'source_video_sha256',$5::text,'source_video_size',$6::bigint,"
            " 'audio_extract_revision'," AUDIO_EXTRACT_REVISION ")) WHERE id=$1::uuid AND lease_owner=$2",6,
            (const char *const[]){s->lease.job_id,s->lease.lease_token,digest,s->profile.raw.key,
                s->profile.raw.digest,s->profile.raw_size},true,error)&&
        progress(s,tx,"20","audio_key",key,error)&&command(s,tx,"UPDATE tasks SET status='audio_extracted',updated_at=now()"
        " WHERE id=$1::uuid AND status IN ('created','ingested','downloaded')",1,
        (const char *const[]){s->lease.task_id},false,error);
    return finish(s,tx,ready,&file,1,error);
}

/* Only the coordinator publishes counts, after all workers in a wave joined.
 * Keep runtime metrics out of the frozen subtitle request. */
bool vr_subtitle_report_progress(vr_subtitle_execution *s,unsigned percent,
    const vr_translation_progress *stats,vr_error *error){
    vr_db_transaction *tx=NULL;
    char value[12],detail[320];
    snprintf(value,sizeof(value),"%u",percent);
    if(stats)snprintf(detail,sizeof(detail),
        "{\"completed\":%zu,\"batches\":%zu,\"translated\":%zu,\"rows\":%zu,\"reused\":%zu,\"parallelism\":%zu}",
        stats->completed,stats->batches,stats->translated,stats->rows,stats->reused,stats->parallelism);
    if(!begin(s,&tx,true,error))return false;
    bool ok=progress(s,tx,value,NULL,NULL,error);
    if(ok&&stats)ok=command(s,tx,
        "UPDATE operation_inbox SET result_json=jsonb_set(COALESCE(result_json,'{}'::jsonb),"
        " '{translation_progress}',$3::jsonb) WHERE id=$1::uuid AND lease_token=$2::uuid"
        " AND lease_until>clock_timestamp()",3,(const char *const[]){s->lease.job_id,s->lease.lease_token,detail},true,error);
    return finish(s,tx,ok,NULL,0,error);
}

bool vr_subtitle_save_checkpoint(vr_subtitle_execution *s,const char *key,
    const char *bytes,size_t length,vr_error *error){
    vr_db_transaction *tx=NULL;
    if(!begin(s,&tx,true,error))return false;
    char percent[12];
    snprintf(percent,sizeof(percent),"%u",s->window_progress?s->window_progress:55U);
    bool ok=lock_row(s,tx,"SELECT 1 WHERE NOT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$1)"
        " AND NOT EXISTS(SELECT 1 FROM assets WHERE storage_key=$1)",1,(const char *const[]){key},error)&&
        (!bytes||vr_storage_write_atomic(s->config->storage_root,key,bytes,length,error))&&
        progress(s,tx,percent,NULL,NULL,error);
    return finish(s,tx,ok,NULL,0,error);
}

bool vr_subtitle_remember(vr_subtitle_execution *s,const char *domain,const vr_asr_overlap_cue *source,
    const vr_asr_overlap_cue *target,size_t count,vr_error *error){
    vr_db_transaction *tx=NULL;
    if(!begin(s,&tx,true,error))return false;
    return finish(s,tx,vr_subtitle_memory_store(tx,s->lease.task_id,s->profile.target,domain,
        source,target,count,error),NULL,0,error);
}

static bool register_track(vr_subtitle_execution *s,vr_db_transaction *tx,const char *format,
    const char *key,const char *language,vr_error *error){
    char gen[16];snprintf(gen,sizeof(gen),"%d",s->lease.generation);
    return command(s,tx,"INSERT INTO subtitles(id,task_id,version,format,language,storage_key)"
        " SELECT gen_random_uuid(),$1::uuid,$2::int,$3::subtitle_format,$5,$4 WHERE NOT EXISTS(SELECT 1 FROM subtitles"
        " WHERE task_id=$1::uuid AND version=$2::int AND format=$3::subtitle_format AND storage_key=$4)",5,
        (const char *const[]){s->lease.task_id,gen,format,key,language},false,error);
}

/* Run before advancing the subtitle cursor, under the existing workflow lock.
 * A duplicate operation key must roll back both submissions, not adopt an
 * unrelated job. Do not create a model job for silent media. */
static bool schedule_dubbing(vr_subtitle_execution *s,vr_db_transaction *tx,vr_error *error){
    bool parallel=false;
    if(!vr_subtitle_external_policy(tx,s->lease.workflow_id,s->config,&parallel,error))return false;
    if(!parallel)return true;
    return command(s,tx,
        "WITH planned AS (UPDATE vr2_workflows SET configuration=configuration||jsonb_build_object("
        " 'parallel_youdub',true,'dubbing',jsonb_build_object('enabled',true)),updated_at=now()"
        " WHERE id=$1::uuid AND state='running' AND current_stage='subtitle' RETURNING id,task_id,generation),"
        " queued AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,task_id,'dubbing',generation,'vr2:'||id::text||':dubbing:'||generation::text,"
        " '{}'::jsonb,5,'rust-v2' FROM planned ON CONFLICT(operation_key) DO NOTHING RETURNING workflow_id)"
        " INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,$2::uuid,'workflow.parallel_dubbing_scheduled','{}'::jsonb FROM queued",
        2,(const char *const[]){s->lease.workflow_id,s->lease.job_id},true,error);
}

bool vr_subtitle_publish_output(vr_subtitle_execution *s,const vr_subtitle_output *out,vr_error *error){
    vr_db_transaction *tx=NULL;
    const vr_subtitle_file *f[]={&out->legacy,&out->final,&out->metadata,&out->srt,&out->ass};
    vr_storage_new_file *files[sizeof(f)/sizeof(*f)]={0};
    if(!vr_subtitle_report_progress(s,98,NULL,error))return false;
    if(!begin(s,&tx,true,error))return false;
    bool ok=lock_row(s,tx,"SELECT 1 WHERE NOT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='subtitle_srt')",
        1,(const char *const[]){s->lease.task_id},error);
    for(size_t i=0;ok&&i<sizeof(f)/sizeof(*f);++i){
        if(!f[i]->data)continue;
        ok=register_asset(s,tx,f[i]->kind,f[i]->key,f[i]->digest,f[i]->length,error)&&
            write_or_reuse(s,f[i],&files[i],error);
    }
    const char *task=s->lease.task_id;
    if(ok)ok=progress(s,tx,"98","source_segments_key",out->legacy.key,error)&&
        command(s,tx,"UPDATE tasks SET status='asr_done',updated_at=now() WHERE id=$1::uuid"
        " AND status IN ('created','ingested','downloaded','audio_extracted')",1,(const char *const[]){task},false,error);
    if(ok&&out->count)ok=progress(s,tx,"99","final_subtitle_segments_key",out->final.key,error)&&
        register_track(s,tx,"srt",out->srt.key,out->language,error)&&
        (!out->ass.data||register_track(s,tx,"ass",out->ass.key,out->language,error))&&
        command(s,tx,"UPDATE tasks SET status='subtitle_ready',updated_at=now() WHERE id=$1::uuid"
        " AND status IN ('asr_done','translated')",1,(const char *const[]){task},false,error);
    if(ok&&((out->count&&!schedule_dubbing(s,tx,error))||
           !vr_native_subtitle_finish_tx(tx,&s->lease,out->receipt,out->count==0U,error))){
        /* A settlement error must leave the lease and saved work available
         * for recovery. Do not turn it into a provider failure in a new transaction. */
        s->db_failed=true;
        ok=false;
    }
    return finish(s,tx,ok,files,sizeof(files)/sizeof(*files),error);
}
