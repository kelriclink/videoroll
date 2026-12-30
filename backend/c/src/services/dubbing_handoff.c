#define _POSIX_C_SOURCE 200809L
#include "dubbing_private.h"
#include "videoroll/subtitle_ass_layout.h"
#include "videoroll/subtitle_srt_codec.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { MIXED,VOICE,SRT,ASS,OUTPUTS };
typedef struct {
    char key[128],sha[65],size[32];
    vr_storage_new_stream *writer;
    vr_storage_new_file *installed;
    vr_render_asset existing;
} artifact;

/* Pin the opened file below the runtime. Never accept a prefix sibling,
 * symlink, embedded NUL or a path that resolves through a parent component. */
static int inside(vr_dubbing *d,yyjson_val *result,const char *field,uint64_t *size,
                  vr_render_asset *local,vr_error *error) {
    yyjson_val *v=yyjson_obj_get(result,field);
    const char *path=yyjson_get_str(v),*root=d->config->youdub_runtime;
    size_t n=strlen(root);
    if (!path||strlen(path)!=yyjson_get_len(v)||strncmp(path,root,n)||path[n]!='/') {
        vr_error_set(error,VR_ERROR_CONFLICT,"YouDub artifact outside runtime");return -1;
    }
    if (local) local->key=path+n+1;
    return vr_storage_open_file(root,path+n+1,size,error);
}

static bool copy_file(vr_dubbing *d,int fd,uint64_t size,artifact *a,vr_error *error) {
    if (!vr_storage_new_stream_begin(d->config->storage_root,a->key,&a->writer,error)) return false;
    char buffer[65536];
    while (size) {
        if (!vr_dub_guard(d,error)) return false;
        ssize_t n=read(fd,buffer,size<sizeof(buffer)?(size_t)size:sizeof(buffer));
        if (n<0&&errno==EINTR) continue;
        if (n<=0) {vr_error_set(error,VR_ERROR_CONFLICT,"short YouDub artifact");return false;}
        if (!vr_storage_new_stream_write(a->writer,buffer,(size_t)n,error)) return false;
        size-=(uint64_t)n;
    }
    return vr_storage_new_stream_sync(a->writer,error);
}

static bool prove(vr_dubbing *d,artifact *a,vr_error *error) {
    uint64_t size=0;
    if (a->writer) {
        if (!vr_storage_fd_sha256_controlled(vr_storage_new_stream_fd(a->writer),a->sha,&size,vr_dub_guard,d,error)) return false;
        snprintf(a->size,sizeof(a->size),"%" PRIu64,size);
        bool exists,regular,nonempty;
        if (!vr_storage_probe_leaf(d->config->storage_root,a->key,&exists,&regular,&nonempty,error)) return false;
        if (!exists) return true;
    }
    /* A crash may leave files before their DB commit. Adopt only identical
     * bytes. A frozen ASS is compared against its dispatch receipt below. */
    a->existing.key=a->key;
    a->existing.digest=a->writer?a->sha:NULL;
    if (!vr_render_asset_verify(d->config,&a->existing,a->writer?a->size:NULL,false,vr_dub_guard,d,error)) return false;
    if (!a->writer) {
        memcpy(a->sha,a->existing.actual_digest,sizeof(a->sha));
        snprintf(a->size,sizeof(a->size),"%jd",(intmax_t)a->existing.identity.st_size);
    }
    return vr_storage_new_stream_abort(&a->writer,error);
}

static bool prepare_ass(vr_dubbing *d,artifact *a,const char *cues,size_t length,vr_error *error) {
    vr_db_result *row=NULL;
    if (!vr_db_query_params(d->db,"SELECT render_spec#>>'{request,ass_key}' FROM render_executions"
        " WHERE job_id=$1::uuid AND runtime_engine='rust-v2'",1,d->params,&row,error)) return false;
    if (vr_db_result_rows(row)) {
        const char *key=vr_db_result_value(row,0,0,NULL);
        char old[128];snprintf(old,sizeof(old),"v2/dubbing/%s/%s/aligned.ass",d->lease.task_id,d->lease.job_id);
        bool valid=key&&(!strcmp(key,old)||!strcmp(key,a->key));
        if (valid) strcpy(a->key,key);
        vr_db_result_free(row);
        if (!valid) vr_error_set(error,VR_ERROR_CONFLICT,"invalid frozen P2 ASS identity");
        return valid&&prove(d,a,error);
    }
    vr_db_result_free(row);
    char *script=NULL;
    size_t bytes;
    bool ok=vr_subtitle_cues_ass(cues,length,d->dimensions,d->scales[0],100,false,&script,&bytes,error)&&
        vr_storage_new_stream_begin(d->config->storage_root,a->key,&a->writer,error)&&
        vr_storage_new_stream_write(a->writer,script,bytes,error)&&prove(d,a,error);
    free(script);return ok;
}

