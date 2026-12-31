#define _GNU_SOURCE
#include "local_render.h"
#include "render_admission.h"
#include "render_event_cache_plan.h"
#include "render_cache_storage.h"
#include "videoroll/crypto.h"
#include "videoroll/download_reuse.h"
#include "videoroll/json.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static double monotonic(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC,&ts)==0?(double)ts.tv_sec+(double)ts.tv_nsec/1e9:0.0;
}

static double progress_number(const char *v) {
    char *end;
    double n=strtod(v,&end);
    return end!=v&&(*end=='\0'||(*end=='x'&&!end[1]))&&isfinite(n)&&n>0.0?n:0.0;
}

static void progress_line(char *line,vr_local_render_progress *p,vr_local_render_report report,void *context) {
    char *value=strchr(line,'=');
    if (!value) return;
    *value++='\0';
    if (!strcmp(line,"frame")) p->frame=strtoll(value,NULL,10);
    else if (!strcmp(line,"fps")) p->fps=progress_number(value);
    else if (!strcmp(line,"speed")) p->speed=progress_number(value);
    else if (!strcmp(line,"out_time_us")) p->seconds=progress_number(value)/1e6;
    else if (report&&!strcmp(line,"progress")) report(context,p);
}

/* Open file descriptors are the only media paths visible to the child.
 * The process group is reaped before releasing the attempt's private output. */
static bool run_encoder(const char *binary,char *const args[],int raw,int sub,int target,int device,int cache,
    vr_local_render_progress *progress,vr_storage_digest_guard guard,vr_local_render_report report,
    void *context,vr_error *error) {
    enum { RAW=3,SUB=4,TARGET=5,DEVICE=6,CACHE=7 };
    int media[]={raw,sub,target,device,cache},fd[]={-1,-1,-1,-1,-1};
    int out[]={-1,-1},err[]={-1,-1};
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    bool have_actions=false,have_attr=false,okay=false;
    int cause=0,status=0;
    pid_t child=-1;
    for (size_t i=0;i<sizeof(fd)/sizeof(*fd);++i) {
        if (media[i]<0) continue;
        fd[i]=fcntl(media[i],F_DUPFD_CLOEXEC,10);
        if (fd[i]<0) {cause=errno;goto done;}
    }
    if (pipe2(out,O_CLOEXEC)!=0||pipe2(err,O_CLOEXEC)!=0||
        fcntl(out[0],F_SETFL,O_NONBLOCK)!=0||fcntl(err[0],F_SETFL,O_NONBLOCK)!=0) {cause=errno;goto done;}
    /* Duplicate the pipe writers above the child descriptor range. This
     * also handles callers whose descriptors 0 through 5 are closed. */
    for (size_t i=0;i<2U;++i) {
        int *end=i?&err[1]:&out[1];
        int high=fcntl(*end,F_DUPFD_CLOEXEC,10);
        if (high<0) {cause=errno;goto done;}
        close(*end);*end=high;
    }
    if ((cause=posix_spawn_file_actions_init(&actions))!=0) goto done;
    have_actions=true;
    if ((cause=posix_spawnattr_init(&attr))!=0) goto done;
    have_attr=true;
    sigset_t empty;
    sigemptyset(&empty);
    if ((cause=posix_spawnattr_setsigmask(&attr,&empty))!=0||
        (cause=posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP|POSIX_SPAWN_SETSIGMASK))!=0||
        (cause=posix_spawnattr_setpgroup(&attr,0))!=0||
        (cause=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0))!=0||
        (cause=posix_spawn_file_actions_adddup2(&actions,out[1],STDOUT_FILENO))!=0||
        (cause=posix_spawn_file_actions_adddup2(&actions,err[1],STDERR_FILENO))!=0||
        (fd[0]>=0&&(cause=posix_spawn_file_actions_adddup2(&actions,fd[0],RAW))!=0)||
        (fd[1]>=0&&(cause=posix_spawn_file_actions_adddup2(&actions,fd[1],SUB))!=0)||
        (fd[2]>=0&&(cause=posix_spawn_file_actions_adddup2(&actions,fd[2],TARGET))!=0)||
        (fd[3]>=0&&(cause=posix_spawn_file_actions_adddup2(&actions,fd[3],DEVICE))!=0)||
        (fd[4]>=0&&(cause=posix_spawn_file_actions_adddup2(&actions,fd[4],CACHE))!=0)) goto done;
    if (guard&&!guard(context,error)) goto done;
    cause=posix_spawnp(&child,binary,&actions,&attr,args,environ);
    if (cause) {child=-1;goto done;}
    close(out[1]);out[1]=-1;
    close(err[1]);err[1]=-1;
    struct pollfd pipes[]={{.fd=out[0],.events=POLLIN},{.fd=err[0],.events=POLLIN}};
    char data[4096],line[1024],tail[512]={0};
    size_t used=0,tail_n=0;
    bool oversize=false,reaped=false;
    while (!reaped||pipes[0].fd>=0||pipes[1].fd>=0) {
        if (guard&&!guard(context,error)) goto done;
        int ready=poll(pipes,2,200);
        if (ready<0&&errno!=EINTR) {cause=errno;goto done;}
        for (size_t i=0;i<2U&&ready>0;++i) {
            if (!pipes[i].revents) continue;
            ssize_t n=read(pipes[i].fd,data,sizeof(data));
            if (n==0) {pipes[i].fd=-1;continue;}
            if (n<0) {
                if (errno==EAGAIN||errno==EINTR) continue;
                cause=errno;goto done;
            }
            if (i) {
                size_t count=(size_t)n<sizeof(tail)-1U?(size_t)n:sizeof(tail)-1U;
                if (count+tail_n>=sizeof(tail)) {
                    size_t retain=sizeof(tail)-1U-count;
                    memmove(tail,tail+tail_n-retain,retain);tail_n=retain;
                }
                memcpy(tail+tail_n,data+(size_t)n-count,count);tail_n+=count;tail[tail_n]='\0';
            } else for (ssize_t j=0;j<n;++j) {
                if (data[j]=='\n') {
                    if (!oversize) {line[used]='\0';progress_line(line,progress,report,context);}
                    used=0;oversize=false;
                } else if (used<sizeof(line)-1U) line[used++]=data[j];
                else oversize=true;
            }
        }
        if (!reaped) {
            siginfo_t exited={0};
            if (waitid(P_PID,(id_t)child,&exited,WEXITED|WNOHANG|WNOWAIT)<0) {
                if (errno==EINTR) continue;
                cause=errno;
                if (errno==ECHILD) child=-1;
                goto done;
            }
            if (exited.si_pid==child) {
                /* Keep the group ID reserved until descendants have been stopped. */
                (void)kill(-child,SIGKILL);
                pid_t waited;
                do {waited=waitpid(child,&status,0);} while (waited<0&&errno==EINTR);
                child=-1;reaped=true;
                if (waited<0) {cause=errno;goto done;}
            }
        } else if (ready==0) break;
    }
    if (!WIFEXITED(status)||WEXITSTATUS(status)) {
        for (size_t i=0;i<tail_n;++i)
            if ((unsigned char)tail[i]<0x20U||(unsigned char)tail[i]>0x7eU) tail[i]=' ';
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"FFmpeg %s failed: %.170s",progress->operation,tail);goto done;
    }
    okay=!guard||guard(context,error);
