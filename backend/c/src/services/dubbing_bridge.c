#define _GNU_SOURCE
#include "dubbing_private.h"
#include "videoroll/dubbing_progress_projection.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

static void poll_progress(vr_dubbing *d);

/* Only the exact status protocol's exit code AND stderr permit creation. */
static bool run(vr_dubbing *d,const char *const argv[],int input,unsigned timeout,
    bool monitor,bool *missing,yyjson_doc **response,vr_error *error) {
    if (!vr_dub_guard(d,error)) return false;
    const char *runtime=d->config->youdub_runtime;
    char *env_root=NULL;
    if (asprintf(&env_root,"VIDEOROLL_YOUDUB_RUNTIME=%s",runtime)<0) {
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"bridge environment");return false;
    }
    char *env[]={env_root,"VIDEOROLL_YOUDUB_STATUS_PROTOCOL=2","VIDEOROLL_YOUDUB_RESIDENT=0",
        "PATH=/usr/local/bin:/usr/bin:/bin","LANG=C.UTF-8",NULL};
    int pipes[2][2]={{-1,-1},{-1,-1}},status=0;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    bool have_actions=false,have_attr=false,ok=false;
    pid_t pid=-1;
    size_t used[2]={0,0};
    char *buffers[2]={malloc(1024*1024+1),malloc(8193)};
    const size_t cap[]={1024*1024,8192};
    if (!buffers[0]||!buffers[1]||posix_spawn_file_actions_init(&actions)) goto done;
    have_actions=true;
    if (posix_spawnattr_init(&attr)) goto done;
    have_attr=true;
    if (posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP)||posix_spawnattr_setpgroup(&attr,0)||
        (input>=0?posix_spawn_file_actions_adddup2(&actions,input,0):
            posix_spawn_file_actions_addopen(&actions,0,"/dev/null",O_RDONLY,0))) goto done;
    for (int i=0;i<2;++i) {
        if (pipe2(pipes[i],O_CLOEXEC)||fcntl(pipes[i][0],F_SETFL,O_NONBLOCK)<0||
            posix_spawn_file_actions_adddup2(&actions,pipes[i][1],i+1)) goto done;
    }
    if (posix_spawn_file_actions_addclosefrom_np(&actions,3)||
        posix_spawnp(&pid,argv[0],&actions,&attr,(char *const *)argv,env)) {pid=-1;goto done;}
    struct pollfd fds[2];
    for (int i=0;i<2;++i) {
        close(pipes[i][1]);pipes[i][1]=-1;
        fds[i]=(struct pollfd){.fd=pipes[i][0],.events=POLLIN};
    }
    time_t start=d->heartbeat,next=start;
    bool exited=false;
    while (true) {
        if (!vr_dub_guard(d,error)) goto done;
        if (d->heartbeat-start>=timeout) {vr_error_set(error,VR_ERROR_UNAVAILABLE,"dubbing subprocess timeout");goto done;}
        if (monitor&&d->heartbeat>=next) {
            next=d->heartbeat+10;poll_progress(d);
            if (d->lost) {vr_error_set(error,VR_ERROR_CONFLICT,"dubbing lease lost");goto done;}
        }
        /* Keep the leader unreaped while stopping any inherited writers.
         * Otherwise a failed model process can leave the pipes open forever. */
        if (!exited) {
            siginfo_t info={0};
            if (waitid(P_PID,(id_t)pid,&info,WEXITED|WNOHANG|WNOWAIT)<0) {
                if (errno==EINTR) continue;
                if (errno==ECHILD) pid=-1;
                goto done;
            }
            if (info.si_pid==pid) {exited=true;(void)kill(-pid,SIGKILL);}
        }
        int ready=poll(fds,2,100);
        if (ready<0&&errno!=EINTR) goto done;
        for (int i=0;i<2&&ready>0;++i) {
            if (!fds[i].revents) continue;
            char chunk[8192];
            ssize_t count=read(fds[i].fd,chunk,sizeof(chunk));
            if (!count) fds[i].fd=-1;
            else if (count<0) {if (errno!=EINTR&&errno!=EAGAIN) goto done;}
            else if (!monitor) {
                if ((size_t)count>cap[i]-used[i]) goto done;
                memcpy(buffers[i]+used[i],chunk,(size_t)count);used[i]+=(size_t)count;
            }
        }
        if (fds[0].fd<0&&fds[1].fd<0) {
            pid_t waited=waitpid(pid,&status,WNOHANG);
            if (waited==pid) {pid=-1;break;}
            if (waited<0&&errno!=EINTR) {if (errno==ECHILD) pid=-1;goto done;}
        }
    }
    if (!WIFEXITED(status)) goto done;
    if (WEXITSTATUS(status)!=0) {
        static const char absent[]="VIDEOROLL_YOUDUB_TASK_NOT_FOUND";
        size_t n=used[1];
        while (n&&strchr(" \r\n\t",buffers[1][n-1])&&buffers[1][n-1]) --n;
        if (missing&&WEXITSTATUS(status)==44&&n==sizeof(absent)-1&&!memcmp(buffers[1],absent,n)) {
            *missing=true;ok=true;
        } else vr_error_set(error,VR_ERROR_UNAVAILABLE,"dubbing subprocess exited with %d",WEXITSTATUS(status));
        goto done;
    }
    if (monitor) {ok=true;goto done;}
    /* ffprobe returns a whole document. The bridge may prefix its final
     * single-line JSON object with model diagnostics. */
    size_t end=used[0];
    while (end) {
        size_t begin=end;
        if (input>=0) begin=0;
        else while (begin&&buffers[0][begin-1]!='\n') --begin;
        yyjson_doc *doc=yyjson_read(buffers[0]+begin,end-begin,0);
        if (doc&&yyjson_is_obj(yyjson_doc_get_root(doc))) {
            yyjson_doc_free(*response);*response=doc;ok=true;break;
        }
        yyjson_doc_free(doc);
        if (!begin) break;
        end=begin-1;
    }
