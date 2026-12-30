#define _GNU_SOURCE
#include "dubbing_local.h"
#include "videoroll/download_reuse.h"
#include "videoroll/subtitle_srt_codec.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { P1, MIXED, VOICE, ALIGNED, INPUTS };
typedef struct {
    vr_render_asset src[INPUTS],existing;
    vr_db_result *p1;
    vr_storage_new_stream *stream;
    char key[128],digest[65];
    uint64_t bytes;
    bool soft;
} local_mux;

/* A pending/failed current render must never fall back to historical P1.
 * Only a dubbing-only workflow has no current render job. */
static bool p1_row(vr_dubbing *d,vr_db_transaction *tx,vr_db_result **row,vr_error *error) {
    static const char sql[]=
        "WITH p AS (SELECT id,state,result,task_id FROM vr2_jobs WHERE workflow_id=$1::uuid"
        " AND generation=$2::int AND stage='render')"
        " SELECT a.storage_key,a.sha256,a.size_bytes,a.id,p.id,p.result->>'sha256'"
        " FROM (SELECT $3::uuid task) t LEFT JOIN p ON true CROSS JOIN LATERAL ("
        " SELECT * FROM assets WHERE task_id=t.task AND kind='video_final'"
        " AND (p.id IS NULL OR storage_key=p.result->>'storage_key')"
        " ORDER BY created_at DESC,id DESC LIMIT 1) a"
        " WHERE a.sha256 IS NOT NULL AND (p.id IS NULL OR (p.state='succeeded' AND p.task_id=t.task"
        " AND COALESCE(p.result->>'sha256',a.sha256)=a.sha256))";
    const char *p[]={d->lease.workflow_id,d->generation,d->lease.task_id};
    /* Release even a one-connection pool before hashing or renewing. */
    bool own=!tx;
    if (own&&!vr_db_transaction_begin(d->db,&tx,error)) return false;
    if (!vr_db_transaction_query(tx,sql,3,p,row,error)) {
        if (own) vr_db_transaction_rollback(tx);
        return false;
    }
    if (own&&!vr_db_transaction_commit(tx,error)) return false;
    if (vr_db_result_rows(*row)==1) return true;
    vr_error_set(error,VR_ERROR_CONFLICT,"P2 requires a matching completed P1 receipt");return false;
}

static bool aligned_srt(vr_render_asset *a,vr_error *error) {
    size_t n=(size_t)a->identity.st_size,length=0;
    char *data=malloc(n),*cues=NULL;
    if (!data||pread(a->fd,data,n,0)!=(ssize_t)n) {
        free(data);vr_error_set(error,VR_ERROR_INTERNAL,"cannot read P2 subtitles");return false;
    }
    bool ok=vr_subtitle_parse_srt(data,n,&cues,&length,error);
    free(data);free(cues);
    if (ok&&length<=2) {vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"empty P2 subtitles");return false;}
    return ok;
}

static bool inputs(vr_dubbing *d,yyjson_val *result,local_mux *m,vr_error *error) {
    yyjson_doc *pin=yyjson_read(d->pin,strlen(d->pin),0);
    yyjson_val *profile=yyjson_obj_get(yyjson_doc_get_root(pin),"local_render_profile");
    yyjson_val *burn=yyjson_obj_get(profile,"burn_in"),*soft=yyjson_obj_get(profile,"soft_sub");
    bool valid=yyjson_is_bool(burn)&&yyjson_is_bool(soft);
    m->soft=yyjson_is_false(burn)&&yyjson_is_true(soft);
    yyjson_doc_free(pin);
    if (!valid) {vr_error_set(error,VR_ERROR_CONFLICT,"invalid pinned P2 profile");return false;}
    if (!p1_row(d,NULL,&m->p1,error)) return false;
    vr_render_asset *video=&m->src[P1];
    video->key=vr_db_result_value(m->p1,0,0,NULL);
    video->digest=vr_db_result_value(m->p1,0,1,NULL);
    if (!vr_render_asset_verify(d->config,video,vr_db_result_value(m->p1,0,2,NULL),false,vr_dub_guard,d,error)) return false;
    vr_config runtime={.storage_root=d->config->youdub_runtime};
    size_t prefix=strlen(runtime.storage_root);
    const char *fields[]={NULL,"mixed_audio","voice_audio","aligned_srt"};
    for (int i=MIXED;i<INPUTS;++i) {
        yyjson_val *field=yyjson_obj_get(result,fields[i]);
        const char *path=yyjson_get_str(field);
        if (!path||strlen(path)!=yyjson_get_len(field)||strncmp(path,runtime.storage_root,prefix)||path[prefix]!='/') {
            vr_error_set(error,VR_ERROR_CONFLICT,"P2 artifact outside isolated runtime");return false;
        }
        vr_render_asset *a=&m->src[i];
        a->key=path+prefix+1;
        if (i==ALIGNED) {
            uint64_t size;
            int fd=vr_storage_open_file(runtime.storage_root,a->key,&size,error);
            if (fd<0) return false;
            close(fd);
            if (size>16U*1024U*1024U) {vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"oversized P2 subtitles");return false;}
            char bytes[32];snprintf(bytes,sizeof(bytes),"%" PRIu64,size);
            if (!vr_render_asset_verify(&runtime,a,bytes,false,vr_dub_guard,d,error)||!aligned_srt(a,error)) return false;
        } else if (!vr_render_asset_verify(&runtime,a,NULL,false,vr_dub_guard,d,error)||
                   !vr_dub_probe_audio(d,a->fd,error)) return false;
    }
    return true;
}