done:
    if (child>0) {
        (void)kill(-child,SIGKILL);
        (void)kill(child,SIGKILL);
        while (waitpid(child,&status,0)<0&&errno==EINTR) {}
    }
    if (have_attr) posix_spawnattr_destroy(&attr);
    if (have_actions) posix_spawn_file_actions_destroy(&actions);
    for (size_t i=0;i<sizeof(fd)/sizeof(*fd);++i) if (fd[i]>=0) close(fd[i]);
    for (size_t i=0;i<2U;++i) {if (out[i]>=0) close(out[i]);if (err[i]>=0) close(err[i]);}
    if (cause) vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"FFmpeg process setup or IO failed");
    return okay;
}

bool vr_extract_asr_window(const vr_config *config,int input,int output,double start,double seconds,
    bool flac,vr_storage_digest_guard guard,void *context,vr_error *error) {
    char offset[32],length[32];
    snprintf(offset,sizeof(offset),"%.6f",start);
    snprintf(length,sizeof(length),"%.6f",seconds);
    const char *args[]={config->ffmpeg_binary,"-hide_banner","-nostdin","-loglevel","error","-y",
        "-protocol_whitelist","file","-f","wav","-ss",offset,"-i","/proc/self/fd/3","-t",length,
        "-vn","-ac","1","-ar","16000","-c:a",flac?"flac":"pcm_s16le","-f",flac?"flac":"wav",
        "/proc/self/fd/5",NULL};
    vr_local_render_progress progress={.operation="ASR audio window"};
    return run_encoder(config->ffmpeg_binary,(char *const *)args,input,-1,output,-1,-1,
        &progress,guard,NULL,context,error);
}

bool vr_extract_subtitle_wav(const vr_config *config,int input,int output,
    vr_storage_digest_guard guard,void *context,vr_error *error) {
    const char *args[]={config->ffmpeg_binary,"-hide_banner","-nostdin","-loglevel","error","-y",
        "-protocol_whitelist","file","-i","/proc/self/fd/3","-vn","-ac","1","-ar","16000",
        "-c:a","pcm_s16le","-f","wav","/proc/self/fd/5",NULL};
    vr_local_render_progress progress={.operation="subtitle audio extraction"};
    return run_encoder(config->ffmpeg_binary,(char *const *)args,input,-1,output,-1,-1,
        &progress,guard,NULL,context,error);
}

#define INPUT_FORMATS "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm"
#define VAAPI_DEVICE "vaapi=va:/proc/self/fd/6"

typedef struct {
    const char *encoder,*decode_mode,*pipeline,*fallback,*rate_control,*device,*overlay;
    bool gpu_requested,gpu_auto,rate_fallback,cuda;
    unsigned quantizer;
    uint64_t bitrate;
    double wait,estimate,preflight;
    uint32_t overlay_height;
    const char *subtitle_fallback;
    size_t cache_states,cache_textures;
    uint64_t cache_bytes;
    double cache_build_seconds,cache_ratio;
} encode_metrics;

typedef struct {
    const char *software_encoder,*vaapi_encoder,*nvenc_encoder,*preset,*rate;
    uint64_t bitrate;
    unsigned quantizer;
    bool av1,explicit_quality,intel,nvenc;
} encode_profile;

static long numeric_preset(const char *value,long fallback) {
    if (!value) return fallback;
    char *end;
    errno=0;
    long n=strtol(value,&end,10);
    if (errno||end==value||n<INT32_MIN||n>INT32_MAX||strspn(end," \t\r\n")!=strlen(end)) return fallback;
    return n<0?0:n>13?13:n;
}

static bool read_encode_profile(const char *json,vr_json_document **doc,encode_profile *p,vr_error *error) {
    const char *codec;
    size_t n;
    if (!vr_json_parse(json,strlen(json),4U*1024U*1024U,doc,error)) return false;
    if (!vr_json_object_string(*doc,"video_codec",&codec,&n)||strlen(codec)!=n) goto unsupported;
    if (!strcmp(codec,"av1")) {
        *p=(encode_profile){.software_encoder="libsvtav1",.vaapi_encoder="av1_vaapi",.nvenc_encoder="av1_nvenc",.av1=true};
    } else if (!strcmp(codec,"hevc")||!strcmp(codec,"h265")) {
        *p=(encode_profile){.software_encoder="libx265",.vaapi_encoder="hevc_vaapi",.nvenc_encoder="hevc_nvenc"};
    } else if (!strcmp(codec,"h264")||!strcmp(codec,"avc")) {
        *p=(encode_profile){.software_encoder="libx264",.vaapi_encoder="h264_vaapi",.nvenc_encoder="h264_nvenc"};
    } else goto unsupported;
    if (!vr_json_object_string(*doc,"video_preset",&p->preset,&n)||strlen(p->preset)!=n) p->preset=NULL;
    if (!vr_json_object_string(*doc,"rate_control",&p->rate,&n)||strlen(p->rate)!=n) p->rate=NULL;
    (void)vr_json_object_bool(*doc,"use_intel_gpu",&p->intel);
    (void)vr_json_object_bool(*doc,"use_nvenc",&p->nvenc);
    vr_json_value root=vr_json_root_value(*doc);
    uint64_t quality;
    p->explicit_quality=vr_json_value_u64(*doc,vr_json_object_get_value(*doc,root,"video_crf"),&quality);
    if (!p->explicit_quality) quality=p->av1?24U:23U;
    unsigned max=p->av1?63U:51U;
    p->quantizer=quality>max?max:(unsigned)quality;
    uint64_t kbps;
    if (vr_json_value_u64(*doc,vr_json_object_get_value(*doc,root,"bitrate_kbps"),&kbps)&&kbps>=100U&&kbps<=120000U)
        p->bitrate=kbps*1000U;
    return true;
unsupported:
    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"unsupported requested video codec");
    return false;
}

static unsigned intel_quality(const char *preset) {
    if (!preset) return 0;
    preset+=strspn(preset," \t\r\n");
    size_t n=strlen(preset);
    while (n&&strchr(" \t\r\n",preset[n-1U])) --n;
    static const struct { const char *name; unsigned value; } qualities[]={
        {"placebo",1},{"veryslow",1},{"slower",2},{"slow",3},{"medium",4},
        {"fast",5},{"faster",6},{"veryfast",7},{"superfast",8},{"ultrafast",8}
    };
    for (size_t i=0;i<sizeof(qualities)/sizeof(*qualities);++i)
        if (n==strlen(qualities[i].name)&&!strncasecmp(preset,qualities[i].name,n)) return qualities[i].value;
    long value=numeric_preset(preset,-1);
    return value<0?0U:(unsigned)(1+(7*value+6)/13);
}