done:
    if (pid>0) {
        (void)kill(-pid,SIGKILL);
        while (waitpid(pid,&status,0)<0&&errno==EINTR) {}
    }
    if (have_attr) posix_spawnattr_destroy(&attr);
    if (have_actions) posix_spawn_file_actions_destroy(&actions);
    for (int i=0;i<2;++i) {
        for (int j=0;j<2;++j) if (pipes[i][j]>=0) close(pipes[i][j]);
        free(buffers[i]);
    }
    free(env_root);
    if (!ok&&error->code==VR_ERROR_NONE) vr_error_set(error,VR_ERROR_UNAVAILABLE,"dubbing subprocess or response invalid");
    return ok;
}

static bool command(vr_dubbing *d,const char *mode,unsigned timeout,bool *missing,yyjson_doc **result,vr_error *error) {
    const vr_config *c=d->config;
    const char *argv[]={c->youdub_python,c->youdub_bridge,mode,"--task-id",d->native,NULL};
    if (!strcmp(mode,"--prepare")) argv[3]=NULL;
    return run(d,argv,-1,timeout,!strcmp(mode,"--run"),missing,result,error);
}

/* Telemetry is optional. Never accept a progress update from another attempt. */
static void poll_progress(vr_dubbing *d) {
    vr_error error={0};
    yyjson_doc *doc=NULL;
    char *value=NULL,*input=NULL,*projection=NULL;
    vr_db_result *row=NULL;
    if (!command(d,"--status",4,NULL,&doc,&error)) goto done;
    value=yyjson_write(doc,0,NULL);
    if (!value||asprintf(&input,"{\"attempt\":%d,\"value\":%s}",d->lease.attempts,value)<0) goto done;
    if (vr_dubbing_progress_projection(input,strlen(input),&projection,&error)!=200) goto done;
    /* The projection excludes elapsed-time counters. Do not rewrite an
     * unchanged sample, and retry it later if telemetry failed. */
    if (d->progress&&!strcmp(d->progress,projection)) goto done;
    if (vr_db_query_params(d->db,
        "WITH sample AS (SELECT $3::jsonb->'bind' b) UPDATE operation_inbox j SET result_json=COALESCE(result_json,'{}')"
        " ||jsonb_build_object('dubbing_progress',(b-'cpu_ready')||jsonb_build_object('progress',GREATEST("
        " (b->>'progress')::int,(result_json#>>'{dubbing_progress,progress}')::int)))"
        " ||CASE WHEN b->'cpu_ready'='true' THEN '{\"dubbing_cpu_ready\":true}'::jsonb ELSE '{}'::jsonb END,updated_at=now()"
        " FROM sample WHERE j.id=$1::uuid AND j.lease_token=$2::uuid AND j.status='running' AND j.stage='dubbing'"
        " AND j.attempt_count=(b->>'attempt')::int AND j.runtime_engine='rust-v2' AND j.lease_until>clock_timestamp()"
        " AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=j.workflow_id AND w.state='running') RETURNING j.id",3,
        (const char *[]){d->lease.job_id,d->lease.lease_token,projection},&row,&error)) {
        if (vr_db_result_rows(row)!=1) d->lost=true;
        else {free(d->progress);d->progress=projection;projection=NULL;}
    }
done:
    vr_db_result_free(row);free(value);free(input);free(projection);yyjson_doc_free(doc);
}