/* Only pinned descriptors cross the process boundary. Reserve descriptors
 * above 5 before duplicating so low-numbered input fds cannot alias. */
static bool run_mux(vr_dubbing *d,int video,int extra,int target,bool soft,vr_error *error) {
    const char *args[48]={d->config->ffmpeg_binary,"-nostdin","-v","error","-y",
        "-protocol_whitelist","file","-format_whitelist","mov,mp4,m4a,3gp,3g2,mj2,matroska,webm","-i","/proc/self/fd/3",
        "-protocol_whitelist","file","-format_whitelist",soft?"srt":"mov,mp4,m4a,3gp,3g2,mj2,wav,flac,mp3,aac,ogg",
        "-i","/proc/self/fd/4","-map","0:v:0","-map",soft?"0:a:0":"1:a:0","-c:v","copy","-c:a","copy"};
    const char *mp4[]={"-movflags","+faststart","-f","mp4","/proc/self/fd/5",NULL};
    /* Bitexact suppresses random Matroska UIDs for crash-before-commit replay. */
    const char *mkv[]={"-map","1:s:0","-c:s","srt","-metadata:s:s:0","language=chi","-fflags","+bitexact",
                       "-f","matroska","/proc/self/fd/5",NULL};
    size_t at=0;while (args[at]) ++at;
    if (soft) memcpy(args+at,mkv,sizeof(mkv));else memcpy(args+at,mp4,sizeof(mp4));
    int src[]={video,extra,target},fd[]={-1,-1,-1};
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    bool have_actions=false,have_attr=false,ok=false;
    pid_t child=-1;
    struct timespec start,now;
    if (!vr_dub_guard(d,error)) return false;
    if (clock_gettime(CLOCK_MONOTONIC,&start)||posix_spawn_file_actions_init(&actions)) goto failed;
    have_actions=true;
    if (posix_spawnattr_init(&attr)) goto failed;
    have_attr=true;
    if (posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP)||posix_spawnattr_setpgroup(&attr,0)) goto failed;
    for (int i=0;i<3;++i) {
        fd[i]=fcntl(src[i],F_DUPFD_CLOEXEC,10);
        if (fd[i]<0||posix_spawn_file_actions_adddup2(&actions,fd[i],3+i)||
            posix_spawn_file_actions_addopen(&actions,i,"/dev/null",i?O_WRONLY:O_RDONLY,0)) goto failed;
    }
    char *env[]={"PATH=/usr/bin:/bin","LANG=C","LC_ALL=C",NULL};
    if (posix_spawn_file_actions_addclosefrom_np(&actions,6)||
        posix_spawnp(&child,args[0],&actions,&attr,(char *const *)args,env)) {child=-1;goto failed;}
    for (;;) {
        siginfo_t exited={0};
        if (waitid(P_PID,(id_t)child,&exited,WEXITED|WNOHANG|WNOWAIT)<0) {
            if (errno==EINTR) continue;
            if (errno==ECHILD) child=-1;
            goto failed;
        }
        if (exited.si_pid==child) {
            ok=exited.si_code==CLD_EXITED&&!exited.si_status;
            if (!ok) vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"P2 %s mux failed",soft?"subtitle":"audio");
            break;
        }
        if (!vr_dub_guard(d,error)) goto done;
        if (clock_gettime(CLOCK_MONOTONIC,&now)||now.tv_sec-start.tv_sec>=3600) goto failed;
        (void)poll(NULL,0,100);
    }
    goto done;
failed:
    vr_error_set(error,VR_ERROR_UNAVAILABLE,"P2 FFmpeg process failed or timed out");