static bool software_encode(const vr_config *config,int raw,int subtitle,int output,
    const char *soft_language,double duration,const encode_profile *p,vr_storage_digest_guard guard,
    vr_local_render_report report,void *context,encode_metrics *metrics,vr_error *error) {
    const char *const presets[]={"ultrafast","superfast","veryfast","faster","fast","medium","slow","slower","veryslow","placebo"};
    bool soft=soft_language!=NULL;
    char crf[12],av1_preset[8],language[16];
    const char *preset="medium";
    const char *args[64];
    size_t count=0;
#define ARG(text) (args[count++]=(text))
    ARG(config->ffmpeg_binary);ARG("-progress");ARG("pipe:1");ARG("-nostats");ARG("-stats_period");ARG("10");
    ARG("-hide_banner");ARG("-nostdin");ARG("-y");ARG("-v");ARG(soft?"error":"warning");
    ARG("-protocol_whitelist");ARG("file");ARG("-format_whitelist");ARG(INPUT_FORMATS);ARG("-i");ARG("/proc/self/fd/3");
    if (soft) {
        metrics->encoder="copy";
        ARG("-protocol_whitelist");ARG("file");ARG("-f");ARG("srt");ARG("-i");ARG("/proc/self/fd/4");
        ARG("-map");ARG("0:v:0");ARG("-map");ARG("0:a?");ARG("-map");ARG("1:0");
        ARG("-c:v");ARG("copy");ARG("-c:a");ARG("copy");ARG("-c:s");ARG("srt");
        snprintf(language,sizeof(language),"language=%s",soft_language);
        ARG("-metadata:s:s:0");ARG(language);ARG("-f");ARG("matroska");
    } else {
        metrics->encoder=p->software_encoder;
        snprintf(crf,sizeof(crf),"%u",p->quantizer);
        if (p->av1) {
            snprintf(av1_preset,sizeof(av1_preset),"%u",(unsigned)numeric_preset(p->preset,4));preset=av1_preset;
        } else if (p->preset) {
            for (size_t i=0;i<sizeof(presets)/sizeof(*presets);++i) if (!strcmp(p->preset,presets[i])) preset=presets[i];
        }
        ARG("-vf");ARG("subtitles=/proc/self/fd/4");ARG("-c:v");ARG(metrics->encoder);
        ARG("-crf");ARG(crf);ARG("-preset");ARG(preset);
        ARG("-map");ARG("0:v:0");ARG("-fps_mode");ARG("passthrough");ARG("-map");ARG("0:a?");ARG("-c:a");ARG("copy");
        ARG("-movflags");ARG("+faststart");ARG("-f");ARG("mp4");
    }
    ARG("/proc/self/fd/5");ARG(NULL);
#undef ARG
    metrics->decode_mode="software";
    metrics->pipeline=soft?"soft_sub_mkv":"cpu-ass-software-encoder-fallback";
    vr_local_render_progress progress={.duration=duration,.operation=soft?"soft subtitle mux":"software render"};
    return run_encoder(config->ffmpeg_binary,(char *const *)args,raw,subtitle,output,-1,-1,
                       &progress,guard,report,context,error);
}

static bool reset_output(int target,vr_storage_digest_guard guard,void *context,vr_error *error) {
    if (guard&&!guard(context,error)) return false;
    if (ftruncate(target,0)==0&&lseek(target,0,SEEK_SET)==0) {vr_error_clear(error);return true;}
    vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"could not reset private FFmpeg output");
    return false;
}

static bool vaapi_preflight(const vr_config *config,int raw,int drm,bool ten_bit,
    vr_storage_digest_guard guard,void *context,vr_error *error) {
    const char *filter=ten_bit?"scale_vaapi=format=p010,hwdownload,format=p010le":
        "scale_vaapi=format=nv12,hwdownload,format=nv12";
    const char *args[]={config->ffmpeg_binary,"-hide_banner","-nostdin","-v","error",
        "-init_hw_device",VAAPI_DEVICE,"-filter_hw_device","va",
        "-hwaccel","vaapi","-hwaccel_device","va","-hwaccel_output_format","vaapi",
        "-protocol_whitelist","file","-format_whitelist",INPUT_FORMATS,"-i","/proc/self/fd/3",
        "-map","0:v:0","-frames:v","1","-an","-sn","-dn","-vf",filter,"-f","null","-",NULL};
    vr_local_render_progress progress={.operation="VAAPI decode preflight"};
    return run_encoder(config->ffmpeg_binary,(char *const *)args,raw,-1,-1,drm,-1,&progress,guard,NULL,context,error);
}

typedef struct {
    int band_fd,cache_fd;
    vr_cache_lease lease;
    const char *cache_reason;
    uint32_t height;
    bool cached;
    size_t states,textures;
    uint64_t bytes;
    double seconds,ratio;
} subtitle_overlay;

static void overlay_close(subtitle_overlay *overlay) {
    if (overlay->band_fd>=0) close(overlay->band_fd);
    if (overlay->cache_fd>=0) cache_release(&overlay->lease,overlay->cache_fd);
}

static char *read_ass(int fd,size_t *size) {
    struct stat st;
    if (fstat(fd,&st)||st.st_size<=0||st.st_size>VR_RENDER_ASS_LIMIT) return NULL;
    *size=(size_t)st.st_size;
    char *text=malloc(*size+1U);
    if (!text) return NULL;
    for (size_t offset=0;offset<*size;) {
        ssize_t n=pread(fd,text+offset,*size-offset,(off_t)offset);
        if (n<0&&errno==EINTR) continue;
        if (n<=0) {free(text);return NULL;}
        offset+=(size_t)n;
    }
    text[*size]='\0';
    if (memchr(text,'\0',*size)||!strstr(text,"[V4+ Styles]")) {
        free(text);
        return NULL;
    }
    return text;
}

static int write_band(const char *script,size_t size) {
    int fd=memfd_create("videoroll-ass-band",MFD_CLOEXEC);
    if (fd<0) return -1;
    for (size_t offset=0;offset<size;) {
        ssize_t n=write(fd,script+offset,size-offset);
        if (n<0&&errno==EINTR) continue;
        if (n<=0) {close(fd);return -1;}
        offset+=(size_t)n;
    }
    return fd;
}

static FILE *cache_open(int dir,const char *name) {
    int fd=openat(dir,name,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);
    if (fd<0) return NULL;
    FILE *file=fdopen(fd,"w");
    if (!file) close(fd);
    return file;
}

static bool concat_frame(FILE *file,const char *name,uint64_t duration) {
    if (fprintf(file,"file %s\noption framerate 1000\n",name)<0) return false;
    return !duration||fprintf(file,"duration %" PRIu64 ".%06" PRIu64 "\n",
        duration/1000000U,duration%1000000U)>=0;
}

static uint64_t cache_budget(void) {
    const char *value=getenv("VIDEOROLL_V2_ASS_CACHE_MIB");
    uint64_t mib=512;
    if (value&&*value=='+') ++value;
    if (value&&*value&&strspn(value,"0123456789")==strlen(value)) {
        errno=0;
        uint64_t requested=strtoull(value,NULL,10);
        if (!errno) mib=requested<64U?64U:requested>1024U?1024U:requested;
    }
    return mib*1024U*1024U;
}

typedef struct {unsigned char digest[32];size_t texture;uint64_t time;} cache_frame;

/* The storage API emits lower-case hex. Keep only the binary SHA-256 and
 * probe by its prefix; compare all 32 bytes even when two prefixes match.
 * Slots store index + 1 (zero means empty), at most half full. */