static bool status_is(yyjson_doc *doc,const char *status) {
    return yyjson_equals_str(yyjson_obj_get(yyjson_doc_get_root(doc),"status"),status);
}

static bool create_task(vr_dubbing *d,yyjson_doc **result,vr_error *error) {
    const vr_config *c=d->config;
    vr_storage_new_file *pin=NULL;
    const char *audio=getenv("VIDEOROLL_V2_YOUDUB_AUDIO_ONLY");
    if (d->remote&&(!audio||strcmp(audio,"1"))) {
        vr_error_set(error,VR_ERROR_CONFLICT,"legacy audio-only creation is not enabled");return false;
    }
    if (!d->pinned) {
        if (!vr_storage_install_new(c->youdub_runtime,d->pin_key,d->pin,strlen(d->pin),&pin,error)||
            !vr_storage_new_file_finish(pin,true,error)) return false;
    }
    char *video=NULL,*srt=NULL;
    if (asprintf(&video,"%s/%s",c->storage_root,d->video.key)<0||asprintf(&srt,"%s/%s",c->storage_root,d->srt.key)<0) {
        free(video);vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"YouDub input paths");return false;
    }
    const char *args[]={c->youdub_python,c->youdub_bridge,"--create","--task-id",d->native,"--video",video,
        "--srt",d->tts_path?d->tts_path:srt,"--direction","en-zh","--audio-only",NULL};
    bool ok=run(d,args,-1,60,false,NULL,result,error);
    free(video);free(srt);return ok;
}

/* This serial adapter must not start an on-demand model over a resident
 * process or silently substitute VoxCPM2 for a different configured TTS. */
static bool on_demand_allowed(vr_dubbing *d,vr_error *error) {
    const char *root=d->config->youdub_runtime;
    bool exists,regular,nonempty;
    if (!vr_storage_probe_leaf(root,"voxcpm-resident.sock",&exists,&regular,&nonempty,error)) return false;
    if (exists) {vr_error_set(error,VR_ERROR_CONFLICT,"YouDub resident socket exists");return false;}
    if (!vr_storage_probe_leaf(root,"videoroll-control.json",&exists,&regular,&nonempty,error)) return false;
    if (!exists) return true;
    char *raw=NULL;
    size_t size;
    if (!vr_storage_read_file(root,"videoroll-control.json",65536,&raw,&size,error)) return false;
    yyjson_doc *doc=yyjson_read(raw,size,0);
    free(raw);
    yyjson_val *control=yyjson_doc_get_root(doc);
    yyjson_val *provider=yyjson_obj_get(control,"tts_provider");
    bool ok=yyjson_is_obj(control)&&!yyjson_is_false(yyjson_obj_get(control,"enabled"))&&
        !yyjson_is_true(yyjson_obj_get(control,"resident"))&&
        (d->pinned||!provider||yyjson_equals_str(provider,"voxcpm2"));
    yyjson_doc_free(doc);
    if (!ok) vr_error_set(error,VR_ERROR_CONFLICT,"YouDub control does not allow on-demand VoxCPM2");
    return ok;
}

