#define _GNU_SOURCE
#include "inference.h"
#include <dlfcn.h>
#include <stdio.h>

/* Linux OrtApi v12. The runtime distribution ships only the shared library.
 * Use the stable prefix of the append-only C function table. */
typedef void (*unused_fn)(void);
typedef struct {
    unused_fn unused0[3];
    void *(*create_env)(int,const char *,void **);
    unused_fn unused4[3];
    void *(*create_session)(const void *,const char *,const void *,void **);
    unused_fn unused8;
    void *(*run)(void *,const void *,const char *const *,const void *const *,size_t,const char *const *,size_t,void **);
    void *(*create_options)(void **);
    unused_fn unused11[13];
    void *(*intra)(void *,int),*(*inter)(void *,int);
    unused_fn unused26[23];
    void *(*tensor)(const void *,void *,size_t,const int64_t *,size_t,int,void **);
    unused_fn unused50;
    void *(*data)(void *,void **);
    unused_fn unused52[8];
    void *(*type)(const void *,int *);
    unused_fn unused61[3];
    void *(*elements)(const void *,size_t *),*(*shape)(const void *,void **);
    unused_fn unused66[3];
    void *(*cpu)(int,int,void **);
    unused_fn unused70[22];
    void (*free_env)(void *),(*free_error)(void *),(*free_cpu)(void *),(*free_session)(void *),(*free_tensor)(void *);
    unused_fn unused97[2];
    void (*free_shape)(void *),(*free_options)(void *);
} ort_api;
_Static_assert(offsetof(ort_api,free_options)==100*sizeof(unused_fn),"OrtApi layout");
typedef struct { const ort_api *(*get_api)(uint32_t); } ort_base;
static const ort_api *api;
static void *env,*session,*cpu,*library;
static bool success(void *status){
    if(!status)return true;
    api->free_error(status);return false;
}
void silero_close(void){
    if(session)api->free_session(session);
    if(cpu)api->free_cpu(cpu);
    if(env)api->free_env(env);
    session=env=cpu=NULL;
}
static bool init(void){
    if(session)return true;
    const char *root=getenv("VIDEOROLL_SILERO_RUNTIME");
    if(!root)root="/opt/videoroll/runtime/silero-v6-ort-1.30.0";
    char lib[4096],model[4096];
    if(*root!='/'||snprintf(lib,sizeof lib,"%s/libonnxruntime.so",root)>=(int)sizeof lib||
       snprintf(model,sizeof model,"%s/silero_vad_v6.onnx",root)>=(int)sizeof model)return false;
    if(!library)library=dlopen(lib,RTLD_NOW|RTLD_LOCAL);
    if(!library)return false;
    const ort_base *(*base)(void)=dlsym(library,"OrtGetApiBase");
    if(!base||!(api=base()->get_api(12)))return false;
    void *opts=NULL;
    bool ok=success(api->create_env(3,"videoroll-c",&env))&&success(api->create_options(&opts))&&
        success(api->intra(opts,1))&&success(api->inter(opts,1))&&success(api->cpu(1,0,&cpu))&&
        success(api->create_session(env,model,opts,&session));
    if(opts)api->free_options(opts);
    if(!ok)silero_close();
    return ok;
}
bool silero_predict(const float *samples,size_t count,float *probs){
    if(!count||count>VR_SAMPLES||!init())return false;
    size_t frames=count/512+1;
    float *data=calloc(frames*576,sizeof(float));
    if(!data)return false;
    for(size_t i=0;i<frames;i++){
        size_t start=i*512,n=count-start;
        if(i)memcpy(data+i*576,samples+start-64,64*sizeof(float));
        memcpy(data+i*576+64,samples+start,(n>512?512:n)*sizeof(float));
    }
    float h[128]={0},c[128]={0};
    int64_t batch[]={(int64_t)frames,576},state[]={1,1,128};
    void *input[3]={0},*output=NULL,*shape=NULL,*raw=NULL;
    const char *names[]={"input","h","c"},*result="speech_probs";
    size_t n=0;int type=0;
    bool ok=success(api->tensor(cpu,data,frames*576*sizeof(float),batch,2,1,&input[0]))&&
        success(api->tensor(cpu,h,sizeof h,state,3,1,&input[1]))&&success(api->tensor(cpu,c,sizeof c,state,3,1,&input[2]))&&
        success(api->run(session,NULL,names,(const void *const *)input,3,&result,1,&output))&&
        success(api->shape(output,&shape))&&success(api->type(shape,&type))&&type==1&&
        success(api->elements(shape,&n))&&n==frames&&success(api->data(output,&raw))&&raw;
    if(ok){
        memcpy(probs,raw,n*sizeof(float));
        for(size_t i=0;i<n;i++)if(!isfinite(probs[i])||probs[i]<0||probs[i]>1)ok=false;
    }
    if(shape)api->free_shape(shape);
    if(output)api->free_tensor(output);
    for(size_t i=0;i<3;i++)if(input[i])api->free_tensor(input[i]);
    free(data);return ok;
}

/* Hysteresis and padding use samples, with independent timing thresholds. */
size_t silero_spans(const float *probs,size_t count,float threshold,bool timing,speech_span *spans){
    threshold=fmaxf(.01f,fminf(.99f,threshold));
    const float negative=fmaxf(.01f,threshold-.15f);
    size_t speech=timing?1920:4000,silence=timing?2560:8000,pad=timing?1280:2880;
    size_t limit=VR_RATE*(timing?60:30)-512-2*pad;
    size_t n=0,start=SIZE_MAX,temp=0,prev=0,next=0;
    for(size_t i=0;i<=count/512;i++){
        size_t at=i*512;
        if(probs[i]>=threshold){
            if(temp){temp=0;if(next<prev)next=at;}
            if(start==SIZE_MAX){start=at;continue;}
        }
        if(start!=SIZE_MAX&&at-start>limit){
            spans[n++]=(speech_span){start,prev?prev:at};
            start=prev&&next>=prev?next:SIZE_MAX;
            temp=prev=next=0;
        }
        if(start!=SIZE_MAX&&probs[i]<negative){
            if(!temp)temp=at;
            if(at-temp>1568)prev=temp;
            if(at-temp<silence)continue;
            if(temp>start+speech)spans[n++]=(speech_span){start,temp};
            start=SIZE_MAX;temp=prev=next=0;
        }
    }
    if(start!=SIZE_MAX&&count>start+speech)spans[n++]=(speech_span){start,count};
    if(n)spans[0].start=spans[0].start>pad?spans[0].start-pad:0;
    for(size_t i=0;i<n;i++){
        size_t amount=pad;
        if(i+1<n){
            size_t gap=spans[i+1].start-spans[i].end;
            if(gap<2*pad)amount=gap/2;
            spans[i+1].start-=amount;
        }
        spans[i].end+=amount;
        if(spans[i].end>count)spans[i].end=count;
    }
    return n;
}