static unsigned digest_nibble(char c) {
    return (unsigned)(c<='9'?c-'0':c-'a'+10);
}

static size_t cache_texture(cache_frame *frames,size_t i,const char hex[65],size_t *slots,size_t capacity) {
    unsigned char *digest=frames[i].digest;
    for (size_t j=0;j<32U;++j)
        digest[j]=(unsigned char)(digest_nibble(hex[2U*j])*16U+digest_nibble(hex[2U*j+1U]));
    uint32_t prefix;
    memcpy(&prefix,digest,sizeof(prefix));
    size_t slot=prefix%capacity;
    while (slots[slot]) {
        size_t previous=slots[slot]-1U;
        if (!memcmp(frames[previous].digest,digest,32U)) return previous;
        slot=(slot+1U)%capacity;
    }
    slots[slot]=i+1U;
    return i;
}

static bool build_event_cache(const vr_config *config,int sub,const vr_video_probe *media,
    const vr_render_cache_plan *plan,subtitle_overlay *overlay,vr_storage_digest_guard guard,
    void *context,vr_error *error) {
    const double start=monotonic();
    const uint64_t budget=cache_budget();
    size_t reserved_batch=vr_render_cache_batch(media->width,overlay->height,budget);
    if (reserved_batch>plan->count) reserved_batch=plan->count;
    int dir=overlay->cache_fd=cache_acquire(&overlay->lease,budget,media->width,overlay->height,
        reserved_batch,plan->count,&overlay->cache_reason);
    if (dir<0) return false;
    cache_frame *frames=calloc(plan->count,sizeof(*frames));
    if (!frames) return false;
    bool okay=false;
    size_t *slots=calloc(2U*plan->count,sizeof(*slots));
    if (!slots) goto done;
    vr_local_render_progress progress={.operation="ASS event cache blank frame"};
    char canvas[96];
    snprintf(canvas,sizeof(canvas),"color=c=black@0.0:s=%ux%u:r=1,format=rgba",media->width,overlay->height);
    const char *blank[]={config->ffmpeg_binary,"-nostdin","-v","error","-y","-f","lavfi","-i",canvas,
        "-frames:v","1","-threads","1","-update","1","/proc/self/fd/7/blank.png",NULL};
    if (!run_encoder(config->ffmpeg_binary,(char *const *)blank,-1,-1,-1,-1,dir,&progress,
            guard,NULL,context,error)) goto done;
    /* Bound the transient PNGs in addition to the retained cache. All batch
     * clocks restore their absolute PTS before libass sees the frames. */
    const size_t batch=vr_render_cache_batch(media->width,overlay->height,budget);
    progress.operation="ASS event cache rasterization";
    for (size_t first=0;first<plan->count;first+=batch) {
        size_t end=first+batch<plan->count?first+batch:plan->count;
        if (plan->boundaries_us[first]%1000U) goto done;
        FILE *clock=cache_open(dir,"clock.ffconcat");
        if (!clock) goto done;
        bool written=fputs("ffconcat version 1.0\n",clock)>=0;
        for (size_t i=first;written&&i<end;++i) {
            if (plan->boundaries_us[i]%1000U) {written=false;break;}
            written=concat_frame(clock,"blank.png",i+1U<end?
                plan->boundaries_us[i+1U]-plan->boundaries_us[i]:0U);
        }
        if (fclose(clock)||!written) goto done;
        char filter[128],number[16],count[16];
        snprintf(filter,sizeof(filter),"setpts=PTS+%" PRIu64 ",ass=/proc/self/fd/4:alpha=1,format=rgba",
            plan->boundaries_us[first]/1000U);
        snprintf(number,sizeof(number),"%u",(unsigned)first);
        snprintf(count,sizeof(count),"%u",(unsigned)(end-first));
        const char *raster[]={config->ffmpeg_binary,"-nostdin","-v","error","-y","-protocol_whitelist","file",
            "-format_whitelist","concat,png_pipe","-f","concat","-safe","0","-i","/proc/self/fd/7/clock.ffconcat",
            "-filter_threads","1","-vf",filter,"-fps_mode","passthrough","-frames:v",count,"-threads","1",
            "-start_number",number,"/proc/self/fd/7/state_%06d.png",NULL};
        if (!run_encoder(config->ffmpeg_binary,(char *const *)raster,-1,sub,-1,-1,dir,&progress,
                guard,NULL,context,error)) goto done;
        for (size_t i=first;i<end;++i) {
            char name[32];
            snprintf(name,sizeof(name),"state_%06u.png",(unsigned)i);
            int fd=openat(dir,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
            if (fd<0) goto done;
            uint64_t bytes;
            char hex[65];
            bool hashed=vr_storage_fd_sha256_controlled(fd,hex,&bytes,guard,context,error);
            close(fd);
            if (!hashed||!bytes) goto done;
            size_t previous=cache_texture(frames,i,hex,slots,2U*plan->count);
            frames[i].texture=previous;
            frames[i].time=plan->boundaries_us[i];
            if (previous<i) {
                if (unlinkat(dir,name,0)) goto done;
            } else {
                if (bytes>budget-overlay->bytes) goto done;
                overlay->bytes+=bytes;
                ++overlay->textures;
            }
        }
    }
    FILE *timeline=cache_open(dir,"overlay.ffconcat");
    if (!timeline) goto done;
    bool written=fputs("ffconcat version 1.0\n",timeline)>=0;
    for (size_t i=0;written&&i<plan->count;) {
        size_t next=i+1U;
        while (next<plan->count&&frames[i].texture==frames[next].texture) ++next;
        char name[32];
        snprintf(name,sizeof(name),"state_%06u.png",(unsigned)frames[i].texture);
        written=concat_frame(timeline,name,next<plan->count?frames[next].time-frames[i].time:0U);
        ++overlay->states;
        i=next;
    }
    okay=fclose(timeline)==0&&written;
 done:
    free(slots);
    free(frames);
    overlay->seconds=monotonic()-start;
    overlay->ratio=(double)overlay->states/(double)plan->output_frame_count;
    return okay;
}

static bool overlay_prepare(const vr_config *config,int sub,const vr_video_probe *media,
    subtitle_overlay *overlay,vr_storage_digest_guard guard,void *context,vr_error *error) {
    if (guard&&!guard(context,error)) return false;
    size_t size;
    char *text=read_ass(sub,&size);
    if (!text) return true;
    char *script=NULL;
    size_t script_size;
    uint32_t band;
    if (vr_render_band_nonoverlapping(text,size)&&
        vr_render_prepare_band(text,size,media->width,media->height,&script,&script_size,&band)==200&&script) {
        overlay->band_fd=write_band(script,script_size);
        if (overlay->band_fd>=0) overlay->height=band;
    }
    free(script);
    vr_render_cache_plan plan;
    if (vr_render_plan_event_cache(text,size,media->frame_rate_rational,strlen(media->frame_rate_rational),
            media->duration_seconds,&plan)==200&&
        vr_render_cache_worthwhile(&plan,media->width,overlay->height,cache_budget())) {
        vr_error ignored={0};
        overlay->cached=build_event_cache(config,overlay->band_fd>=0?overlay->band_fd:sub,media,&plan,
            overlay,guard,context,&ignored);
    }
    free(plan.boundaries_us);
    free(text);
    return !guard||guard(context,error);
}

static bool gpu_encode(const vr_config *config,int raw,int subtitle,int output,int drm,
    const vr_video_probe *media,const encode_profile *p,bool ten_bit,bool hw_decode,
    const subtitle_overlay *overlay,bool cached,uint64_t adaptive,
    vr_storage_digest_guard guard,vr_local_render_report report,void *context,encode_metrics *metrics,vr_error *error) {
    /* VAAPI uses the pinned DRM fd; CUDA uses FFmpeg's named device 0. */
    bool cuda=drm<0;
    const char *api=cuda?"cuda":"vaapi",*name=cuda?"nv":"va";
    const char *fmt=ten_bit?"p010le":cuda?"yuv420p":"nv12";
    char filter[320],canvas[104],qp[12],quality[12],rate[24],maxrate[24],buffer[24];
    if (overlay) {
        char main[48];
        if (hw_decode&&cuda) snprintf(main,sizeof(main),"scale_cuda=format=yuv420p");
        else if (hw_decode) snprintf(main,sizeof(main),"scale_vaapi=format=%s",ten_bit?"p010":"nv12");
        else snprintf(main,sizeof(main),"format=%s,hwupload",fmt);
        snprintf(canvas,sizeof(canvas),"color=c=black@0.0:s=%ux%u:r=%s,format=yuva420p",
            media->width,overlay->height,media->frame_rate_rational);
        snprintf(filter,sizeof(filter),"[0:v]%s[main];[1:v]%sformat=%s,hwupload[sub];"
            "[main][sub]%s=x=0:y=%u:%s[out]",main,
            cached?"":overlay->band_fd>=0?"ass=/proc/self/fd/4:alpha=1,":"subtitles=/proc/self/fd/4:alpha=1,",
            cuda?"yuva420p":"bgra",cuda?"overlay_cuda":"overlay_vaapi",media->height-overlay->height,
            cached?"shortest=0:repeatlast=1:eof_action=repeat":"shortest=1");
    } else if (hw_decode) snprintf(filter,sizeof(filter),
        "scale_vaapi=format=%s,hwdownload,format=%s,subtitles=/proc/self/fd/4,format=%s,hwupload",
        ten_bit?"p010":"nv12",fmt,fmt);
    else snprintf(filter,sizeof(filter),"subtitles=/proc/self/fd/4,format=%s,hwupload",fmt);
    /* FFmpeg 7 overlay_cuda exposes 32-aligned CUDA pool dimensions to
     * NVENC. Signal the visible region in the bitstream; resizing the padded
     * picture instead would shift and distort both video and subtitles. */
    bool unaligned=cuda&&hw_decode&&(media->width%32U||media->height%32U);
    char crop[80];
    const char *args[96];
    size_t count=0;
#define ARG(value) (args[count++]=(value))
    ARG(config->ffmpeg_binary);ARG("-progress");ARG("pipe:1");ARG("-nostats");ARG("-stats_period");ARG("10");
    ARG("-hide_banner");ARG("-nostdin");ARG("-y");ARG("-v");ARG("warning");
    ARG("-init_hw_device");ARG(cuda?"cuda=nv:0":VAAPI_DEVICE);ARG("-filter_hw_device");ARG(name);
    if (hw_decode) {
        ARG("-hwaccel");ARG(api);ARG("-hwaccel_device");ARG(name);ARG("-hwaccel_output_format");ARG(api);
    }
    ARG("-protocol_whitelist");ARG("file");ARG("-format_whitelist");ARG(INPUT_FORMATS);ARG("-i");ARG("/proc/self/fd/3");
    if (cached) {
        ARG("-protocol_whitelist");ARG("file");ARG("-format_whitelist");ARG("concat,png_pipe");
        ARG("-f");ARG("concat");ARG("-safe");ARG("0");ARG("-i");ARG("/proc/self/fd/7/overlay.ffconcat");
    } else if (overlay) {ARG("-f");ARG("lavfi");ARG("-i");ARG(canvas);}
    ARG(overlay?"-filter_complex":"-vf");ARG(filter);ARG("-c:v");ARG(cuda?p->nvenc_encoder:p->vaapi_encoder);
    bool cbr=p->bitrate&&p->rate&&!strcmp(p->rate,"cbr");
    bool vbr=p->bitrate&&p->rate&&!strcmp(p->rate,"vbr");
    uint64_t target=cbr||vbr?p->bitrate:adaptive;
    const char *mode=target?(cbr?"CBR":"VBR"):"CQP";
    if (cuda) {
        const char *preset=p->preset;
        if (!preset||strlen(preset)!=2||preset[0]!='p'||preset[1]<'1'||preset[1]>'7') preset="p5";
        ARG("-gpu");ARG("0");ARG("-preset");ARG(preset);
        if (!strcmp(p->nvenc_encoder,"hevc_nvenc")) {
            ARG("-profile:v");ARG(ten_bit?"main10":"main");ARG("-bf");ARG("0");
        }
        if (unaligned&&!p->av1) {
            snprintf(crop,sizeof(crop),"%s_metadata=crop_right=%u:crop_bottom=%u",
                !strcmp(p->nvenc_encoder,"hevc_nvenc")?"hevc":"h264",
                (32U-media->width%32U)%32U,(32U-media->height%32U)%32U);
            ARG("-bsf:v");ARG(crop);
        }
        ARG("-rc");ARG(target?(cbr?"cbr":"vbr"):"constqp");
    } else {ARG("-rc_mode");ARG(mode);}
    if (target) {
        snprintf(rate,sizeof(rate),"%" PRIu64,target);
        snprintf(maxrate,sizeof(maxrate),"%" PRIu64,target*(cbr?1U:2U));
        snprintf(buffer,sizeof(buffer),"%" PRIu64,target*(cbr?2U:4U));
        ARG("-b:v");ARG(rate);ARG("-maxrate");ARG(maxrate);ARG("-bufsize");ARG(buffer);
    } else {
        snprintf(qp,sizeof(qp),"%u",p->quantizer);
        ARG(!cuda&&p->av1?"-global_quality":"-qp");ARG(qp);
    }
    unsigned tune=intel_quality(p->preset);
    if (!cuda&&tune) {snprintf(quality,sizeof(quality),"%u",tune);ARG("-quality");ARG(quality);}
    ARG("-map");ARG(overlay?"[out]":"0:v:0");ARG("-fps_mode");ARG("passthrough");ARG("-map");ARG("0:a?");ARG("-c:a");ARG("copy");
    ARG("-movflags");ARG("+faststart");ARG("-f");ARG("mp4");ARG("/proc/self/fd/5");ARG(NULL);
#undef ARG
    vr_local_render_progress progress={.duration=media->duration_seconds,
        .operation=cuda?"NVENC subtitle render":overlay?"VAAPI subtitle overlay":"VAAPI legacy subtitle render"};
    int sub=overlay&&overlay->band_fd>=0?overlay->band_fd:subtitle;
    if (!run_encoder(config->ffmpeg_binary,(char *const *)args,raw,sub,output,drm,cached?overlay->cache_fd:-1,
        &progress,guard,report,context,error)) return false;
    if (unaligned) {
        /* Newer FFmpeg versions can have different alignment. Reject an
         * incorrect crop and retry the original-size software upload. */
        vr_video_probe actual;
        if (!vr_probe_video_controlled(config->ffprobe_binary,output,&actual,guard,context,error)) return false;
        if (actual.width!=media->width||actual.height!=media->height) {
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"CUDA overlay changed visible dimensions");
            return false;
        }
    }
    metrics->cuda=cuda;
    metrics->encoder=cuda?p->nvenc_encoder:p->vaapi_encoder;
    metrics->decode_mode=hw_decode?api:"software-upload";
    metrics->pipeline=cuda?(overlay?"cuda-overlay":"nvenc-legacy"):overlay?"vaapi-overlay":"vaapi-legacy";
    if (cuda) metrics->overlay=cached?"event-vfr-cuda":"cpu-libass-nvenc";
    else metrics->overlay=cached?"event-vfr":overlay?(overlay->band_fd>=0?"live-band":"live-full-frame"):
        "legacy-full-frame-fallback";
    if (overlay) metrics->overlay_height=overlay->height;
    if (cached) {
        metrics->cache_states=overlay->states;
        metrics->cache_textures=overlay->textures;
        metrics->cache_bytes=overlay->bytes;
        metrics->cache_build_seconds=overlay->seconds;
        metrics->cache_ratio=overlay->ratio;
    }
    metrics->rate_control=mode;metrics->bitrate=target;metrics->quantizer=p->quantizer;
    return true;
}

