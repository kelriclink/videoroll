#define _GNU_SOURCE
#include "subtitle_asr_worker.h"
#include "videoroll/subtitle_model_store.h"
#include "vr_model_registry.h"
#include "subtitle_asr_status.h"
#include "render_admission.h"
#include "videoroll/local_inference_devices.h"
#include <sys/file.h>
#include "subtitle_worker_memory.h"
#include "videoroll/subtitle_srt_codec.h"
#include <assert.h>
#include <arpa/inet.h>
#include "videoroll/subtitle_external.h"
#include <sys/stat.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define JOB "00000000-0000-4000-8000-000000000001"
#define TASK "00000000-0000-4000-8000-000000000002"
#define SHA "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define WORK "v2/sub/" TASK "/" JOB "/work/"
#define CHECK(x) do{if(!(x)){fprintf(stderr,"line %d %s %s\n",__LINE__,#x,err.message);abort();}}while(0)
static vr_error err;
static unsigned requests,downloads,hits,saves,screens,timings;
static char journal[512];
static bool restart_cuda;
static bool cancel_after_first,silence;
static yyjson_doc *parse(const char *s){yyjson_doc *d=yyjson_read(s,strlen(s),0);assert(d);return d;}
static int cleanup(const char *file,const struct stat *st,int type,struct FTW *ctx){
    (void)st;(void)type;(void)ctx;return remove(file);
}
static int audio_file(char *root){
    char path[256];snprintf(path,sizeof(path),"%s/audio.wav",root);
    int fd=open(path,O_CREAT|O_EXCL|O_RDWR|O_CLOEXEC,0600);assert(fd>=0);
    /* Three seconds of 16 kHz mono PCM. */
    const char header[]="RIFF\x24\x77\x01\0WAVEfmt \x10\0\0\0\1\0\1\0\x80\x3e\0\0\0\x7d\0\0\2\0\x10\0data\0\x77\x01\0";
    assert(sizeof(header)==45&&write(fd,header,44)==44&&!ftruncate(fd,96044));return fd;
}
bool __wrap_vr_subtitle_check(vr_subtitle_execution *s,bool force,vr_error *e){
    (void)force;
    if(s->paused||s->stale){vr_error_set(e,VR_ERROR_CONFLICT,"lease lost");return false;}
    return true;
}
static unsigned cancel_guards;
bool __wrap_vr_subtitle_guard(void *s,vr_error *e){
    if(cancel_guards&&!--cancel_guards)((vr_subtitle_execution *)s)->stale=true;
    return __wrap_vr_subtitle_check(s,false,e);
}
bool __wrap_vr_subtitle_record_assignment(vr_subtitle_execution *s,vr_error *e){return __wrap_vr_subtitle_guard(s,e);}
bool __wrap_vr_subtitle_report_progress(vr_subtitle_execution *s,unsigned percent,const vr_translation_progress *stats,vr_error *e){
    (void)stats;assert(percent<=100);return __wrap_vr_subtitle_guard(s,e);
}
void __wrap_vr_subtitle_log_window(vr_subtitle_execution *s,vr_subtitle_log_stage stage,unsigned i,unsigned n){
    (void)s;assert(i&&i<=n);if(stage==VR_SUBTITLE_LOG_ASR_REUSED)hits++;
}
bool __wrap_vr_subtitle_save_checkpoint(vr_subtitle_execution *s,const char *key,const char *data,size_t n,vr_error *e){
    assert(!s->stale&&!s->paused&&!strncmp(key,WORK,strlen(WORK)));
    if(!data)return true;
    if(!vr_storage_write_atomic(s->config->storage_root,key,data,n,e))return false;
    saves++;
    if(cancel_after_first){assert(s->window_progress==43);s->stale=true;}
    return true;
}
bool __wrap_vr_external_whisper_request(const vr_config *cfg,vr_db_pool *db,const char *task,
    const vr_external_whisper *p,int fd,uint64_t size,vr_storage_digest_guard guard,void *ctx,yyjson_doc **out,vr_error *e){
    (void)cfg;(void)db;(void)task;
    char magic[4];assert(size>44&&pread(fd,magic,4,0)==4&&guard(ctx,e));
    assert(!memcmp(magic,p->backend==VR_ASR_GROQ||p->backend==VR_ASR_GENERIC?"fLaC":"RIFF",4));
    requests++;
    *out=parse(p->backend==VR_ASR_CF?"{\"result\":{\"text\":\"cloud\",\"language\":\"en\"}}":
        p->start?"{\"segments\":[{\"start\":0.6,\"end\":1.4,\"text\":\"second\"}]}":
        "{\"language\":\"EN\",\"segments\":[{\"start\":0.2,\"end\":0.9,\"text\":\"first\"}]}");
    return true;
}
bool __wrap_vr_asr_infer(vr_subtitle_execution *s,const char *path,vr_asr_operation operation,yyjson_doc **out,vr_error *e){
    assert(!access(path,R_OK)&&__wrap_vr_subtitle_guard(s,e));
    if(operation==VR_ASR_SCREEN){
        screens++;
        *out=parse(silence?"{\"available\":true,\"spans\":[]}":"{\"available\":false}");
    }else if(operation==VR_ASR_TIMING){
        assert(!silence);timings++;
        *out=parse("{\"available\":true,\"spans\":[{\"start_ms\":100,\"end_ms\":900}]}");
    }
    else{
        assert(yyjson_is_str(yyjson_obj_get(s->profile.provider.local,"default_language")));
        char *body=NULL;
        assert(vr_subtitle_model_remove(NULL,NULL,false,"model",NULL,&body)==503);
        free(body);
        int reader=open(s->profile.model_path,O_DIRECTORY|O_RDONLY|O_CLOEXEC);
        assert(reader>=0&&!flock(reader,LOCK_SH|LOCK_NB));close(reader);
        if(s->profile.provider.backend==VR_ASR_CUDA){
            char name[512];snprintf(name,sizeof(name),"%s.cuda-batches.json",path);
            if(restart_cuda){
                strcpy(journal,name);
                int fd=open(name,O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,0600);
                assert(fd>=0&&write(fd,"{}",2)==2);close(fd);
                vr_error_set(e,VR_ERROR_UNAVAILABLE,"interrupted CUDA inference");return false;
            }
            assert(!strcmp(name,journal)&&!access(name,R_OK));
        }
        requests++;*out=parse("{\"segments\":[{\"start\":0.1,\"end\":1,\"text\":\"local\"}]}");
    }
    return true;
}
bool __wrap_vr_youtube_caption_fetch(vr_db_pool *db,const vr_config *cfg,const char *url,const char *target,
    const char *mode,vr_storage_digest_guard guard,void *ctx,char **selection,char **cues,vr_error *e){
    (void)db;(void)cfg;(void)url;(void)mode;downloads++;assert(guard(ctx,e));
    if(strcmp(target,"zh"))return false;
    *selection=strdup("{\"language\":\"zh\",\"reason\":\"target\",\"source\":\"subtitles\"}");
    const char srt[]="1\n00:00:01,000 --> 00:00:05,000\n原字幕\n\n2\n00:00:06,000 --> 00:00:07,000\nextra\n";
    size_t n;return vr_subtitle_parse_srt(srt,strlen(srt),cues,&n,e);
}