done:
    if (child>0) {
        (void)kill(-child,SIGKILL);
        while (waitpid(child,NULL,0)<0&&errno==EINTR) {}
    }
    if (have_attr) posix_spawnattr_destroy(&attr);
    if (have_actions) posix_spawn_file_actions_destroy(&actions);
    for (int i=0;i<3;++i) if (fd[i]>=0) close(fd[i]);
    return ok;
}

static bool compose(vr_dubbing *d,local_mux *m,vr_error *error) {
    const char *root=d->config->storage_root;
    snprintf(m->key,sizeof(m->key),"v2/dubbing/%s/%s.%s",d->lease.task_id,d->lease.job_id,m->soft?"mkv":"mp4");
    if (!vr_storage_new_stream_begin(root,m->key,&m->stream,error)) return false;
    int dest=vr_storage_new_stream_fd(m->stream);
    vr_storage_new_stream *scratch=NULL;
    if (m->soft&&!vr_storage_new_stream_begin(root,m->key,&scratch,error)) return false;
    int remux=m->soft?vr_storage_new_stream_fd(scratch):dest;
    bool ok=run_mux(d,m->src[P1].fd,m->src[MIXED].fd,remux,false,error)&&
        (!m->soft||run_mux(d,remux,m->src[ALIGNED].fd,dest,true,error));
    if (!vr_storage_new_stream_abort(&scratch,ok?error:NULL)||!ok) return false;
    vr_video_probe media;
    if (!vr_probe_video_controlled(d->config->ffprobe_binary,dest,&media,vr_dub_guard,d,error)) return false;
    if (!media.has_audio||media.soft_sub!=m->soft) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid P2 audio or subtitle track");return false;
    }
    bool exists,regular,nonempty;
    if (!vr_storage_new_stream_sync(m->stream,error)||
        !vr_storage_fd_sha256_controlled(dest,m->digest,&m->bytes,vr_dub_guard,d,error)||
        !vr_storage_probe_leaf(root,m->key,&exists,&regular,&nonempty,error)) return false;
    if (!exists) return true;
    char bytes[32];snprintf(bytes,sizeof(bytes),"%" PRIu64,m->bytes);
    m->existing.key=m->key;m->existing.digest=m->digest;
    return vr_render_asset_verify(d->config,&m->existing,bytes,true,vr_dub_guard,d,error)&&
           vr_storage_new_stream_abort(&m->stream,error);
}

static bool recheck(vr_dubbing *d,vr_db_transaction *tx,local_mux *m,vr_error *error) {
    vr_db_result *row=NULL;
    if (!p1_row(d,tx,&row,error)) {vr_db_result_free(row);return false;}
    bool same=true;
    for (size_t i=0;i<vr_db_result_columns(row);++i) {
        const char *a=vr_db_result_value(row,0,i,NULL),*b=vr_db_result_value(m->p1,0,i,NULL);
        if ((a||b)&&(!a||!b||strcmp(a,b))) same=false;
    }
    vr_db_result_free(row);
    vr_config runtime={.storage_root=d->config->youdub_runtime};
    char *pin=NULL;
    size_t n;
    if (!vr_storage_read_file(runtime.storage_root,d->pin_key,65536,&pin,&n,error)) return false;
    same=same&&n==strlen(d->pin)&&!memcmp(pin,d->pin,n);
    free(pin);
    if (!same) {vr_error_set(error,VR_ERROR_CONFLICT,"P1 receipt or YouDub pin changed during P2 mux");return false;}
    for (int i=P1;i<INPUTS;++i)
        if (!vr_render_asset_unchanged(i==P1?d->config:&runtime,&m->src[i],error)) return false;
    return m->stream||vr_render_asset_unchanged(d->config,&m->existing,error);
}