static bool ffmpeg_rejected(const vr_error *error) {return error->code==VR_ERROR_INVALID_ARGUMENT;}

/* A rejected VBR mode need not mean the decoder is unusable. Retry CQP
 * before giving up zero-copy decode; retain the upload fallback afterwards. */
bool vr_local_render_retry(bool *hw_decode,uint64_t *adaptive,uint64_t original) {
    if (*adaptive) {*adaptive=0;return true;}
    if (!*hw_decode) return false;
    *hw_decode=false;*adaptive=original;return true;
}

static bool try_vaapi(const vr_config *config,int raw,int sub,int output,int drm,const vr_video_probe *media,
    const encode_profile *p,vr_storage_digest_guard guard,vr_local_render_report report,void *context,
    encode_metrics *metrics,vr_error *error) {
    bool ten_bit=media->bit_depth>8U&&p->av1;
    double mark=monotonic();
    bool hw=vaapi_preflight(config,raw,drm,ten_bit,guard,context,error);
    metrics->preflight=monotonic()-mark;
    if (!hw&&!ffmpeg_rejected(error)) return false;
    vr_error_clear(error);
    uint64_t adaptive=0;
    if (p->av1&&!p->explicit_quality&&(!p->rate||!strcmp(p->rate,"auto"))&&media->video_bitrate&&
        media->video_bitrate<=120000000U&&media->frame_rate>0.0&&media->frame_rate<=240.0) {
        double floor=ceil((double)media->width*media->height*media->frame_rate*0.016);
        double target=fmin(120000000.0,fmax(250000.0,fmax(floor,ceil(1.5*(double)media->video_bitrate))));
        adaptive=(uint64_t)ceil(target/1000.0)*1000U;
    }
    const uint64_t original=adaptive;
    /* Overlay keeps the main video on the GPU. Libass can still render
     * directly into decoded frames for incompatible drivers and inputs. */
    bool can_overlay=media->frame_rate_rational[0]&&media->frame_rate<=240.0&&
        !(media->width%2U)&&!(media->height%2U)&&media->width<=8192U&&media->height<=8192U;
    subtitle_overlay overlay={.band_fd=-1,.cache_fd=-1,.height=media->height};
    bool okay=false;
    if (can_overlay&&!overlay_prepare(config,sub,media,&overlay,guard,context,error)) goto done;
    for (;;) {
        if (can_overlay) {
            if (overlay.cached) {
                if (gpu_encode(config,raw,sub,output,drm,media,p,ten_bit,hw,&overlay,true,adaptive,
                        guard,report,context,metrics,error)) {okay=true;break;}
                if (!ffmpeg_rejected(error)||!reset_output(output,guard,context,error)) break;
            }
            if (gpu_encode(config,raw,sub,output,drm,media,p,ten_bit,hw,&overlay,false,adaptive,
                    guard,report,context,metrics,error)) {okay=true;break;}
            if (!ffmpeg_rejected(error)||!reset_output(output,guard,context,error)) break;
        }
        if (gpu_encode(config,raw,sub,output,drm,media,p,ten_bit,hw,NULL,false,adaptive,
                guard,report,context,metrics,error)) {okay=true;break;}
        if (!ffmpeg_rejected(error)||!vr_local_render_retry(&hw,&adaptive,original)) break;
        if (!reset_output(output,guard,context,error)) break;
        metrics->rate_fallback=original&&!adaptive;
    }
 done:
    if (okay&&!metrics->cache_states)
        metrics->subtitle_fallback=!can_overlay?"overlay unavailable":overlay.cached?"event overlay failed":
            overlay.cache_reason?overlay.cache_reason:"subtitle not eligible for event cache";
    overlay_close(&overlay);
    return okay;
}