static yyjson_doc *checkpoint(vr_external_whisper *p,const char *body,double seconds){
    yyjson_doc *reply=parse(body);char *raw=NULL;size_t n=0;
    CHECK(vr_external_transcript_checkpoint(yyjson_doc_get_root(reply),p,seconds,SHA,NULL,NULL,&raw,&n,&err));
    yyjson_doc *d=parse(raw);free(raw);yyjson_doc_free(reply);return d;
}
static void routing(void){
    vr_config cfg={0};
    setenv("SUBTITLE_GROQ_WHISPER_API_KEY","synthetic-groq",1);
    setenv("SUBTITLE_CLOUDFLARE_API_KEY","synthetic-cf",1);
    setenv("SUBTITLE_EXTERNAL_WHISPER_API_KEY","synthetic-whisper",1);
    struct route {const char *raw;vr_asr_backend backend;double window,overlap;} cases[]={
        {"{\"default_engine\":\"external-whisper\",\"external_whisper\":{\"base_url\":\"http://127.0.0.1:8000/v1\"}}",VR_ASR_EXTERNAL,0,0},
        {"{\"default_engine\":\"groq-whisper\"}",VR_ASR_GROQ,45,5},
        {"{\"default_engine\":\"cloudflare-workers-ai\",\"cloudflare_workers_ai\":{\"account_id\":\"acct\"}}",VR_ASR_CF,30,0},
        {"{\"default_engine\":\"auto-local\",\"default_language\":\"ja\"}",VR_ASR_CUDA,120,5},
        {"{\"default_engine\":\"cuda-whisper\"}",VR_ASR_CUDA,120,5},
        {"{\"default_engine\":\"openvino\"}",VR_ASR_OV,120,5},
        {"{\"default_model\":\"custom\"}",VR_ASR_GENERIC,45,4}
    };
    for(size_t i=0;i<sizeof(cases)/sizeof(*cases);i++){
        vr_external_subtitle_profile a={.config=&cfg,.raw={.fd=-1},.provider={.language="auto"}};
        if(cases[i].backend==VR_ASR_GENERIC)cfg.asr_endpoint="https://example.invalid/transcribe";
        CHECK(vr_subtitle_resolve_asr(&a,cases[i].raw,&err));
        vr_external_whisper *p=&a.provider;
        assert(p->engine&&p->backend==cases[i].backend&&p->window==cases[i].window&&p->overlap==cases[i].overlap);
        if(p->backend==VR_ASR_EXTERNAL)assert(!strcmp(p->endpoint,"http://127.0.0.1:8000/v1/audio/transcriptions")&&p->options);
        if(p->backend==VR_ASR_GENERIC)assert(!strcmp(p->model,"custom")&&!strcmp(p->endpoint,cfg.asr_endpoint));
        if(p->backend==VR_ASR_CF)assert(strstr(p->endpoint,"/acct/ai/run/@cf/")&&!strcmp(p->secret,"synthetic-cf"));
        if(p->backend==VR_ASR_GROQ)assert(!strcmp(p->secret,"synthetic-groq")&&p->options);
        if(p->automatic)assert(!strcmp(p->language,"ja"));
        char fingerprint[65],again[65];
        CHECK(vr_external_transcript_fingerprint(p,SHA,100,fingerprint,&err));p->secret="rotated";
        CHECK(vr_external_transcript_fingerprint(p,SHA,100,again,&err));assert(!strcmp(fingerprint,again));
        vr_external_subtitle_profile_free(&a);
    }
    vr_external_subtitle_profile invalid={.config=&cfg,.raw={.fd=-1},.provider={.language="auto"}};
    char deep[300]="{\"ignored\":";
    memset(deep+11,'[',127);memset(deep+138,']',127);deep[265]='}';
    assert(!vr_subtitle_resolve_asr(&invalid,deep,&err)&&!invalid.provider.engine);vr_error_clear(&err);
    vr_external_subtitle_profile_free(&invalid);
    assert(!vr_external_whisper_url("http://example.invalid/v1",&err));vr_error_clear(&err);
    assert(!vr_external_whisper_url("https://name:pass@example.invalid/v1",&err));vr_error_clear(&err);
}
static void timeline(void){
    vr_asr_timeline t={0};vr_external_whisper p={.backend=VR_ASR_CUDA,.total=8,.window=5,.overlap=2,.language="auto"};
    yyjson_doc *d=checkpoint(&p,"{\"segments\":[{\"start\":3,\"end\":4,\"text\":\"你好Ａ\",\"words\":["
        "{\"start\":3,\"end\":3.5,\"word\":\"你好\"},{\"start\":3.5,\"end\":4,\"word\":\"Ａ\"}]}]}",5);
    assert(!vr_asr_timeline_append(&t,yyjson_doc_get_root(d),&p,5,"bad",&err)&&!t.count);
    vr_error_clear(&err);CHECK(vr_asr_timeline_append(&t,yyjson_doc_get_root(d),&p,5,SHA,&err));yyjson_doc_free(d);
    assert(t.word_count==2);p.start=3;
    d=checkpoint(&p,"{\"segments\":[{\"start\":0,\"end\":1.5,\"text\":\"你好a世界\",\"words\":["
        "{\"start\":0,\"end\":0.5,\"word\":\"你好\"},{\"start\":0.5,\"end\":1,\"word\":\"a\"},"
        "{\"start\":1,\"end\":1.5,\"word\":\"世界\"}]}]}",5);
    CHECK(vr_asr_timeline_append(&t,yyjson_doc_get_root(d),&p,5,SHA,&err));yyjson_doc_free(d);
    assert(!t.fallback&&t.word_count==3&&t.words[2].start==4);
    vr_asr_overlap_cue *out=NULL;size_t n=0;char *lang=NULL;
    CHECK(vr_asr_timeline_finish(&t,&p,&out,&n,&lang,&err));assert(n&&out[n-1].end_ms==4500);
    vr_asr_overlap_typed_free(out,n);free(lang);vr_asr_timeline_clear(&t);
    p=(vr_external_whisper){.backend=VR_ASR_EXTERNAL,.total=5,.language="auto"};
    d=checkpoint(&p,"{\"segments\":[{\"start\":0,\"end\":1,\"text\":\"voice\"}],\"timing_vad\":{\"available\":true,"
        "\"spans\":[{\"start_ms\":100,\"end_ms\":850}]}}",5);
    yyjson_val *ranges=yyjson_obj_get(yyjson_doc_get_root(d),"vad_spans");assert(yyjson_arr_size(ranges)==1);
    CHECK(vr_asr_timeline_append(&t,yyjson_doc_get_root(d),&p,5,SHA,&err));vr_asr_timeline_clear(&t);
    yyjson_set_uint(yyjson_arr_get(yyjson_arr_get(ranges,0),1),5001);
    assert(!vr_asr_timeline_append(&t,yyjson_doc_get_root(d),&p,5,SHA,&err)&&!t.count);
    yyjson_doc_free(d);vr_error_clear(&err);
    yyjson_doc *untimed=parse("{\"text\":\"unanchored\"}");char *raw=NULL;size_t bytes=0;
    assert(!vr_external_transcript_checkpoint(yyjson_doc_get_root(untimed),&p,5,SHA,NULL,NULL,&raw,&bytes,&err));
    assert(!raw&&!bytes&&err.code==VR_ERROR_UNAVAILABLE);vr_error_clear(&err);yyjson_doc_free(untimed);
    p.backend=VR_ASR_OV;p.total=10;
    d=checkpoint(&p,"{\"segments\":[{\"start\":0,\"end\":9,\"text\":\"oops\"}]}",10);
    CHECK(vr_asr_timeline_append(&t,yyjson_doc_get_root(d),&p,10,SHA,&err));yyjson_doc_free(d);
    CHECK(vr_asr_timeline_finish(&t,&p,&out,&n,&lang,&err));assert(!n);
    vr_asr_overlap_typed_free(out,n);free(lang);vr_asr_timeline_clear(&t);
}