static bool prepare(vr_dubbing *d,yyjson_val *result,artifact out[],vr_error *error) {
    static const char *const names[]={"mixed.m4a","voice.wav","aligned.srt","aligned-layout-v2.ass"};
    static const char *const fields[]={"mixed_audio","voice_audio","aligned_srt"};
    for (int i=0;i<OUTPUTS;++i)
        snprintf(out[i].key,sizeof(out[i].key),"v2/dubbing/%s/%s/%s",d->lease.task_id,d->lease.job_id,names[i]);
    int fd=-1;
    char *raw=NULL,*cues=NULL;
    bool ok=false;
    for (int i=0;i<=SRT;++i) {
        uint64_t size;
        vr_render_asset *local=d->remote?NULL:&out[i].existing;
        fd=inside(d,result,fields[i],&size,local,error);
        if (fd<0) goto done;
        if (!size||(i==SRT&&size>16U*1024U*1024U)) {
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"empty audio or invalid aligned SRT size");goto done;
        }
        /* Local continuations reopen runtime files on a later lease. Bind the
         * bytes probed here, then recheck their identities under the job lock. */
        if (local) {
            uint64_t bytes;
            if (fstat(fd,&local->identity)!=0) {
                vr_error_set(error,VR_ERROR_INTERNAL,"cannot stat local YouDub artifact");goto done;
            }
            if (!vr_storage_fd_sha256_controlled(fd,out[i].sha,&bytes,vr_dub_guard,d,error)) goto done;
            if (bytes!=size) {vr_error_set(error,VR_ERROR_CONFLICT,"YouDub artifact size changed");goto done;}
        }
        /* Validate the exact staged bytes. ASS must use the same SRT. */
        if (d->remote&&!copy_file(d,fd,size,&out[i],error)) goto done;
        int source=d->remote?vr_storage_new_stream_fd(out[i].writer):fd;
        if (i!=SRT) {
            if (!vr_dub_probe_audio(d,source,error)) goto done;
        } else {
            size_t length;
            raw=malloc((size_t)size);
            if (!raw||pread(source,raw,(size_t)size,0)!=(ssize_t)size) {
                vr_error_set(error,VR_ERROR_INTERNAL,"cannot read aligned SRT");goto done;
            }
            if (!vr_subtitle_parse_srt(raw,(size_t)size,&cues,&length,error)) goto done;
            if (length<=2) {vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"aligned SRT has no cues");goto done;}
            if (d->remote&&!prepare_ass(d,&out[ASS],cues,length,error)) goto done;
        }
        close(fd);fd=-1;
        if (d->remote&&!prove(d,&out[i],error)) goto done;
    }
    ok=true;
done:
    if (fd>=0) close(fd);
    free(raw);free(cues);return ok;
}

/* Only the two audio files become task assets. Registering aligned SRT or
 * ASS there would make them candidates for the next P1 or TTS source. */
static bool register_object(vr_dubbing *d,vr_db_transaction *tx,const char *role,const char *key,
    const char *sha,const char *size,vr_error *error) {
    if (!strcmp(role,"dubbing_audio"))
        return vr_register_workflow_asset(tx,&d->lease,role,key,sha,strtoull(size,NULL,10),error);
    return vr_dub_one(tx,
        "WITH obj AS (INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days') ON CONFLICT(storage_key) DO UPDATE"
        " SET retain_until=GREATEST(storage_objects.retain_until,EXCLUDED.retain_until)"
        " WHERE storage_objects.state='live' AND storage_objects.checksum_sha256=$2 AND storage_objects.size_bytes=$3::bigint"
        " RETURNING storage_key),ref AS (INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " SELECT storage_key,'workflow',$4::uuid,$5 FROM obj ON CONFLICT DO NOTHING) SELECT storage_key FROM obj",5,
        (const char *[]){key,sha,size,d->lease.workflow_id,role},error);
}