static bool try_nvenc(const vr_config *config,int raw,int sub,int output,const vr_video_probe *media,
    const encode_profile *p,vr_storage_digest_guard guard,vr_local_render_report report,void *context,
    encode_metrics *metrics,vr_error *error) {
    /* Probe the encoder, not just FFmpeg's build-time encoder list: e.g. Volta
     * can decode H.264 and encode HEVC but cannot encode AV1. */
    const char *args[]={config->ffmpeg_binary,"-nostdin","-v","error","-f","lavfi","-i",
        "color=s=256x256:d=1","-frames:v","1","-c:v",p->nvenc_encoder,"-gpu","0","-f","null","-",NULL};
    vr_local_render_progress progress={.operation="NVENC codec preflight"};
    double mark=monotonic();
    if (!run_encoder(config->ffmpeg_binary,(char *const *)args,-1,-1,-1,-1,-1,&progress,guard,NULL,context,error))
        return false;
    metrics->preflight=monotonic()-mark;
    bool ten_bit=media->bit_depth>8U&&strcmp(p->nvenc_encoder,"h264_nvenc");
    subtitle_overlay overlay={.band_fd=-1,.cache_fd=-1,.height=media->height};
    bool okay=false;
    if (!ten_bit&&media->frame_rate_rational[0]&&media->frame_rate<=240.0&&
        !(media->width%2U)&&!(media->height%2U)&&media->width<=8192U&&media->height<=8192U) {
        if (!overlay_prepare(config,sub,media,&overlay,guard,context,error)) goto done;
        if (overlay.cached) {
            for (int hw=1;hw>=0;--hw) {
                if (gpu_encode(config,raw,sub,output,-1,media,p,false,hw!=0,&overlay,true,0,
                        guard,report,context,metrics,error)) {okay=true;goto done;}
                if (!ffmpeg_rejected(error)||!reset_output(output,guard,context,error)) goto done;
            }
        }
    }
    /* Preserve complex ASS and high bit depth using source-frame libass. */
    okay=gpu_encode(config,raw,sub,output,-1,media,p,ten_bit,false,NULL,false,0,
        guard,report,context,metrics,error);
 done:
    overlay_close(&overlay);
    return okay;
}