/* A segment without word timings takes the production cue fallback, not the
 * synthetic overlap oracle. Check the final receipt as well as the timeline. */
static void single_segment(vr_subtitle_execution *s,bool openvino,const char *text,unsigned ms){
    vr_external_subtitle_profile profile={.raw={.digest=SHA},.target="zh",
        .provider={.backend=openvino?VR_ASR_OV:VR_ASR_EXTERNAL,.total=10,.language="auto",.model="model"}};
    vr_external_whisper *p=&profile.provider;
    char reply[512];
    int bytes=snprintf(reply,sizeof(reply),"{\"segments\":[{\"start\":0,\"end\":%u.%03u,\"text\":\"%s\"}]}",ms/1000,ms%1000,text);
    assert(bytes>0&&(size_t)bytes<sizeof(reply));
    yyjson_doc *doc=checkpoint(p,reply,p->total);
    vr_asr_timeline t={0};vr_asr_overlap_cue *rows=NULL;size_t n=0;char *lang=NULL;
    CHECK(vr_asr_timeline_append(&t,yyjson_doc_get_root(doc),p,p->total,SHA,&err));
    yyjson_doc_free(doc);
    CHECK(vr_asr_timeline_finish(&t,p,&rows,&n,&lang,&err));
    assert(n==1&&rows[0].end_ms==ms&&!strcmp(rows[0].text,text));
    vr_subtitle_output output={0};vr_video_probe probe={.has_audio=true};
    CHECK(vr_subtitle_output_prepare(&profile,&s->lease,&probe,rows,NULL,n,lang,NULL,&output,&err));
    assert(strstr(output.receipt,"\"no_speech\":false")&&output.srt.data&&strstr(output.srt.data,text));
    vr_subtitle_output_free(&output);vr_asr_overlap_typed_free(rows,n);free(lang);vr_asr_timeline_clear(&t);
}
static void unicode_segments(vr_subtitle_execution *s){
    single_segment(s,false,"café",1600);
    single_segment(s,false,"Hello — world",1600);
    single_segment(s,false,"한국어",1600);
    vr_asr_overlap_cue pair[]={{.text="café",.end_ms=1000},{.text="cafè",.start_ms=100,.end_ms=1100}};
    vr_asr_overlap_cue *rows=NULL;size_t n=0;
    assert(vr_asr_overlap_reconcile_typed(pair,2,&rows,&n));
    assert(n==1&&!strcmp(rows[0].text,"café cafè"));
    vr_asr_overlap_typed_free(rows,n);rows=NULL;
    pair[0].text="bad\xc3";
    assert(!vr_asr_overlap_reconcile_typed(pair,1,&rows,&n)&&!rows&&!n);
    const char *zh="这是一个完整的句子，今天我们一起去公园散步吧。";
    single_segment(s,true,zh,3999);
    single_segment(s,true,zh,4000);
    single_segment(s,true,zh,8000);
    single_segment(s,true,"おはようございます",8000);
    single_segment(s,true,"오늘은공원에갑니다",8000);
}

