#define _GNU_SOURCE
#include "subtitle_asr_paths.h"
#include "subtitle_asr_worker.h"
#include "local_render.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static bool retry_delay(vr_subtitle_execution *s,unsigned units,vr_error *error){
    for(unsigned i=0;i<units;++i){
        struct timespec rest={.tv_nsec=100000000L};
        while(nanosleep(&rest,&rest)<0&&errno==EINTR){}
        if(!vr_subtitle_guard(s,error))return false;
    }
    return true;
}

typedef struct {vr_subtitle_execution *s;const char *path;} vad_context;
static bool optional_vad(vr_subtitle_execution *s,const char *path,vr_asr_operation operation,yyjson_doc **vad,vr_error *e){
    vr_error ignored={0};
    if(!vr_asr_infer(s,path,operation,vad,&ignored)&&(s->stale||s->paused||s->db_failed||ignored.code==VR_ERROR_LOCK_BUSY)){
        *e=ignored;return false;
    }
    return true;
}

static bool timing_vad(void *context,yyjson_doc **vad,vr_error *e){
    const vad_context *ctx=context;
    return optional_vad(ctx->s,ctx->path,VR_ASR_TIMING,vad,e);
}

static bool run_request(vr_subtitle_execution *s,int fd,uint64_t size,const char *path,unsigned index,unsigned windows,
    yyjson_doc **reply,bool timing,vr_error *e){
    vr_external_whisper *p=&s->profile.provider;
    bool groq=p->backend==VR_ASR_GROQ;
    if(groq&&timing&&!yyjson_is_false(yyjson_obj_get(p->options,"groq_vad_enabled"))){
        yyjson_doc *screen=NULL;
        if(!optional_vad(s,path,VR_ASR_SCREEN,&screen,e))return false;
        yyjson_val *v=yyjson_doc_get_root(screen),*spans=yyjson_obj_get(v,"spans");
        bool silent=yyjson_is_true(yyjson_obj_get(v,"available"))&&yyjson_is_arr(spans)&&!yyjson_arr_size(spans);
        yyjson_doc_free(screen);
        if(silent){
            const char empty[]="{\"segments\":[]}";
            *reply=yyjson_read(empty,sizeof(empty)-1,0);return *reply!=NULL;
        }
    }
    unsigned attempts=(groq||p->backend==VR_ASR_CUDA)?1U:3U;
    for(unsigned attempt=0;attempt<attempts;attempt++){
        if(!vr_subtitle_check(s,true,e))return false;
        if(vr_asr_is_local(p)?vr_asr_infer(s,path,VR_ASR_TRANSCRIBE,reply,e):
            vr_external_whisper_request(s->config,s->db,s->lease.task_id,p,fd,size,vr_subtitle_guard,s,reply,e))break;
        if(attempt+1==attempts||s->paused||s->stale||s->db_failed||e->code!=VR_ERROR_UNAVAILABLE)return false;
        vr_subtitle_log_window(s,VR_SUBTITLE_LOG_ASR_RETRY,index+1U,windows);
        if(!retry_delay(s,10U<<attempt,e))return false;
        vr_error_clear(e);
    }
    return true;
}

/* The CUDA bridge keys its micro-batch journal by the WAV name. Reuse a
 * stable name across lease changes. Verify any crash survivor against the
 * freshly extracted audio before passing it to the CUDA bridge. */
static bool publish_window(vr_subtitle_execution *s,const char *key,vr_storage_new_stream **stream,
    vr_storage_new_file **file,int *fd,vr_error *e){
    bool cuda=s->profile.provider.backend==VR_ASR_CUDA;
    char expected[65],actual[65];uint64_t n,m;
    if(cuda&&!vr_storage_fd_sha256_controlled(vr_storage_new_stream_fd(*stream),expected,&n,vr_subtitle_guard,s,e))return false;
    if(vr_storage_new_stream_publish(stream,file,fd,e))return true;
    if(!cuda||e->code!=VR_ERROR_CONFLICT)return false;
    *fd=vr_storage_open_file(s->config->storage_root,key,&m,e);
    if(*fd<0||n!=m||!vr_storage_fd_sha256_controlled(*fd,actual,&m,vr_subtitle_guard,s,e)||strcmp(expected,actual)){
        if(!s->stale&&!s->paused&&!s->db_failed)vr_error_set(e,VR_ERROR_CONFLICT,"CUDA window content changed");
        return false;
    }
    vr_error_clear(e);return true;
}