static unsigned render_slots(void) {
    const char *value=getenv("VIDEOROLL_V2_RENDER_SLOTS");
    if (!value||!*value||strpbrk(value," \r\t\n")) return 1U;
    char *end;
    errno=0;
    long n=strtol(value,&end,10);
    return errno||*end||n<1?1U:n>3?3U:(unsigned)n;
}

static bool encode(const vr_config *config,const vr_native_stage_lease *lease,const vr_render_input *input,
    const vr_video_probe *media,int subtitle,int output,bool soft,vr_storage_digest_guard guard,
    vr_local_render_report report,void *context,encode_metrics *metrics,vr_error *error) {
    encode_profile profile={0};
    vr_json_document *doc=NULL;
    int raw=input->assets[VR_RENDER_RAW].fd,drm=-1,lane=-1;
    bool okay=false;
    if (soft) return software_encode(config,raw,subtitle,output,input->language.mkv,media->duration_seconds,
        &profile,guard,report,context,metrics,error);
    if (!read_encode_profile(input->profile.json,&doc,&profile,error)) goto done;
    const char *auto_env=getenv("VIDEOROLL_V2_RENDER_GPU_AUTO");
    metrics->gpu_auto=auto_env&&(!strcmp(auto_env,"1")||!strcasecmp(auto_env,"true")||
        !strcasecmp(auto_env,"yes")||!strcasecmp(auto_env,"on"));
    const char *device=getenv("INTEL_GPU_RENDER_DEVICE");
    static const char prefix[]="/dev/dri/renderD";
    size_t prefix_len=sizeof(prefix)-1U;
    struct stat meta;
    bool valid=device&&!strncmp(device,prefix,prefix_len)&&device[prefix_len]&&
        strspn(device+prefix_len,"0123456789")==strlen(device+prefix_len)&&stat(device,&meta)==0&&S_ISCHR(meta.st_mode);
    struct stat nv;
    bool have_nv=stat("/dev/nvidia0",&nv)==0&&S_ISCHR(nv.st_mode);
    bool want_nv=profile.nvenc||(metrics->gpu_auto&&have_nv);
    bool want_va=profile.intel||(metrics->gpu_auto&&valid);
    metrics->gpu_requested=want_va||want_nv;
    /* A configured Intel node wins when both backends are enabled.
     * The second attempt preserves the requested codec (notably AV1). */
    for (unsigned i=0;i<2;++i) {
        bool cuda=i==1;
        if (!(cuda?want_nv:want_va)) continue;
        struct stat opened;
        if (cuda) {
            if (!have_nv) {metrics->fallback="NVIDIA GPU unavailable";continue;}
            opened=nv;
        } else {
            if (valid) drm=open(device,O_RDWR|O_CLOEXEC|O_NONBLOCK);
            if (drm<0||fstat(drm,&opened)<0||!S_ISCHR(opened.st_mode)||opened.st_rdev!=meta.st_rdev) {
                metrics->fallback="INTEL_GPU_RENDER_DEVICE does not name an accessible DRM render node";
                continue;
            }
        }
        double pixels=(double)media->width*media->height/(1920.0*1080.0);
        double fps=media->frame_rate/30.0;
        metrics->estimate=fmin(86400.0,fmax(1.0,media->duration_seconds/2.5*
            fmin(16.0,fmax(0.25,pixels))*fmin(4.0,fmax(0.5,fps))*(profile.av1?1.0:0.8)));
        if (report) {
            vr_local_render_progress waiting={.duration=media->duration_seconds,.operation="waiting_hardware_render"};
            report(context,&waiting);
        }
        double mark=monotonic();
        lane=vr_render_admit_vaapi(config->storage_root,opened.st_rdev,lease->lease_token,metrics->estimate,
            render_slots(),guard,context,error);
        metrics->wait+=monotonic()-mark;
        if (lane<0) goto done;
        okay=cuda?try_nvenc(config,raw,subtitle,output,media,&profile,guard,report,context,metrics,error):
            try_vaapi(config,raw,subtitle,output,drm,media,&profile,guard,report,context,metrics,error);
        close(lane);lane=-1;
        if (okay) {metrics->device=cuda?"cuda:0":device;metrics->fallback=NULL;goto done;}
        if (!ffmpeg_rejected(error)||!reset_output(output,guard,context,error)) goto done;
        metrics->rate_fallback=false;
        metrics->fallback=cuda?"NVENC render failed; using software encoder":"VAAPI render failed; using software encoder";
    }
    okay=software_encode(config,raw,subtitle,output,NULL,media->duration_seconds,
        &profile,guard,report,context,metrics,error);
done:
    if (lane>=0) close(lane);
    if (drm>=0) close(drm);
    vr_json_document_free(doc);
    return okay;
}