static void windows(vr_subtitle_execution *s,int fd){
    vr_asr_overlap_cue *rows=NULL;size_t n=0;char *lang=NULL;
    s->profile.provider=(vr_external_whisper){.backend=VR_ASR_GROQ,.language="auto",.model="model",.window=2,.overlap=0.5};
    cancel_after_first=true;
    assert(!vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err)&&s->stale&&requests==1&&saves==1);
    s->stale=false;cancel_after_first=false;vr_error_clear(&err);
    for(unsigned i=0;i<3;i++){
        if(i==2)CHECK(vr_storage_write_atomic(s->config->storage_root,WORK "asr-00001.json","{}",2,&err));
        CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));
        assert(n==2&&rows[1].start_ms==2100&&!lang&&s->window_progress==55);
        assert(requests==(i==2?3U:2U));vr_asr_overlap_typed_free(rows,n);free(lang);
    }
    assert(hits==4);
    s->profile.provider.backend=VR_ASR_CF;s->profile.provider.overlap=0;
    CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));assert(requests==5&&n&&rows[n-1].end_ms==3000);
    vr_asr_overlap_typed_free(rows,n);free(lang);
    s->profile.provider.backend=VR_ASR_GROQ;silence=true;
    setenv("VIDEOROLL_C_ASR_VAD","1",1);
    CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));assert(!n&&requests==5);
    vr_asr_overlap_typed_free(rows,n);free(lang);
    vr_subtitle_output output={0};vr_video_probe probe={.has_audio=true};
    CHECK(vr_subtitle_output_prepare(&s->profile,&s->lease,&probe,NULL,NULL,0,NULL,NULL,&output,&err));
    assert(strstr(output.receipt,"no_credible_segments")&&!output.srt.data);vr_subtitle_output_free(&output);
    setenv("VIDEOROLL_C_ASR_VAD","0",1);silence=false;
    s->profile.provider.backend=VR_ASR_GENERIC;
    CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));assert(n==2&&requests==7);
    vr_asr_overlap_typed_free(rows,n);free(lang);
    assert(screens==2&&!timings);
    s->profile.provider=(vr_external_whisper){.backend=VR_ASR_EXTERNAL,.language="auto",.model="whisper"};
    CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));
    assert(n==1&&requests==8&&s->profile.provider.window==3&&!strcmp(lang,"en"));
    vr_asr_overlap_typed_free(rows,n);free(lang);
    setenv("VIDEOROLL_C_ASR_VAD","1",1);
    s->profile.provider=(vr_external_whisper){.backend=VR_ASR_GROQ,.language="auto",.model="groq",.window=45,.overlap=5};
    CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));
    assert(n==1&&requests==9&&screens==3&&timings==1);
    vr_asr_overlap_typed_free(rows,n);free(lang);
    const char *root=s->config->storage_root;
    setenv("SUBTITLE_WHISPER_MODEL_DIR",root,1);setenv("VIDEOROLL_V2_CUDA_ASR_BRIDGE","/usr/bin/true",1);
    CHECK(vr_storage_write_atomic(root,"model/model.bin","x",1,&err));
    CHECK(vr_storage_write_atomic(root,"model/config.json","{}",2,&err));
    setenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES","1",1);
    char executable[512];snprintf(executable,sizeof(executable),"%s/inference",root);
    int runtime=open(executable,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0700);
    assert(runtime>=0&&write(runtime,"v1",2)==2);
    setenv("VIDEOROLL_C_INFERENCE",executable,1);
    int root_fd=open(root,O_DIRECTORY|O_RDONLY|O_CLOEXEC);
    int model_fd=openat(root_fd,"model",O_DIRECTORY|O_RDONLY|O_CLOEXEC);
    char digest[65];assert(model_fd>=0);close(root_fd);
    CHECK(vr_model_revision(model_fd,true,NULL,NULL,digest,&err));
    s->profile.settings=parse("{\"default_language\":\"zh\"}");
    s->profile.provider=(vr_external_whisper){.backend=VR_ASR_OV,.model="model",.language="auto",.window=120,.overlap=5};
    CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));
    assert(n==1&&requests==10&&timings==2);vr_asr_overlap_typed_free(rows,n);free(lang);
    char legacy[65],current[65],*saved=NULL;size_t size=0;
    CHECK(vr_asr_legacy_fingerprint(&s->profile.provider,SHA,3,legacy,&err));
    CHECK(vr_external_transcript_fingerprint(&s->profile.provider,SHA,3,current,&err));
    CHECK(vr_storage_read_file(root,WORK "asr-00000.json",65536,&saved,&size,&err));
    const char *registry=yyjson_get_str(yyjson_obj_get(s->profile.provider.local,"model_registry_revision"));
    assert(registry&&strlen(registry)==64&&strstr(saved,registry));
    char *hash=strstr(saved,current);assert(hash&&strcmp(legacy,current));memcpy(hash,legacy,64);
    CHECK(vr_storage_write_atomic(root,WORK "asr-00000.json",saved,size,&err));free(saved);
    free(s->profile.model_path);s->profile.model_path=NULL;yyjson_doc_free(s->profile.local);s->profile.local=NULL;
    s->profile.provider.local=NULL;
    CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));
    assert(n==1&&requests==10&&timings==2);vr_asr_overlap_typed_free(rows,n);free(lang);
    CHECK(vr_storage_read_file(root,WORK "asr-00000.json",65536,&saved,&size,&err));
    assert(strstr(saved,current));free(saved);
    /* The migrated checkpoint was timed. Switching off and then back on must
     * both miss, but a second identical untimed run must reuse its window. */
    setenv("VIDEOROLL_C_ASR_VAD","0",1);
    char off[65],legacy_off[65];
    CHECK(vr_external_transcript_fingerprint(&s->profile.provider,SHA,3,off,&err));
    CHECK(vr_asr_legacy_fingerprint(&s->profile.provider,SHA,3,legacy_off,&err));
    assert(strcmp(current,off)&&strcmp(legacy,legacy_off));
    for(unsigned i=0;i<3;i++){
        if(i==2)setenv("VIDEOROLL_C_ASR_VAD","1",1);
        free(s->profile.model_path);s->profile.model_path=NULL;yyjson_doc_free(s->profile.local);s->profile.local=NULL;
        s->profile.provider.local=NULL;
        CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));
        assert(n==1&&requests==(i==2?12U:11U)&&timings==(i==2?3U:2U));
        vr_asr_overlap_typed_free(rows,n);free(lang);
    }
    /* Same path, file inode, size, and directory mtime. In-place edits must
     * invalidate both the loaded process and the saved window. */
    for(int i=0;i<3;i++){
        char *old=strdup(s->profile.local_identity);
        if(i==2)assert(pwrite(runtime,"v2",2,0)==2);
        else{
            int member=openat(model_fd,i?"config.json":"model.bin",O_WRONLY|O_CLOEXEC);
            assert(member>=0&&pwrite(member,i?"[]":"y",i?2:1,0)==(i?2:1));close(member);
        }
        free(s->profile.model_path);s->profile.model_path=NULL;yyjson_doc_free(s->profile.local);s->profile.local=NULL;
        s->profile.provider.local=NULL;
        CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));
        assert(n==1&&requests==13U+(unsigned)i&&strcmp(old,s->profile.local_identity));free(old);
        vr_asr_overlap_typed_free(rows,n);free(lang);
    }
    close(runtime);unsetenv("VIDEOROLL_C_INFERENCE");
    assert(!flock(model_fd,LOCK_EX|LOCK_NB));close(model_fd);
    free(s->profile.model_path);s->profile.model_path=NULL;yyjson_doc_free(s->profile.local);s->profile.local=NULL;
    s->profile.provider=(vr_external_whisper){.backend=VR_ASR_CUDA,.automatic=true,.language="zh",.model="model",.window=120};
    setenv("VIDEOROLL_V2_CUDA_ASR_PYTHON",root,1);
    assert(!vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err)&&err.code==VR_ERROR_INVALID_CONFIGURATION);
    free(s->profile.model_path);s->profile.model_path=NULL;vr_error_clear(&err);
    setenv("VIDEOROLL_V2_CUDA_ASR_PYTHON","/usr/bin/true",1);
    restart_cuda=true;
    assert(!vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err)&&*journal&&!access(journal,R_OK));
    restart_cuda=false;vr_error_clear(&err);strcpy(s->lease.lease_token,JOB);
    free(s->profile.model_path);s->profile.model_path=NULL;yyjson_doc_free(s->profile.local);s->profile.local=NULL;
    s->profile.provider.model="model";s->profile.provider.local=NULL;
    CHECK(vr_asr_windows(s,fd,96044,3,&rows,&n,&lang,&err));assert(access(journal,F_OK)!=0);
    assert(n==1&&requests==16&&timings==6&&s->profile.provider.model[0]=='/');
    vr_asr_overlap_typed_free(rows,n);free(lang);
    char *body=NULL;
    assert(vr_subtitle_model_remove(NULL,NULL,false,"model",NULL,&body)==200);free(body);
}
bool __real_vr_asr_infer(vr_subtitle_execution *,const char *,vr_asr_operation,yyjson_doc **,vr_error *);
static void admission(vr_subtitle_execution *s){
    const char *root=s->config->storage_root;int slot=-1,lane=-1;
    unsetenv("VIDEOROLL_V2_ASR_RENDER_DEVICE_GPU_1");unsetenv("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_LOCK");
    setenv("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_SLOTS","1",1);
    assert(!vr_asr_admit(s,"GPU.1",false,true,&slot,&lane,&err)&&err.code==VR_ERROR_INVALID_CONFIGURATION);
    vr_error_clear(&err);setenv("VIDEOROLL_V2_ASR_RENDER_DEVICE_GPU_1","/dev/null",1);
    struct stat st;assert(!stat("/dev/null",&st));
    CHECK(vr_asr_admit(s,"GPU.1",false,true,&slot,&lane,&err));assert(slot>=0&&lane>=0);
    char amount[16]={0};assert(pread(lane,amount,15,0)==5&&!strcmp(amount,"4400\n"));
    int extra,second;cancel_guards=2;
    assert(!vr_asr_admit(s,"GPU.1",false,true,&extra,&second,&err)&&s->stale&&extra<0&&second<0);
    s->stale=false;vr_error_clear(&err);
    int render=vr_render_admit_vaapi(root,st.st_rdev,TASK,0,3,vr_subtitle_guard,s,&err);
    assert(render>=0);cancel_guards=2;
    assert(vr_render_admit_asr(root,st.st_rdev,JOB,true,vr_subtitle_guard,s,&err)<0&&s->stale);
    close(render);s->stale=false;vr_error_clear(&err);
    second=vr_render_admit_asr(root,st.st_rdev,JOB,true,vr_subtitle_guard,s,&err);
    assert(second>=0&&pread(second,amount,15,0)==5&&!strcmp(amount,"2400\n"));
    close(second);close(lane);close(slot);
    CHECK(vr_asr_admit(s,"GPU.1",false,true,&slot,&lane,&err));close(lane);close(slot);
}
static void verify_status(const char *root,bool active){
    char path[512];snprintf(path,sizeof path,"%s/%s",root,VR_ASR_STATUS_FILE);
    int fd=open(path,O_RDONLY|O_CLOEXEC);assert(fd>=0);
    struct stat st;assert(!fstat(fd,&st)&&!(st.st_mode&077));
    assert((flock(fd,LOCK_SH|LOCK_NB)<0)==active);
    yyjson_doc *doc=yyjson_read_file(path,0,NULL,NULL);assert(doc);
    yyjson_val *r=yyjson_obj_get(yyjson_doc_get_root(doc),"result");
    assert(yyjson_is_true(yyjson_obj_get(yyjson_obj_get(r,"cuda_runtime"),"loaded")));
    assert(yyjson_is_true(yyjson_obj_get(r,"vad_resident")));
    yyjson_val *cuda=yyjson_arr_get(yyjson_obj_get(r,"backends"),1);
    assert(yyjson_get_uint(yyjson_obj_get(cuda,"completed"))==4);
    assert(yyjson_get_uint(yyjson_obj_get(cuda,"failed"))==3);
    assert(yyjson_get_uint(yyjson_obj_get(cuda,"canceled"))==1);
    yyjson_doc_free(doc);close(fd);
}
static void frames(vr_subtitle_execution *s){
    const char *root=s->config->storage_root;
    char bridge[512],wav[512];snprintf(bridge,sizeof bridge,"%s/test.py",root);snprintf(wav,sizeof wav,"%s/audio.wav",root);
    static const char script[]=
        "import os,sys,json,struct,time\n"
        "assert sys.argv[1:]==['--serve'] and 'DATABASE_URL' not in os.environ\n"
        "assert os.environ['HF_HUB_OFFLINE']=='1' and os.environ['VIDEOROLL_CUDA_ASR_GPU_LOCK'].endswith('.videoroll-native-gpu.lock')\n"
        "f=sys.stdin.buffer\n"
        "while h:=f.read(4):\n"
        " r=json.loads(f.read(int.from_bytes(h,'big')))\n"
        " if r['kind']=='status':\n"
        "  b=json.dumps({'ok':True,'result':{'loaded':True,'resident':True}}).encode();os.write(1,len(b).to_bytes(4,'big')+b);continue\n"
        " assert r['kind']=='asr' and r['engine']=='cuda-whisper' and r['job_id']=='" JOB "'\n"
        " a=r['audio']\n"
        " if a=='short': os.write(1,b'\\0\\0\\0\\x10x');break\n"
        " if a=='large': os.write(1,b'\\xff'*4);break\n"
        " if a=='wait': time.sleep(30)\n"
        " b=json.dumps({'ok':False,'error':'cuda_gpu_not_ready'} if a=='gpu' else {'ok':True,'result':{'pid':os.getpid(),'segments':[]}}).encode()\n"
        " for byte in struct.pack('!I',len(b))+b: os.write(1,bytes([byte]))\n";
    CHECK(vr_storage_write_atomic(root,"test.py",script,sizeof script-1,&err));
    setenv("VIDEOROLL_V2_CUDA_ASR_PYTHON","/usr/bin/python3",1);
    setenv("VIDEOROLL_V2_CUDA_ASR_BRIDGE",bridge,1);
    setenv("VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE","/no/rust/helper",1);
    setenv("VIDEOROLL_C_ASR_BROKER","/no/rust/broker",1);
    setenv("DATABASE_URL","not-for-inference",1);
    vr_asr_runtime_start(root);
    yyjson_doc *d=NULL;uint64_t first=0;
    for(unsigned i=0;i<3;i++){
        CHECK(__real_vr_asr_infer(s,wav,VR_ASR_TRANSCRIBE,&d,&err));
        uint64_t pid=yyjson_get_uint(yyjson_obj_get(yyjson_doc_get_root(d),"pid"));
        assert(pid&&(i==0||((pid==first)==(i==1))));first=pid;yyjson_doc_free(d);
        if(i==1){free(s->profile.local_identity);s->profile.local_identity=strdup("new-model");}
    }
    const char *failures[]={"gpu","large","short","wait"};
    for(int i=0;i<4;i++){
        if(i==3)cancel_guards=5;
        assert(!__real_vr_asr_infer(s,failures[i],VR_ASR_TRANSCRIBE,&d,&err)&&!d);
        assert(err.code==(i==3?VR_ERROR_CONFLICT:VR_ERROR_UNAVAILABLE));
        if(!i)assert(!strcmp(err.message,"cuda_gpu_not_ready"));
        s->stale=false;vr_error_clear(&err);assert(!vr_asr_runtime_poll());
    }
    CHECK(__real_vr_asr_infer(s,wav,VR_ASR_TRANSCRIBE,&d,&err));yyjson_doc_free(d);
    for(int i=0;i<2;i++){
        CHECK(__real_vr_asr_infer(s,wav,i?VR_ASR_TIMING:VR_ASR_SCREEN,&d,&err));
        assert(yyjson_is_true(yyjson_obj_get(yyjson_doc_get_root(d),"available")));
        assert(!yyjson_arr_size(yyjson_obj_get(yyjson_doc_get_root(d),"spans")));yyjson_doc_free(d);
    }
    assert(vr_asr_runtime_poll());verify_status(root,true);
    vr_asr_runtime_close();assert(!vr_asr_runtime_poll());verify_status(root,false);
    if(getenv("VR_TEST_OPENVINO_DEVICES")){
        vr_json_document *devices=NULL;vr_json_value list=NULL;
        CHECK(vr_local_inference_devices(NULL,&devices,&list,&err));
        assert(vr_json_value_size(devices,list)>0);vr_json_document_free(devices);
        puts("C API OpenVINO device discovery passed");
    }
    if(getenv("VR_TEST_CUDA_SILENCE")){
        unsetenv("VIDEOROLL_V2_CUDA_ASR_BRIDGE");unsetenv("VIDEOROLL_V2_CUDA_ASR_PYTHON");
        CHECK(__real_vr_asr_infer(s,wav,VR_ASR_TRANSCRIBE,&d,&err));
        assert(!strcmp(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(d),"gpu_admission")),"no_speech"));
        yyjson_doc_free(d);vr_asr_runtime_close();puts("CUDA bridge silence and VAD passed");
    }
    vr_external_whisper old=s->profile.provider;
    yyjson_doc *ov=parse("{\"kind\":\"asr\",\"engine\":\"openvino\",\"device\":\"CPU\"}");
    s->profile.provider.backend=VR_ASR_OV;s->profile.provider.local=yyjson_doc_get_root(ov);
    setenv("VIDEOROLL_V2_LOCAL_INFERENCE_IDLE_SECONDS","1",1);
    CHECK(__real_vr_asr_infer(s,wav,VR_ASR_TRANSCRIBE,&d,&err));
    assert(yyjson_is_arr(yyjson_obj_get(yyjson_doc_get_root(d),"segments")));yyjson_doc_free(d);
    sleep(1);assert(!vr_asr_runtime_poll());yyjson_doc_free(ov);s->profile.provider=old;
}
bool __wrap_vr_settings_youtube_runtime_input_json(const vr_config *config,vr_db_pool *db,
    char **cookies,size_t *cn,char **proxy,size_t *pn,bool *enabled,bool *compat,vr_error *e){
    (void)config;(void)db;(void)e;*cookies=*proxy=NULL;*cn=*pn=0;*enabled=false;*compat=true;return true;
}
bool __real_vr_youtube_caption_fetch(vr_db_pool *,const vr_config *,const char *,const char *,const char *,
    vr_storage_digest_guard,void *,char **,char **,vr_error *);