static void clear_journal(vr_subtitle_execution *s,unsigned index,const char *fingerprint){
    const char *dirs[]={"v2","sub",s->lease.task_id,s->lease.job_id,"work"};
    int fd=open(s->config->storage_root,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    for(size_t i=0;fd>=0&&i<sizeof(dirs)/sizeof(*dirs);i++){
        int next=openat(fd,dirs[i],O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        close(fd);fd=next;
    }
    if(fd<0)return;
    char name[128];struct stat st;
    snprintf(name,sizeof(name),"input-%05u-%s.wav.cuda-batches.json",index,fingerprint);
    if(!fstatat(fd,name,&st,AT_SYMLINK_NOFOLLOW)&&S_ISREG(st.st_mode)&&st.st_nlink==1&&st.st_uid==geteuid())
        (void)unlinkat(fd,name,0);
    close(fd);
}
static bool run_window(vr_subtitle_execution *s,int wav,uint64_t size,const char *audio,
    unsigned index,unsigned windows,double seconds,const char *fingerprint,char **bytes,size_t *length,vr_error *e){
    vr_external_whisper *p=&s->profile.provider;
    vr_storage_new_stream *stream=NULL;vr_storage_new_file *file=NULL;
    int fd=-1;bool ok=false;
    yyjson_doc *reply=NULL;
    char key[196],path[PATH_MAX];
    if(p->backend!=VR_ASR_EXTERNAL){
        bool flac=p->backend==VR_ASR_GROQ||p->backend==VR_ASR_GENERIC;
        snprintf(key,sizeof(key),"v2/sub/%s/%s/work/input-%05u-%s.%s",s->lease.task_id,s->lease.job_id,index,
            p->backend==VR_ASR_CUDA?fingerprint:s->lease.lease_token,flac?"flac":"wav");
        const char *root=s->config->storage_root;
        if(snprintf(path,sizeof(path),"%s/%s",root,key)>=(int)sizeof(path)){
            vr_error_set(e,VR_ERROR_INVALID_CONFIGURATION,"ASR work path too long");goto done;
        }
        if(!vr_storage_new_stream_begin(root,key,&stream,e)||
           !vr_extract_asr_window(s->config,wav,vr_storage_new_stream_fd(stream),p->start,seconds,flac,vr_subtitle_guard,s,e)||
           !vr_storage_new_stream_sync(stream,e)||!publish_window(s,key,&stream,&file,&fd,e))goto done;
        struct stat st;
        if(fstat(fd,&st)||st.st_size<=0){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"empty ASR audio window");goto done;}
        size=(uint64_t)st.st_size;audio=path;
    }
    bool timing=vr_asr_vad_enabled()&&p->backend!=VR_ASR_CUDA;
    if(!run_request(s,fd>=0?fd:wav,size,audio,index,windows,&reply,timing,e))goto done;
    vad_context ctx={s,audio};
    ok=vr_external_transcript_checkpoint(yyjson_doc_get_root(reply),p,seconds,fingerprint,
        timing?timing_vad:NULL,&ctx,bytes,length,e);
done:
    yyjson_doc_free(reply);
    if(fd>=0)close(fd);
    vr_error cleanup={0};
    if(stream)(void)vr_storage_new_stream_abort(&stream,&cleanup);
    if(file&&!vr_storage_new_file_finish(file,false,&cleanup)&&ok){*e=cleanup;ok=false;}
    return ok;
}

static bool process_window(vr_subtitle_execution *s,int wav,uint64_t size,const char *audio,
    unsigned index,unsigned windows,double seconds,const char *fingerprint,const char *legacy,vr_asr_timeline *timeline,vr_error *e){
    char key[144],*bytes=NULL;size_t length=0;
    snprintf(key,sizeof(key),"v2/sub/%s/%s/work/asr-%05u.json",s->lease.task_id,s->lease.job_id,index);
    vr_external_whisper *p=&s->profile.provider;
    vr_error cached={0};
    if(vr_storage_read_file(s->config->storage_root,key,VR_SUBTITLE_CHECKPOINT_LIMIT,&bytes,&length,&cached)){
        yyjson_doc *doc=yyjson_read(bytes,length,0);
        yyjson_val *hash=yyjson_obj_get(yyjson_doc_get_root(doc),"fingerprint");
        bool migrate=legacy&&yyjson_is_str(hash)&&yyjson_get_len(hash)==64&&!memcmp(yyjson_get_str(hash),legacy,64);
        if(migrate)yyjson_set_str(hash,fingerprint);
        bool hit=doc&&vr_asr_timeline_append(timeline,yyjson_doc_get_root(doc),p,seconds,fingerprint,&cached);
        free(bytes);bytes=NULL;length=0;
        if(hit&&migrate)bytes=yyjson_write(doc,0,&length);
        yyjson_doc_free(doc);
        if(hit){
            vr_subtitle_log_window(s,VR_SUBTITLE_LOG_ASR_REUSED,index+1U,windows);
            if(migrate&&!bytes){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"ASR checkpoint upgrade failed");return false;}
            bool saved=vr_subtitle_save_checkpoint(s,key,bytes,length,e);
            free(bytes);if(!saved)return false;
            if(p->backend==VR_ASR_CUDA)clear_journal(s,index,fingerprint);
            return true;
        }
        if(cached.code!=VR_ERROR_NONE&&cached.code!=VR_ERROR_INVALID_ARGUMENT){*e=cached;return false;}
    }
    vr_subtitle_log_window(s,VR_SUBTITLE_LOG_ASR,index+1U,windows);
    bool ok=run_window(s,wav,size,audio,index,windows,seconds,fingerprint,&bytes,&length,e);
    if(ok){
        yyjson_doc *doc=yyjson_read(bytes,length,0);
        ok=doc&&vr_asr_timeline_append(timeline,yyjson_doc_get_root(doc),p,seconds,fingerprint,e)&&
            vr_subtitle_save_checkpoint(s,key,bytes,length,e);
        yyjson_doc_free(doc);
    }
    if(ok&&p->backend==VR_ASR_CUDA)clear_journal(s,index,fingerprint);
    free(bytes);return ok;
}