static bool proof(vr_dubbing *d,vr_db_transaction *tx,local_mux *m,yyjson_val *result,vr_error *error) {
    char bytes[32];snprintf(bytes,sizeof(bytes),"%" PRIu64,m->bytes);
    yyjson_val *segments=yyjson_obj_get(result,"quality_segments");
    char *quality=segments?yyjson_val_write(segments,0,NULL):NULL;
    if (segments&&!quality) {vr_error_set(error,VR_ERROR_INTERNAL,"cannot encode quality segments");return false;}
    const char *p[]={d->params[0],d->params[1],d->params[2],d->params[3],d->params[4],
        d->video.key,d->srt.key,m->key,d->native,m->digest,bytes,m->soft?"true":"false",quality,
        m->src[P1].actual_digest,m->src[MIXED].actual_digest,m->src[VOICE].actual_digest,m->src[ALIGNED].actual_digest,d->pin};
    vr_db_result *row=NULL;
    bool ok=vr_db_transaction_query(tx,
        "UPDATE operation_inbox SET dubbing_source_video_key=$6,dubbing_source_srt_key=$7,"
        " dubbing_output_video_key=$8,dubbing_model_job_id=$9::uuid,dubbing_model_status='succeeded',"
        " dubbing_run_created_at=now(),updated_at=now() WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid"
        " AND lease_token=$4::uuid AND generation=$5::int AND lease_until>clock_timestamp() AND status='running'"
        " AND stage='dubbing' AND runtime_engine='rust-v2' AND result_json->'local_render_ready'='true'::jsonb"
        /* Only legacy handoffs lack the key. Reject null or partial evidence. */
        " AND (NOT (result_json ? 'local_render_sha256') OR result_json->'local_render_sha256'="
        " jsonb_build_object('mixed',$15::text,'voice',$16::text,'aligned',$17::text))"
        " AND dubbing_model_status IS NULL AND external_ticket IS NULL AND " DUB_UNPAUSED
        " AND NOT EXISTS(SELECT 1 FROM render_executions WHERE job_id=$1::uuid AND runtime_engine='rust-v2')"
        " RETURNING jsonb_build_object('native_id',$9::uuid,'video_key',$8::text,'engine','youdub',"
        " 'result',jsonb_build_object('storage_key',$8::text,'sha256',$10::text,'size_bytes',$11::bigint),"
        " 'quality_segments',$13::jsonb,'render_metrics',jsonb_build_object('encoder','copy','audio_mode','copy',"
        " 'source_video_copied_before_render',true,'p1_video_reused',true,'render_location','local',"
        " 'pipeline',CASE WHEN $12::boolean THEN 'soft_sub_mkv' ELSE 'audio_remux' END)"
        " ||CASE WHEN $12::boolean THEN jsonb_build_object('subtitle_overlay_mode','soft_sub') ELSE '{}'::jsonb END,"
        " 'local_render_identity',jsonb_build_object('schema',2,'p1_video',$14::text,'mixed',$15::text,"
        " 'voice',$16::text,'aligned',$17::text,'profile',$18::jsonb->'local_render_profile',"
        " 'font_scale',$18::jsonb->'local_font_scale'))",18,p,&row,error);
    free(quality);
    if (ok&&vr_db_result_rows(row)!=1) {
        vr_error_set(error,VR_ERROR_CONFLICT,"P2 handoff changed, lease lost or proof already exists");ok=false;
    }
    if (ok) ok=vr_dub_local_finish(d,tx,vr_db_result_value(row,0,0,NULL),error);
    vr_db_result_free(row);return ok;
}

bool vr_dub_local(vr_dubbing *d,yyjson_val *result,vr_error *error) {
    if (!d->local_ready||!d->pinned||d->remote||!d->pin||!d->config->ffmpeg_binary||
        !yyjson_is_true(yyjson_obj_get(result,"audio_only"))||!yyjson_equals_str(yyjson_obj_get(result,"status"),"succeeded")) {
        vr_error_set(error,VR_ERROR_CONFLICT,"local P2 requires pinned completed audio-only evidence");return false;
    }
    local_mux m={.existing.fd=-1};
    for (int i=P1;i<INPUTS;++i) m.src[i].fd=-1;
    vr_db_transaction *tx=NULL;
    vr_storage_new_file *installed=NULL;
    bool keep=false,ok=false;
    if (!vr_dub_renew(d,error)||!inputs(d,result,&m,error)||!compose(d,&m,error)||!vr_dub_renew(d,error)||
        !vr_db_transaction_begin(d->db,&tx,error)||!vr_dub_lock(d,tx,error)||!recheck(d,tx,&m,error)||
        !vr_register_workflow_asset(tx,&d->lease,"video_dubbed",m.key,m.digest,m.bytes,error)||
        (m.stream&&!vr_storage_new_stream_publish(&m.stream,&installed,NULL,error))||!proof(d,tx,&m,result,error)) goto done;
    /* A lost commit reply is not evidence that the transaction rolled back. */
    keep=true;ok=vr_db_transaction_commit(tx,error);tx=NULL;
done:
    if (tx&&!vr_db_transaction_rollback_checked(tx)) keep=true;
    vr_storage_new_file_finish(installed,keep,NULL);
    vr_storage_new_stream_abort(&m.stream,NULL);
    if (m.existing.fd>=0) close(m.existing.fd);
    for (int i=P1;i<INPUTS;++i) if (m.src[i].fd>=0) close(m.src[i].fd);
    vr_db_result_free(m.p1);return ok;
}