static void caption_process(vr_subtitle_execution *s){
    vr_config cfg=*s->config;char binary[256];snprintf(binary,sizeof(binary),"%s/downloader",cfg.storage_root);
    const char script[]="#!/bin/sh\nset -eu\n"
        "case \"$*\" in *skip=translated_subs*'https://www.youtube.com/watch?v=abcdefghijk') ;; *) exit 4;; esac\n"
        "case \"$*\" in *--dump-single-json*) echo '{\"id\":\"abcdefghijk\",\"language\":\"en\",\"duration\":0.000000000000001,"
        "\"subtitles\":{\"zh\":[{\"ext\":\"vtt\"}]},\"automatic_captions\":{\"en\":[{\"ext\":\"vtt\"}]}}';exit 0;; esac\n"
        "while test $# -gt 1; do case $1 in --output) file=$2;; --write-subs) lang=zh;; --write-auto-subs) lang=en;; esac; shift; done\n"
        "printf '1\\n00:00:00,000 --> 00:00:01,000\\nhello\\n' > \"$(dirname \"$file\")/track.$lang.srt\"\n";
    CHECK(vr_storage_write_atomic(cfg.storage_root,"downloader",script,strlen(script),&err));assert(!chmod(binary,0700));
    cfg.download_binary=binary;unsetenv("YOUTUBE_EXTRACTOR_ARGS_JSON");
    for(int i=0;i<2;i++){
        char *selection=NULL,*rows=NULL;
        CHECK(__real_vr_youtube_caption_fetch((vr_db_pool *)s,&cfg,"https://www.youtube.com/watch?v=abcdefghijk","zh",
            i?"auto_source":"target",__wrap_vr_subtitle_guard,s,&selection,&rows,&err));
        assert(strstr(selection,i?"automatic_captions":"subtitles")&&strstr(rows,"hello"));free(selection);free(rows);
    }
}
static void captions(vr_subtitle_execution *s){
    vr_external_subtitle_profile *p=&s->profile;p->source_url="https://www.youtube.com/watch?v=abcdefghijk";p->youtube_mode="target";
    for(unsigned i=0;i<3;i++){
        vr_asr_overlap_cue *rows=NULL;size_t n=0;char *lang=NULL;
        p->translate=p->bilingual=true;p->target=i==2?"fr":"zh";
        CHECK(vr_subtitle_preferred_captions(s,3,&rows,&n,&lang,&err));
        if(i<2)assert(downloads==1&&n==1&&rows[0].end_ms==3000&&!p->translate&&!p->bilingual&&!strcmp(lang,"zh"));
        else assert(downloads==2&&!n&&p->translate&&p->bilingual);
        yyjson_doc_free(p->selection);p->selection=NULL;vr_asr_overlap_typed_free(rows,n);free(lang);
    }
}
static unsigned chats;
yyjson_doc *__wrap_vr_subtitle_memory_recall(vr_db_pool *db,const char *task,const char *lang,
    const char *domain,const vr_translation_rows *batch,size_t start,vr_error *e){
    (void)db;(void)task;(void)lang;(void)domain;(void)batch;(void)start;(void)e;
    return NULL;
}
bool __wrap_vr_subtitle_remember(vr_subtitle_execution *s,const char *domain,const vr_asr_overlap_cue *source,
    const vr_asr_overlap_cue *target,size_t count,vr_error *e){
    (void)domain;assert(count==2&&source&&target);return __wrap_vr_subtitle_guard(s,e);
}
bool __wrap_vr_subtitle_chat_request(vr_db_pool *db,const vr_native_subtitle_lease *lease,const vr_model_provider *p,
    const char *operation,const char *payload,vr_storage_digest_guard guard,void *ctx,vr_model_result *result,vr_error *e){
    (void)db;(void)lease;assert(guard(ctx,e)&&!strcmp(p->api_type,"index_translate"));
    yyjson_doc *d=parse(payload);
    yyjson_val *messages=yyjson_obj_get(yyjson_doc_get_root(d),"messages");
    const char *raw=yyjson_get_str(yyjson_obj_get(yyjson_arr_get_last(messages),"content"));
    assert(raw&&strstr(raw,"\"idx\"")&&strstr(raw,"hello"));
    yyjson_doc_free(d);chats++;
    assert(!strcmp(operation,"index_translate"));
    *result=(vr_model_result){.outcome=VR_MODEL_SUCCESS,.status=200};
    result->envelope=parse(chats==1?"{\"choices\":[{\"message\":{\"content\":\"{\\\"translations\\\":[]}\"}}]}":
        chats==2?"{\"choices\":[{\"message\":{\"content\":\"{\\\"translations\\\":[{\\\"idx\\\":1,\\\"text\\\":\\\"你好\\\"}]}\"}}]}":
        "{\"choices\":[{\"message\":{\"content\":\"{\\\"translations\\\":[{\\\"idx\\\":2,\\\"text\\\":\\\"大家好\\\"}]}\"}}]}");
    return true;
}
yyjson_doc *__wrap_vr_subtitle_rag_snapshot(const vr_external_subtitle_profile *p){
    (void)p;return parse("{}");
}
static void bilingual_output(vr_subtitle_execution *s){
    vr_external_subtitle_profile *p=&s->profile;p->target="zh";p->translate=p->bilingual=p->export_ass=true;p->scales[0]=p->scales[1]=100;
    vr_asr_overlap_cue src={.start_ms=100,.end_ms=1500,.text="hello"};
    p->profile=parse("{\"translate_provider\":\"mock\",\"translate_style\":\"自然\"}");p->translation_settings=parse("{}");
    unsigned before=saves;
    for(int i=0;i<2;i++){
        vr_asr_overlap_cue *rows=NULL;yyjson_doc *meta=NULL;
        CHECK(vr_subtitle_translate_rows(s,&src,1,&rows,&meta,&err));
        assert(rows&&meta&&!strcmp(rows[0].text,"[zh] hello")&&!strcmp(rows[0].secondary_text,"hello")&&saves==before+1);
        vr_subtitle_output out={0};
        vr_video_probe probe={.has_audio=true,.width=1280,.height=720};
        CHECK(vr_subtitle_output_prepare(p,&s->lease,&probe,&src,rows,1,"en",yyjson_doc_get_root(meta),&out,&err));
        assert(out.ass.data&&strstr(out.ass.data,"Dialogue:")&&strstr(out.srt.data,"[zh]")&&!strstr(out.legacy.data,"[zh]")&&strstr(out.final.data,"[zh]"));
        vr_subtitle_output_free(&out);vr_asr_overlap_typed_free(rows,1);yyjson_doc_free(meta);
    }
    yyjson_doc_free(p->profile);p->profile=parse("{\"translate_provider\":\"index_translate\",\"translate_style\":\"自然\"}");
    unsetenv("VIDEOROLL_V2_INDEX_ENDPOINT");
    vr_asr_overlap_cue input[]={src,{.start_ms=1600,.end_ms=2700,.text="hello everyone"}},*rows=NULL;
    yyjson_doc *meta=NULL;
    CHECK(vr_subtitle_translate_rows(s,input,2,&rows,&meta,&err));
    assert(chats==3&&!strcmp(rows[0].text,"你好")&&!strcmp(rows[1].text,"大家好"));
    vr_asr_overlap_typed_free(rows,2);yyjson_doc_free(meta);
    CHECK(vr_subtitle_translate_rows(s,input,2,&rows,&meta,&err));assert(chats==3);
    vr_asr_overlap_typed_free(rows,2);yyjson_doc_free(meta);
}
int main(void){
    char root[]="/tmp/vr-subtitle-asr-XXXXXX";assert(mkdtemp(root));
    setenv("VIDEOROLL_C_ASR_VAD","0",1);
    vr_config cfg={.storage_root=root,.ffmpeg_binary="/usr/bin/ffmpeg"};
    vr_subtitle_execution s={.config=&cfg,.lease={.task_id=TASK,.job_id=JOB,.lease_token=TASK},
        .profile={.config=&cfg,.raw={.fd=-1,.digest=SHA},.target="zh"}};
    int fd=audio_file(root);
    routing();timeline();unicode_segments(&s);windows(&s,fd);admission(&s);frames(&s);caption_process(&s);captions(&s);bilingual_output(&s);
    close(fd);vr_external_subtitle_profile_free(&s.profile);assert(!nftw(root,cleanup,16,FTW_DEPTH|FTW_PHYS));
    puts("ASR worker offline tests passed");return 0;
}