static bool run_windows(vr_subtitle_execution *s,int *lease,int wav,uint64_t size,double duration,
    vr_asr_overlap_cue **rows,size_t *count,char **language,vr_error *e){
    vr_external_whisper *p=&s->profile.provider;
    if(!isfinite(duration)||duration<=0||duration>48*3600){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"ASR duration invalid or exceeds 48 hours");return false;
    }
    char audio[PATH_MAX],link[64],fingerprint[65];
    snprintf(link,sizeof(link),"/proc/self/fd/%d",wav);
    ssize_t n=readlink(link,audio,sizeof(audio));
    if(n<=0||(size_t)n>=sizeof(audio)){vr_error_set(e,VR_ERROR_INTERNAL,"ASR audio path unavailable");return false;}
    audio[n]=0;
    if(vr_asr_is_local(p)&&(!vr_asr_local_prepare(s,wav,audio,lease,e)||!vr_subtitle_record_assignment(s,e)))return false;
    p->total=duration;
    if(!p->window)p->window=duration;
    double stride=p->window-p->overlap;
    if(stride<=0||!vr_external_transcript_fingerprint(p,s->profile.raw.digest,duration,fingerprint,e))return false;
    char legacy[65];
    if(p->backend==VR_ASR_OV&&!vr_asr_legacy_fingerprint(p,s->profile.raw.digest,duration,legacy,e))return false;
    unsigned windows=1U+(unsigned)ceil(fmax(duration-p->window,0.0)/stride);
    vr_asr_timeline timeline={0};bool ok=true;
    for(unsigned i=0;ok&&i<windows;i++){
        p->start=i*stride;
        double seconds=fmin(p->window,duration-p->start);
        s->window_progress=20U+(unsigned)(35.0*fmin(p->start+seconds,duration)/duration);
        ok=vr_subtitle_check(s,true,e)&&process_window(s,wav,size,audio,i,windows,seconds,fingerprint,
            p->backend==VR_ASR_OV?legacy:NULL,&timeline,e);
    }
    if(ok)ok=vr_asr_timeline_finish(&timeline,p,rows,count,language,e);
    vr_asr_timeline_clear(&timeline);return ok;
}

bool vr_asr_windows(vr_subtitle_execution *s,int wav,uint64_t size,double duration,
    vr_asr_overlap_cue **rows,size_t *count,char **language,vr_error *e){
    int lease=-1;
    bool ok=run_windows(s,&lease,wav,size,duration,rows,count,language,e);
    if(lease>=0)close(lease);
    return ok;
}
