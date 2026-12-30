/* Deterministic ABI fixture. No model or hardware is needed. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static int pipeline,result;
uint32_t vr_whisper_abi(void){return 1;}
void *vr_whisper_create(const char *model,const char *device,const char *cache,char *error,size_t length){
    (void)error;(void)length;
    return *model=='/'&&!strcmp(device,"GPU.1")&&*cache=='/'&&++pipeline==1?&pipeline:NULL;
}
void vr_whisper_destroy(void *p){(void)p;}
void *vr_whisper_generate(void *p,const float *audio,size_t n,const char *config,const char *lang,char *error,size_t length){
    (void)error;(void)length;
    if(p!=&pipeline||!audio||n<16000||strcmp(lang,"<|en|>"))return NULL;
    FILE *input=fopen(config,"r");char buf[512]={0};
    if(!input)return NULL;
    size_t bytes=fread(buf,1,sizeof(buf)-1,input);fclose(input);
    return bytes&&strstr(buf,"\"return_timestamps\":true")&&strstr(buf,"\"num_beams\":3")&&
        strstr(buf,"\"max_new_tokens\":87")&&strstr(buf,"\"model_field\":4")?&result:NULL;
}
void vr_whisper_result_destroy(void *p){(void)p;}
size_t vr_whisper_chunks(const void *p){(void)p;return 3;}
int vr_whisper_chunk(const void *p,size_t i,float *a,float *b,const char **text){
    (void)p;*a=-1;*b=50;*text=i==0?"  Hello\t  世界  ":i==1?"12345":"AAAA";return 1;
}
const char *vr_whisper_text(const void *p){(void)p;return "fallback";}
int vr_whisper_metrics(const void *p,double *v,size_t n){
    (void)p;
    for(size_t i=0;i<n;i++)v[i]=(double)(i+1);
    return 1;
}
