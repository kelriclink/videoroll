#define _GNU_SOURCE
#include "inference.h"
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

static void *ov_library(const char *name){
    const char *root=getenv("VIDEOROLL_OPENVINO_RUNTIME");
    if(!root)root="/opt/videoroll/runtime/openvino-2026.4.1";
    char path[4096];
    if(*root!='/'||snprintf(path,sizeof path,"%s/runtime/lib/intel64/%s",root,name)>=(int)sizeof path)return NULL;
    return dlopen(path,RTLD_NOW|RTLD_LOCAL);
}
typedef struct {char **devices;size_t size;} device_list;
bool whisper_devices(yyjson_mut_doc *doc,yyjson_mut_val *result){
    static void *lib;
    if(!lib&&!(lib=ov_library("libopenvino_c.so")))return false;
    int (*create)(void **)=dlsym(lib,"ov_core_create");
    int (*list)(void *,device_list *)=dlsym(lib,"ov_core_get_available_devices");
    void (*clear)(device_list *)=dlsym(lib,"ov_available_devices_free");
    void (*destroy)(void *)=dlsym(lib,"ov_core_free");
    void *core=NULL;device_list devices={0};
    if(!create||!list||!clear||!destroy||create(&core))return false;
    yyjson_mut_val *a=yyjson_mut_obj_add_arr(doc,result,"devices");
    bool ok=a&&!list(core,&devices)&&devices.size<=128;
    for(size_t i=0;ok&&i<devices.size;i++)ok=yyjson_mut_arr_add_strcpy(doc,a,devices.devices[i]);
    if(devices.devices)clear(&devices);
    destroy(core);return ok;
}
typedef int (*read_text)(const void *,char *,size_t *);
static struct {
    int (*pipeline_create)(const char *,const char *,size_t,void **,...);
    void (*pipeline_free)(void *);
    int (*pipeline_generate)(void *,const float *,size_t,const void *,void **);
    int (*generation_config_create_from_json)(const char *,void **);
    int (*generation_config_set_language)(void *,const char *);
    int (*generation_config_set_task)(void *,const char *);
    int (*generation_config_set_return_timestamps)(void *,bool);
    void (*generation_config_free)(void *);
    int (*decoded_results_has_chunks)(const void *,bool *);
    int (*decoded_results_get_chunks_count)(const void *,size_t *);
    int (*decoded_results_get_chunk_at)(const void *,size_t,void **);
    read_text decoded_results_get_string,decoded_result_chunk_get_text;
    int (*decoded_result_chunk_get_start_ts)(const void *,float *);
    int (*decoded_result_chunk_get_end_ts)(const void *,float *);
    void (*decoded_result_chunk_free)(void *),(*decoded_results_free)(void *);
} ov;
static void *pipeline,*library;
static char *model,*device;
/* Optional OpenVINO timing bridge. It owns the C++ objects behind ABI v1. */
static struct {
    uint32_t (*abi)(void);
    void *(*create)(const char *,const char *,const char *,char *,size_t);
    void (*destroy)(void *),(*result_destroy)(void *);
    void *(*generate)(void *,const float *,size_t,const char *,const char *,char *,size_t);
    size_t (*chunks)(const void *);
    int (*chunk)(const void *,size_t,float *,float *,const char **);
    const char *(*text)(const void *);
    int (*metrics)(const void *,double *,size_t);
} detailed;
static bool metrics_pipeline(const char *bridge,const char *path,const char *target,const char *cache){
    if(*bridge!='/'||!(library=dlopen(bridge,RTLD_NOW|RTLD_LOCAL)))return false;
#define LOAD(name) if(!(detailed.name=dlsym(library,"vr_whisper_" #name)))return false
    LOAD(abi);LOAD(create);LOAD(destroy);LOAD(generate);LOAD(result_destroy);
    LOAD(chunks);LOAD(chunk);LOAD(text);LOAD(metrics);
#undef LOAD
    if(detailed.abi()!=1)return false;
    char error[1024]={0};
    pipeline=detailed.create(path,target,cache?cache:"",error,sizeof error);
    return pipeline!=NULL;
}
static bool prepare_cache(const char *path){
    if(!path)return true;
    if(*path!='/')return false;
    char *copy=strdup(path);
    if(!copy)return false;
    bool ok=true;
    for(char *p=copy+1;*p;p++)if(*p=='/'){
        *p=0;
        if(mkdir(copy,0700)&&errno!=EEXIST){ok=false;break;}
        *p='/';
    }
    struct stat st;
    free(copy);
    return ok&&(!mkdir(path,0700)||errno==EEXIST)&&!stat(path,&st)&&S_ISDIR(st.st_mode);
}
void whisper_close(void){
    if(pipeline)(detailed.destroy?detailed.destroy:ov.pipeline_free)(pipeline);
    pipeline=NULL;free(model);free(device);model=device=NULL;
}
static bool load_pipeline(const char *path,const char *target){
    if(pipeline)return !strcmp(model,path)&&!strcmp(device,target);
    if(*path!='/'||!*target)return false;
    const char *cache=getenv("VIDEOROLL_OPENVINO_CACHE_DIR"),*bridge=getenv("VIDEOROLL_OPENVINO_METRICS_BRIDGE");
    if(!prepare_cache(cache))return false;
    model=strdup(path);device=strdup(target);
    if(!model||!device)return false;
    if(bridge&&*bridge)return metrics_pipeline(bridge,path,target,cache);
    if(!library&&!(library=ov_library("libopenvino_genai_c.so")))return false;
#define BIND(name) if(!(ov.name=dlsym(library,"ov_genai_whisper_" #name)))return false
    BIND(pipeline_create);BIND(pipeline_generate);BIND(pipeline_free);
    BIND(generation_config_create_from_json);BIND(generation_config_free);
    BIND(generation_config_set_language);BIND(generation_config_set_task);BIND(generation_config_set_return_timestamps);
    BIND(decoded_results_get_chunks_count);BIND(decoded_results_has_chunks);BIND(decoded_results_get_chunk_at);
    BIND(decoded_results_get_string);BIND(decoded_results_free);BIND(decoded_result_chunk_get_text);
    BIND(decoded_result_chunk_get_start_ts);BIND(decoded_result_chunk_get_end_ts);BIND(decoded_result_chunk_free);
#undef BIND
    return !(cache?ov.pipeline_create(path,target,2,&pipeline,"CACHE_DIR",cache):ov.pipeline_create(path,target,0,&pipeline));
}
static bool generation_config(yyjson_val *req,void **cfg,int *fd,char file[64],char tag[80]){
    char path[4096];struct stat st;
    if(snprintf(path,sizeof path,"%s/generation_config.json",model)>=(int)sizeof path||stat(path,&st)||
       !S_ISREG(st.st_mode)||st.st_size<2||st.st_size>2*1024*1024)return false;
    yyjson_doc *source=yyjson_read_file(path,0,NULL,NULL);
    yyjson_mut_doc *d=source?yyjson_doc_mut_copy(source,NULL):NULL;
    yyjson_doc_free(source);
    yyjson_mut_val *o=yyjson_mut_doc_get_root(d);
    uint64_t beams=yyjson_get_uint(yyjson_obj_get(req,"num_beams")),tokens=yyjson_get_uint(yyjson_obj_get(req,"max_new_tokens"));
    size_t n=0;char *raw=NULL;
    if(yyjson_mut_is_obj(o)&&yyjson_mut_obj_put(o,yyjson_mut_str(d,"num_beams"),yyjson_mut_uint(d,!beams?1:beams>32?32:beams))&&
       yyjson_mut_obj_put(o,yyjson_mut_str(d,"max_new_tokens"),yyjson_mut_uint(d,!tokens?448:tokens>2048?2048:tokens))&&
       yyjson_mut_obj_put(o,yyjson_mut_str(d,"return_timestamps"),yyjson_mut_true(d)))raw=yyjson_mut_write(d,0,&n);
    yyjson_mut_doc_free(d);
    if(!raw)return false;
    *fd=memfd_create("whisper-config",MFD_CLOEXEC);
    snprintf(file,64,"/proc/self/fd/%d",*fd);
    bool ok=*fd>=0&&write(*fd,raw,n)==(ssize_t)n;
    free(raw);
    if(!ok)return false;
    const char *lang=field(req,"language");
    if(*lang&&strcmp(lang,"auto")){
        if(strlen(lang)>64)return false;
        if(!strncmp(lang,"<|",2))strcpy(tag,lang);
        else{
            snprintf(tag,80,"<|%s|>",lang);
            for(char *p=tag;*p;p++)*p=(char)tolower((unsigned char)*p);
        }
    }
    return detailed.generate||(!ov.generation_config_create_from_json(file,cfg)&&
        !ov.generation_config_set_return_timestamps(*cfg,true)&&!ov.generation_config_set_task(*cfg,"transcribe")&&
        (!*tag||!ov.generation_config_set_language(*cfg,tag)));
}
/* Fold Unicode whitespace and reject repeated characters and numeric noise. */
static bool add_text(yyjson_mut_doc *d,yyjson_mut_val *rows,const void *src,read_text get,double start,double end,bool *present){
    size_t size=0;
    if(get(src,NULL,&size)||!size||size>1024*1024)return false;
    char *buf=calloc(size+1,1);
    if(!buf||get(src,buf,&size)){free(buf);return false;}
    size_t used=0,chars=0,letters=0,digits=0,punct=0;
    bool numeric=true,same=true,space=false;UChar32 first=0;
    int32_t len=(int32_t)strlen(buf);
    for(int32_t i=0;i<len;){
        int32_t old=i;UChar32 c;U8_NEXT((const uint8_t *)buf,i,len,c);
        if(c<0){free(buf);return false;}
        if(u_isUWhiteSpace(c)){space=used!=0;continue;}
        if(space)buf[used++]=' ';
        space=false;memmove(buf+used,buf+old,(size_t)(i-old));used+=(size_t)(i-old);
        if(!chars)first=u_tolower(c);
        chars++;same&=u_tolower(c)==first;
        int8_t type=u_charType(c);
        letters+=u_isalpha(c)!=0;digits+=u_isdigit(c)!=0;
        punct+=((U_MASK(type)&(U_GC_P_MASK|U_GC_S_MASK))!=0);
        numeric&=(U_MASK(type)&U_GC_N_MASK)||(c<128&&strchr(".,:;!?-",(int)c));
    }
    if(chars)*present=true;
    bool drop=(!letters&&!digits)||(digits>=2&&numeric)||(!letters&&digits&&punct>=2)||(chars>=4&&same);
    bool ok=true;
    if(!drop){
        yyjson_mut_val *r=yyjson_mut_arr_add_obj(d,rows);
        ok=r&&yyjson_mut_obj_add_real(d,r,"start",start)&&yyjson_mut_obj_add_real(d,r,"end",end)&&
            yyjson_mut_obj_add_strncpy(d,r,"text",buf,used);
    }
    free(buf);return ok;
}
static bool chunks(yyjson_mut_doc *d,yyjson_mut_val *rows,void *output,double offset,double duration){
    size_t count=0;bool has=false,present=false;
    if(ov.decoded_results_has_chunks(output,&has)||(has&&ov.decoded_results_get_chunks_count(output,&count))||count>10000)return false;
    for(size_t i=0;i<count;i++){
        void *chunk=NULL;float a,b;
        if(ov.decoded_results_get_chunk_at(output,i,&chunk))return false;
        bool ok=!ov.decoded_result_chunk_get_start_ts(chunk,&a)&&!ov.decoded_result_chunk_get_end_ts(chunk,&b)&&isfinite(a)&&isfinite(b);
        if(ok&&b>0&&a<duration&&b>a)ok=add_text(d,rows,chunk,ov.decoded_result_chunk_get_text,
            offset+fmax(0,a),offset+fmin(duration,b),&present);
        ov.decoded_result_chunk_free(chunk);
        if(!ok)return false;
    }
    return present||add_text(d,rows,output,ov.decoded_results_get_string,offset,offset+duration,&present);
}
static int read_string(const void *src,char *buf,size_t *size){
    if(!src)return -1;
    size_t n=strnlen(src,1024*1024)+1;
    if(buf){if(*size<n)return -1;memcpy(buf,src,n);}
    *size=n;return 0;
}
static bool detailed_chunks(yyjson_mut_doc *d,yyjson_mut_val *rows,void *output,double offset,double duration,double totals[8]){
    size_t count=detailed.chunks(output);bool present=false;
    if(count>20000)return false;
    for(size_t i=0;i<count;i++){
        float a,b;const char *text=NULL;
        if(detailed.chunk(output,i,&a,&b,&text)!=1||!isfinite(a)||!isfinite(b))return false;
        if(b>0&&a<duration&&b>a&&!add_text(d,rows,text,read_string,offset+fmax(0,a),offset+fmin(duration,b),&present))return false;
    }
    double values[8];
    if(detailed.metrics(output,values,8)!=1)return false;
    for(unsigned i=0;i<8;i++){
        if(!isfinite(values[i])||values[i]<0)return false;
        totals[i]+=values[i];
    }
    return present||add_text(d,rows,detailed.text(output),read_string,offset,offset+duration,&present);
}
bool whisper_generate(yyjson_val *req,yyjson_mut_doc *d,yyjson_mut_val *rows,const float *v,
    const speech_span *spans,size_t count,yyjson_mut_val *diag){
    uint64_t before=now_ms();bool warm=pipeline!=NULL;
    if(count&&!load_pipeline(field(req,"model_path"),field(req,"device")))return false;
    uint64_t start=now_ms();void *cfg=NULL;
    char path[64],tag[80]={0};int fd=-1;double totals[8]={0};
    bool ok=!count||generation_config(req,&cfg,&fd,path,tag);
    for(size_t i=0;ok&&i<count;i++){
        size_t a=spans[i].start,n=spans[i].end-a;void *result=NULL;
        double offset=(double)a/VR_RATE,duration=(double)n/VR_RATE;
        if(detailed.generate){
            char error[1024]={0};
            result=detailed.generate(pipeline,v+a,n,path,tag,error,sizeof error);
            ok=result&&detailed_chunks(d,rows,result,offset,duration,totals);
            if(result)detailed.result_destroy(result);
        }else{
            ok=!ov.pipeline_generate(pipeline,v+a,n,cfg,&result)&&result&&chunks(d,rows,result,offset,duration);
            if(result)ov.decoded_results_free(result);
        }
    }
    if(cfg)ov.generation_config_free(cfg);
    if(fd>=0)close(fd);
    if(count&&detailed.generate){
        const char *names[]={"feature_ms","encoder_ms","decoder_ms","alignment_ms","feature_calls","encoder_calls","decoder_calls","alignment_calls"};
        for(unsigned i=0;i<8;i++)if(!yyjson_mut_obj_add_real(d,diag,names[i],totals[i]))return false;
    }
    return ok&&yyjson_mut_obj_add_uint(d,diag,"model_load_ms",warm?0:start-before)&&
        yyjson_mut_obj_add_uint(d,diag,"inference_ms",now_ms()-start);
}
