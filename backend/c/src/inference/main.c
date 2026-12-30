#define _GNU_SOURCE
#include "inference.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

/* The worker supplies only mono 16 kHz WAV/FLAC files. libsndfile decodes
 * a local descriptor, without protocol or external resource discovery. */
typedef struct { int64_t frames;int rate,channels,format,sections,seekable; } audio_info;
static float *audio(const char *path,size_t *count,bool *silent){
    static void *lib;
    if(*path!='/'||(!lib&&!(lib=dlopen("libsndfile.so.1",RTLD_NOW|RTLD_LOCAL))))return NULL;
    void *(*open_fd)(int,int,audio_info *,int)=dlsym(lib,"sf_open_fd");
    int64_t (*read_frames)(void *,float *,int64_t)=dlsym(lib,"sf_readf_float");
    int (*close_file)(void *)=dlsym(lib,"sf_close");
    if(!open_fd||!read_frames||!close_file)return NULL;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return NULL;
    struct stat st;audio_info info={0};float *samples=NULL;
    void *file=NULL;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size>24*1024*1024)goto done;
    file=open_fd(fd,0x10,&info,0);
    if(!file||info.rate!=VR_RATE||info.channels!=1||info.frames<=0||info.frames>VR_SAMPLES)goto done;
    *count=(size_t)info.frames;
    samples=malloc(*count*sizeof(float));
    if(!samples||read_frames(file,samples,info.frames)!=info.frames)goto bad;
    double energy=0;*silent=true;
    for(size_t i=0;i<*count;i++){
        double v=samples[i];
        if(!isfinite(v))goto bad;
        energy+=v*v;if(fabs(v)>.005)*silent=false;
    }
    if(energy/ *count>.0008*.0008)*silent=false;
    goto done;
bad:
    free(samples);samples=NULL;
done:
    if(file)close_file(file);
    close(fd);return samples;
}
static double threshold(yyjson_val *r,const char *key,double fallback){
    yyjson_val *v=yyjson_obj_get(r,key);
    return yyjson_is_num(v)?yyjson_get_num(v):fallback;
}
static bool ranges(yyjson_mut_doc *d,yyjson_mut_val *o,const speech_span *spans,size_t n){
    yyjson_mut_val *a=yyjson_mut_obj_add_arr(d,o,"spans");
    if(!a||!yyjson_mut_obj_add_bool(d,o,"available",true))return false;
    for(size_t i=0;i<n;i++){
        yyjson_mut_val *v=yyjson_mut_arr_add_obj(d,a);
        if(!v||!yyjson_mut_obj_add_uint(d,v,"start_ms",(uint64_t)nearbyint(spans[i].start/16.))||
            !yyjson_mut_obj_add_uint(d,v,"end_ms",(uint64_t)nearbyint(spans[i].end/16.)))return false;
    }
    return true;
}
static bool dispatch(yyjson_val *req,yyjson_mut_doc *d,yyjson_mut_val *o){
    const char *kind=field(req,"kind");
    if(!strcmp(kind,"devices"))return whisper_devices(d,o);
    bool vad=!strcmp(kind,"vad"),silent=false;
    if(!vad&&(strcmp(kind,"asr")||strcmp(field(req,"engine"),"openvino")))return false;
    uint64_t start=now_ms();size_t count=0,n=0;
    float *v=audio(field(req,"audio"),&count,&silent);
    float probs[VR_FRAMES]={0};speech_span spans[VR_FRAMES];
    bool filter=vad||!yyjson_is_false(yyjson_obj_get(req,"vad_enabled"));
    bool ok=false;
    if(!v||(!silent&&filter&&!silero_predict(v,count,probs))){
        ok=vad&&yyjson_mut_obj_add_bool(d,o,"available",false);goto done;
    }
    if(vad){
        n=silero_spans(probs,count,(float)threshold(req,"threshold",.5),!strcmp(field(req,"purpose"),"timing"),spans);
        ok=ranges(d,o,spans,n);goto done;
    }
    if(filter){
        double cutoff=threshold(req,"vad_threshold",.5);
        n=silero_spans(probs,count,(float)threshold(req,"timing_vad_threshold",cutoff),true,spans);
        yyjson_mut_val *timing=yyjson_mut_obj_add_obj(d,o,"timing_vad");
        if(!timing||!ranges(d,timing,spans,n))goto done;
        n=silero_spans(probs,count,(float)cutoff,false,spans);
    }else{
        if(!yyjson_mut_obj_add_null(d,o,"timing_vad"))goto done;
        if(!silent)spans[n++]=(speech_span){0,count};
    }
    yyjson_mut_val *diagnostics=yyjson_mut_obj_add_obj(d,o,"diagnostics"),*rows=yyjson_mut_obj_add_arr(d,o,"segments");
    ok=rows&&diagnostics&&yyjson_mut_obj_add_uint(d,diagnostics,"vad_ms",now_ms()-start)&&
        whisper_generate(req,d,rows,v,spans,n,diagnostics);
done:
    free(v);return ok;
}
static bool serve(int output){
    uint32_t size;
    for(;;){
        int first=fgetc(stdin);
        if(first==EOF)return feof(stdin)!=0;
        ((unsigned char *)&size)[0]=(unsigned char)first;
        if(fread((char *)&size+1,1,3,stdin)!=3)return false;
        size=ntohl(size);
        if(!size||size>256*1024)return false;
        char *raw=malloc(size);
        if(!raw||fread(raw,1,size,stdin)!=size){free(raw);return false;}
        yyjson_doc *input=yyjson_read(raw,size,0);free(raw);
        yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
        yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL,*result=o?yyjson_mut_obj(d):NULL;
        bool ok=input&&result&&dispatch(yyjson_doc_get_root(input),d,result);
        size_t length=0;
        if(o&&yyjson_mut_obj_add_bool(d,o,"ok",ok)&&(!ok||yyjson_mut_obj_add_val(d,o,"result",result))){
            yyjson_mut_doc_set_root(d,o);raw=yyjson_mut_write(d,0,&length);
        }else raw=NULL;
        yyjson_doc_free(input);yyjson_mut_doc_free(d);
        if(!raw||length>12U*1024*1024){free(raw);return false;}
        size=htonl((uint32_t)length);
        bool written=write(output,&size,4)==4;
        for(size_t i=0;written&&i<length;){
            ssize_t bytes=write(output,raw+i,length-i);
            if(bytes<=0)written=false;else i+=(size_t)bytes;
        }
        free(raw);
        if(!ok||!written)return false;
    }
}
int main(int argc,char **argv){
    if(argc!=2||strcmp(argv[1],"--serve"))return 2;
    int output=fcntl(STDOUT_FILENO,F_DUPFD_CLOEXEC,3);
    if(output<0||dup2(STDERR_FILENO,STDOUT_FILENO)<0)return 1;
    bool ok=serve(output);
    close(output);whisper_close();silero_close();return ok?0:1;
}