static bool enqueue(vr_dubbing *d,vr_db_transaction *tx,artifact a[],vr_error *error) {
    if (!register_object(d,tx,"input",d->video.key,d->video.digest,d->video_size,error)||
        !register_object(d,tx,"source_srt",d->srt.key,d->srt.digest,d->srt_size,error)) return false;
    static const char *const roles[]={"dubbing_audio","dubbing_audio","dubbing_aligned_srt","dubbing_ass"};
    for (int i=0;i<OUTPUTS;++i) {
        if (a[i].writer) {
            if (!vr_storage_new_stream_publish(&a[i].writer,&a[i].installed,NULL,error)) return false;
        } else if (!vr_render_asset_unchanged(d->config,&a[i].existing,error)) return false;
        if (!register_object(d,tx,roles[i],a[i].key,a[i].sha,a[i].size,error)) return false;
    }
    const char *p[]={d->ticket,d->lease.job_id,d->lease.task_id,d->lease.workflow_id,d->native,
        d->video.key,d->video.digest,d->video_size,a[MIXED].key,a[MIXED].sha,a[MIXED].size,
        a[ASS].key,a[ASS].sha,a[ASS].size,a[SRT].key,a[SRT].sha,a[SRT].size,
        d->srt.key,d->srt.digest,a[VOICE].key,a[VOICE].sha,d->profile.json};
    /* Preserve an already queued immutable dispatch across worker restarts,
     * including the original renderer profile if settings have changed. */
    return vr_dub_one(tx,
        "WITH media(idx,role,key,sha,bytes) AS (VALUES (1,'input',$6::text,$7::text,$8::bigint),"
        " (2,'audio',$9::text,$10::text,$11::bigint),(3,'ass',$12::text,$13::text,$14::bigint),"
        " (4,'srt',$15::text,$16::text,$17::bigint)),spec AS (SELECT jsonb_build_object("
        " 'schema_version',1,'render_job_id',$2::uuid,'task_id',$3::uuid,'mode','dub_burn_in',"
        " 'request',jsonb_build_object('runtime_profile',false,'burn_in',true,'soft_sub',false,"
        " 'input_key',$6,'audio_key',$9,'srt_key',$15,'ass_key',$12,'dubbing_source_srt_key',$18::text,"
        " 'dubbing_source_srt_sha256',$19::text,'dubbing_model_job_id',$5::uuid,'voice_key',$20::text,"
        " 'voice_sha256',$21::text,'render',$22::jsonb||'{\"burn_in\":true,\"soft_sub\":false}'::jsonb),"
        " 'artifacts',jsonb_agg(jsonb_build_object('role',role,'storage_key',key,'sha256',sha,'size_bytes',bytes,"
        " 'download_url','/render-workers/v1/executions/'||$1::uuid::text||'/artifacts/'||role) ORDER BY idx)) body FROM media),"
        " inserted AS (INSERT INTO render_executions(id,job_id,task_id,workflow_id,state,attempt,runtime_engine,mode,render_spec)"
        " SELECT $1::uuid,$2::uuid,$3::uuid,$4::uuid,'queued',0,'rust-v2','dub_burn_in',body FROM spec"
        " ON CONFLICT(job_id) WHERE runtime_engine='rust-v2' DO NOTHING RETURNING id),"
        " prior AS (SELECT e.id FROM render_executions e,spec WHERE e.job_id=$2::uuid AND e.runtime_engine='rust-v2'"
        " AND e.id=$1::uuid AND e.task_id=$3::uuid AND e.workflow_id=$4::uuid AND e.mode='dub_burn_in' AND e.state='queued'"
        " AND e.render_spec#-'{request,render}'=spec.body#-'{request,render}' FOR UPDATE OF e)"
        " SELECT id FROM inserted UNION ALL SELECT id FROM prior",22,p,error);
}