bool vr_dub_bridge(vr_dubbing *d,yyjson_doc **result,vr_error *error) {
    /* A render continuation may observe an existing receipt, never create,
     * prepare or restart inference (including after a lost bridge response). */
    if (d->local_ready) {
        if (!d->pinned||d->remote) {
            vr_error_set(error,VR_ERROR_CONFLICT,"local continuation lacks a local source pin");return false;
        }
        if (!vr_dub_renew(d,error)||!command(d,"--status",60,NULL,result,error)) return false;
        if (status_is(*result,"succeeded")&&yyjson_is_true(yyjson_obj_get(yyjson_doc_get_root(*result),"audio_only"))) return true;
        vr_error_set(error,VR_ERROR_CONFLICT,"completed YouDub audio no longer available");return false;
    }
    const char *root=d->config->youdub_runtime;
    int dir=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    int lock=dir<0?-1:openat(dir,".videoroll-native-gpu.lock",O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if (dir>=0) close(dir);
    if (lock<0) {vr_error_set(error,VR_ERROR_UNAVAILABLE,"YouDub GPU lock unavailable");return false;}
    bool ok=false,missing=false;
    while (flock(lock,LOCK_EX|LOCK_NB)) {
        if (errno!=EWOULDBLOCK&&errno!=EINTR) {vr_error_set(error,VR_ERROR_UNAVAILABLE,"GPU lock failed");goto done;}
        if (!vr_dub_guard(d,error)) goto done;
        usleep(200000);
    }
    if (!vr_dub_renew(d,error)||!on_demand_allowed(d,error)||
        !vr_render_asset_unchanged(d->config,&d->video,error)||!vr_render_asset_unchanged(d->config,&d->srt,error)||
        !command(d,"--prepare",60,NULL,result,error)||
        !command(d,"--status",60,&missing,result,error)) goto done;
    if (missing) {
        if (!vr_dub_renew(d,error)||!create_task(d,result,error)) goto done;
    } else if (!d->pinned) {
        vr_error_set(error,VR_ERROR_CONFLICT,"unproven historical YouDub task");goto done;
    }
    if (status_is(*result,"failed")||status_is(*result,"running")) {
        if (!vr_dub_renew(d,error)||!command(d,"--recover",60,NULL,result,error)) goto done;
    }
    if (status_is(*result,"queued")||status_is(*result,"paused")) {
        if (!vr_dub_renew(d,error)||!command(d,"--run",86400,NULL,result,error)||
            !vr_dub_renew(d,error)||!command(d,"--status",60,NULL,result,error)) goto done;
    }
    if (!status_is(*result,"succeeded")||!yyjson_is_true(yyjson_obj_get(yyjson_doc_get_root(*result),"audio_only"))) {
        vr_error_set(error,VR_ERROR_CONFLICT,"expected completed audio-only YouDub receipt");goto done;
    }
    ok=true;
done:
    close(lock);return ok;
}

bool vr_dub_probe_audio(vr_dubbing *d,int fd,vr_error *error) {
    const char *args[]={d->config->ffprobe_binary,"-v","error","-protocol_whitelist","file",
        "-format_whitelist","mov,mp4,m4a,3gp,3g2,mj2,wav,flac,mp3,aac,ogg","-show_entries",
        "format=duration:stream=codec_type","-of","json","/proc/self/fd/0",NULL};
    yyjson_doc *doc=NULL;
    if (!run(d,args,fd,20,false,NULL,&doc,error)) return false;
    yyjson_val *root=yyjson_doc_get_root(doc),*stream;
    size_t i,n;
    bool audio=false,video=false;
    yyjson_arr_foreach(yyjson_obj_get(root,"streams"),i,n,stream) {
        yyjson_val *kind=yyjson_obj_get(stream,"codec_type");
        audio|=yyjson_equals_str(kind,"audio");video|=yyjson_equals_str(kind,"video");
    }
    const char *duration=yyjson_get_str(yyjson_obj_get(yyjson_obj_get(root,"format"),"duration"));
    char *end=NULL;
    double seconds=duration?strtod(duration,&end):0;
    bool ok=audio&&!video&&seconds>0&&isfinite(seconds)&&end&&!*end;
    yyjson_doc_free(doc);
    if (!ok) vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid YouDub audio");
    return ok;
}