bool vr_local_render_run(const vr_config *config,const vr_native_stage_lease *lease,vr_render_input *input,
    const vr_render_subtitle *generated,
    vr_storage_digest_guard guard,vr_local_render_report report,void *context,
    vr_local_render_output *out,vr_error *error) {
    memset(out,0,sizeof(*out));out->existing.fd=-1;
    vr_video_probe media;
    vr_render_asset *final=&input->assets[VR_RENDER_FINAL];
    const vr_render_asset *raw=&input->assets[VR_RENDER_RAW],*ass=&input->assets[VR_RENDER_ASS],
        *srt=&input->assets[VR_RENDER_SRT],*prepared=&input->assets[VR_RENDER_PREPARED];
    const vr_render_asset *selected=NULL;
    encode_metrics metrics={0};
    double started=monotonic();
    if (final->key) {
        size_t offset=4U+VR_RENDER_FINAL*4U;
        const char *bytes=vr_db_result_value(input->rows,0,offset+2U,NULL);
        if (vr_render_asset_verify(config,final,bytes,false,guard,context,error)&&
            vr_probe_video_controlled(config->ffprobe_binary,final->fd,&media,guard,context,error)) {
            selected=final;out->reused=true;goto existing;
        }
        if (final->fd>=0) {close(final->fd);final->fd=-1;}
        if (guard&&!guard(context,error)) return false;
        vr_error_clear(error);
    }
    if (raw->fd<0) {vr_error_set(error,VR_ERROR_NOT_FOUND,"render input video_raw asset missing");return false;}
    if (!vr_probe_video_controlled(config->ffprobe_binary,raw->fd,&media,guard,context,error)) {
        if (error->code==VR_ERROR_UNAVAILABLE) error->code=VR_ERROR_INVALID_ARGUMENT;
        return false;
    }
    bool versioned=input->script||prepared->fd>=0;
    bool burn=input->profile.burn_in&&(versioned||ass->fd>=0||srt->fd>=0);
    bool soft=!burn&&input->profile.soft_sub&&srt->fd>=0;
    if (!burn&&!soft) {selected=raw;goto existing;}
    snprintf(out->key,sizeof(out->key),"v2/render/%s/%s%s.%s",lease->task_id,lease->job_id,
             versioned&&burn?"-layout-v2":"",soft?"mkv":"mp4");
    int subtitle=soft?srt->fd:prepared->fd>=0?prepared->fd:ass->fd>=0?ass->fd:srt->fd;
    if (input->script) subtitle=generated->existing.fd>=0?generated->existing.fd:
        vr_storage_new_stream_fd(generated->stream);
    out->existing.key=out->key;
    vr_video_probe cached;
    bool verified=vr_render_asset_verify(config,&out->existing,NULL,false,guard,context,error);
    if (verified&&vr_probe_video_controlled(config->ffprobe_binary,out->existing.fd,&cached,guard,context,error)&&
        (!soft||cached.soft_sub)) {
        selected=&out->existing;goto existing;
    }
    if (guard&&!guard(context,error)) return false;
    if (out->existing.fd>=0) {
        if ((!verified&&error->code!=VR_ERROR_CONFLICT)||
            (verified&&error->code!=VR_ERROR_NONE&&error->code!=VR_ERROR_UNAVAILABLE&&
             error->code!=VR_ERROR_INVALID_ARGUMENT)) return false;
        close(out->existing.fd);out->existing.fd=-1;
        /* Preserve the bad leaf (it might already be referenced). Publish to
         * a fresh leaf using the normal no-replace, fenced settlement path. */
        snprintf(out->key,sizeof(out->key),"v2/render/%s/%s%s-recovery-%s.%s",lease->task_id,lease->job_id,
                 versioned&&burn?"-layout-v2":"",lease->lease_token,soft?"mkv":"mp4");
    } else if (error->code!=VR_ERROR_NOT_FOUND) return false;
    vr_error_clear(error);
    if (!vr_storage_new_stream_begin(config->storage_root,out->key,&out->stream,error)) return false;
    int fd=vr_storage_new_stream_fd(out->stream);
    unsigned source_bit_depth=media.bit_depth;
    double mark=monotonic();
    if (!encode(config,lease,input,&media,subtitle,fd,soft,guard,report,context,&metrics,error)) return false;
    double transcode=monotonic()-mark;
    mark=monotonic();
    if (!vr_probe_video_controlled(config->ffprobe_binary,fd,&media,guard,context,error)) {
        if (error->code==VR_ERROR_UNAVAILABLE) error->code=VR_ERROR_INVALID_ARGUMENT;
        return false;
    }
    double probe=monotonic()-mark;
    if (soft&&!media.soft_sub) {vr_error_set(error,VR_ERROR_CONFLICT,"soft subtitle output lacks MKV/SRT track");return false;}
    mark=monotonic();
    if (!vr_storage_new_stream_sync(out->stream,error)) return false;
    double sync=monotonic()-mark;
    if (!vr_storage_fd_sha256_controlled(fd,out->digest,&out->size,guard,context,error)) return false;
    char bitrate[32]="null";
    if (media.video_bitrate) snprintf(bitrate,sizeof(bitrate),"\"%" PRIu64 "\"",media.video_bitrate);
    char timing[1280]="";
    if (!soft) {
        size_t used=(size_t)snprintf(timing,sizeof(timing),
            ",\"decode_mode\":\"%s\",\"gpu_requested\":%s,\"gpu_auto_enabled\":%s,\"audio_mode\":\"copy\","
            "\"transcode_seconds\":%.6f,\"transcode_wall_seconds\":%.6f,\"hardware_admission_wait_seconds\":%.6f",
            metrics.decode_mode,metrics.gpu_requested?"true":"false",metrics.gpu_auto?"true":"false",
            fmax(0.0,transcode-metrics.wait),transcode,metrics.wait);
        if (metrics.fallback&&used<sizeof(timing)) snprintf(timing+used,sizeof(timing)-used,
            ",\"gpu_fallback_reason\":\"%s\"",metrics.fallback);
        if (metrics.device&&used<sizeof(timing)) {
            char target[24]="null",qp[12]="null";
            if (metrics.bitrate) snprintf(target,sizeof(target),"%" PRIu64,metrics.bitrate);
            else snprintf(qp,sizeof(qp),"%u",metrics.quantizer);
            snprintf(timing+used,sizeof(timing)-used,
                ",\"gpu_device\":\"%s\",\"backend\":\"%s\",\"device_id\":\"%s\",\"hardware_queue_policy\":\"bounded_cost_with_aging\","
                "\"estimated_render_seconds\":%.6f,\"%s_preflight_seconds\":%.6f,"
                "\"source_bit_depth\":%u,\"output_bit_depth\":%u,\"video_rate_control\":\"%s\","
                "\"target_video_bitrate\":%s,\"video_quantizer\":%s%s",
                metrics.device,metrics.cuda?"nvidia":"vaapi",metrics.device,metrics.estimate,
                metrics.cuda?"nvenc":"vaapi",metrics.preflight,source_bit_depth,media.bit_depth,
                metrics.rate_control,target,qp,metrics.rate_fallback?",\"rate_control_fallback\":\"VBR failed; original CQP\"":"");
        }
        used=strlen(timing);
        if (metrics.overlay_height&&used<sizeof(timing))
            snprintf(timing+used,sizeof(timing)-used,",\"subtitle_overlay_height\":%u",metrics.overlay_height);
        used=strlen(timing);
        if (metrics.subtitle_fallback&&used<sizeof(timing))
            snprintf(timing+used,sizeof(timing)-used,",\"subtitle_fallback_reason\":\"%s\"",metrics.subtitle_fallback);
        else if (metrics.cache_states&&used<sizeof(timing))
            snprintf(timing+used,sizeof(timing)-used,
                ",\"subtitle_event_cache_states\":%zu,\"subtitle_event_cache_unique_textures\":%zu,"
                "\"subtitle_event_cache_bytes\":%" PRIu64 ",\"subtitle_event_cache_build_seconds\":%.6f,"
                "\"subtitle_event_cache_savings_ratio\":%.6f",metrics.cache_states,metrics.cache_textures,
                metrics.cache_bytes,metrics.cache_build_seconds,metrics.cache_ratio);
    }
    int metrics_size=snprintf(out->metrics,sizeof(out->metrics),
        "{\"encoder\":\"%s\",\"pipeline\":\"%s\",\"subtitle_overlay_mode\":\"%s\","
        "\"output_video_bitrate\":%s,\"output_probe_seconds\":%.6f,\"output_sync_seconds\":%.6f,"
        "\"render_stage_seconds\":%.6f%s}",metrics.encoder,metrics.pipeline,
        soft?"soft_sub":metrics.overlay?metrics.overlay:"cpu-libass",bitrate,probe,sync,monotonic()-started,timing);
    if (metrics_size<0||(size_t)metrics_size>=sizeof(out->metrics)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"render metrics exceed the receipt limit");return false;
    }
    return true;
existing:
    if (selected!=&out->existing) {
        /* The existing raw/final key may be a historical path of any valid length. */
        out->existing.key=selected->key;
    }
    memcpy(out->digest,selected->actual_digest,sizeof(out->digest));
    out->size=(uint64_t)selected->identity.st_size;
    return true;
}

void vr_local_render_free(vr_local_render_output *out) {
    (void)vr_storage_new_stream_abort(&out->stream,NULL);
    if (out->existing.fd>=0) close(out->existing.fd);
}