static bool settle(vr_dubbing *d,vr_db_transaction *tx,const artifact a[],vr_error *error) {
    if (!d->remote) {
        vr_config runtime={.storage_root=d->config->youdub_runtime};
        for (int i=MIXED;i<=SRT;++i)
            if (!vr_render_asset_unchanged(&runtime,&a[i].existing,error)) return false;
        return vr_dub_one(tx,
        "WITH ready AS (UPDATE operation_inbox SET status='pending',lease_token=NULL,lease_owner=NULL,lease_until=NULL,"
        " attempt_count=GREATEST(0,attempt_count-1),available_at=now(),updated_at=now(),result_json=COALESCE(result_json,'{}')"
        " ||jsonb_build_object('local_render_ready',true,'estimated_render_seconds',1,'local_render_ready_at',now(),"
        " 'local_render_sha256',jsonb_build_object('mixed',$6::text,'voice',$7::text,'aligned',$8::text))"
        " WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid AND lease_token=$4::uuid AND generation=$5::int"
        " AND stage='dubbing' AND runtime_engine='rust-v2' AND status='running' AND lease_until>clock_timestamp()"
        " AND NOT COALESCE(result_json->'local_render_ready'='true',false) AND " DUB_UNPAUSED
        " AND NOT EXISTS(SELECT 1 FROM render_executions WHERE job_id=$1::uuid AND runtime_engine='rust-v2')"
        " RETURNING id,workflow_id) INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.local_render_ready',jsonb_build_object('estimated_seconds',1)"
        " FROM ready RETURNING id",8,
        (const char *[]){d->params[0],d->params[1],d->params[2],d->params[3],d->params[4],
                         a[MIXED].sha,a[VOICE].sha,a[SRT].sha},error);
    }
    return vr_dub_one(tx,
        "WITH waiting AS (UPDATE vr2_jobs SET state='awaiting',external_ticket=$6,lease_token=NULL,lease_until=NULL,"
        " updated_at=now() WHERE " DUB_LEASE " AND " DUB_UNPAUSED " AND external_ticket IS NULL RETURNING id,workflow_id)"
        " INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) SELECT gen_random_uuid(),workflow_id,id,"
        " 'job.awaiting',jsonb_build_object('ticket',$6::text) FROM waiting RETURNING id",6,
        (const char *[]){d->params[0],d->params[1],d->params[2],d->params[3],d->params[4],d->ticket},error);
}

bool vr_dub_handoff(vr_dubbing *d,yyjson_val *result,vr_error *error) {
    artifact a[OUTPUTS]={0};
    for (int i=0;i<OUTPUTS;++i) a[i].existing.fd=-1;
    vr_db_transaction *tx=NULL;
    bool ok=false,keep=false;
    char *pin=NULL;
    size_t length;
    if (!vr_dub_renew(d,error)||!prepare(d,result,a,error)||!vr_dub_renew(d,error)||
        !vr_db_transaction_begin(d->db,&tx,error)||!vr_dub_lock(d,tx,error)||
        !vr_storage_read_file(d->config->youdub_runtime,d->pin_key,65536,&pin,&length,error)) goto done;
    if (length!=strlen(d->pin)||memcmp(pin,d->pin,length)) {
        vr_error_set(error,VR_ERROR_CONFLICT,"YouDub source pin changed during inference");goto done;
    }
    if ((d->remote&&!enqueue(d,tx,a,error))||!settle(d,tx,a,error)) goto done;
    /* COMMIT may succeed even when its reply is lost. Never unlink on an
     * ambiguous outcome. Replay will compare content before adopting it. */
    keep=true;ok=vr_db_transaction_commit(tx,error);tx=NULL;
done:
    if (tx&&!vr_db_transaction_rollback_checked(tx)) keep=true;
    for (int i=0;i<OUTPUTS;++i) {
        if (a[i].existing.fd>=0) close(a[i].existing.fd);
        vr_storage_new_stream_abort(&a[i].writer,NULL);
        vr_storage_new_file_finish(a[i].installed,keep,NULL);
    }
    free(pin);return ok;
}
