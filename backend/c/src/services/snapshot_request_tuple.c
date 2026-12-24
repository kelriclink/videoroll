#include "videoroll/snapshot_request_tuple.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <unicode/utf8.h>
#define INPUT_CAP 8192U
static vr_snapshot_text lit(const char *s){return(vr_snapshot_text){s,strlen(s)};}
static bool equal(vr_snapshot_text s,const char *x){size_t n=strlen(x);return s.data&&s.len==n&&!memcmp(s.data,x,n);}
static bool bounded(vr_snapshot_text s){return s.len<=INPUT_CAP&&(s.data||!s.len);}
static bool white(UChar32 cp){return(cp>=9&&cp<=13)||cp==32||cp==0x85||cp==0xa0||cp==0x1680||
    (cp>=0x2000&&cp<=0x200a)||cp==0x2028||cp==0x2029||cp==0x202f||cp==0x205f||cp==0x3000;}
static bool trim(vr_snapshot_text *s){
    int32_t i=0,a=-1,b=0,n=(int32_t)s->len;
    while(i<n){int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s->data,i,n,cp);if(cp<0)return false;
        if(!white(cp)){if(a<0)a=at;b=i;}}
    if(a<0){s->len=0;return true;}
    s->data+=a;s->len=(size_t)(b-a);return true;
}
static bool alnum(unsigned char c){return(c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9');}
static bool name_char(unsigned char c){return alnum(c)||c=='.'||c=='_'||c=='-';}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
/* Rust char::is_control is exactly Unicode general category Cc. */
static bool segments(vr_snapshot_text s,bool repo,size_t *count){
    *count=0;if(!s.len||!s.data)return false;
    for(int32_t i=0;i<(int32_t)s.len;){UChar32 cp;U8_NEXT((const uint8_t*)s.data,i,(int32_t)s.len,cp);
        if(cp<0||cp<=31||(cp>=127&&cp<=159)||(repo&&cp=='\\'))return false;}
    size_t a=0;for(size_t i=0;i<=s.len;i++){
        if(i<s.len&&s.data[i]!='/')continue;
        vr_snapshot_text x={s.data+a,i-a};if(!x.len||equal(x,".")||equal(x,".."))return false;
        ++*count;a=i+1U;
    }
    return true;
}
static vr_snapshot_request_result result(unsigned s,const char *detail){
    vr_snapshot_request_result out={0};out.status=s;
    (void)snprintf(out.detail,sizeof(out.detail),"%s",detail);return out;
}
#define HOLD() return result(0U,"fixture hold")
#define INVALID(s) return result(400U,"invalid input: " s)
static const struct {const char *engine,*model,*repo,*name;} aliases[]={
    {"openvino","tiny","OpenVINO/whisper-tiny-fp16-ov","whisper-tiny-fp16-ov"},
    {"openvino","base","OpenVINO/whisper-base-fp16-ov","whisper-base-fp16-ov"},
    {"openvino","small","OpenVINO/whisper-small-fp16-ov","whisper-small-fp16-ov"},
    {"openvino","medium","OpenVINO/whisper-medium-fp16-ov","whisper-medium-fp16-ov"},
    {"openvino","large-v3","OpenVINO/whisper-large-v3-fp16-ov","whisper-large-v3-fp16-ov"},
    {"cuda-whisper","large-v3","Systran/faster-whisper-large-v3","large-v3"},
    {"cuda-whisper","large-v3-turbo","h2oai/faster-whisper-large-v3-turbo","large-v3-turbo"},
    {"embedding","bge-small-zh-v1.5","BAAI/bge-small-zh-v1.5","bge-small-zh-v1.5"},
    {"embedding","bge-m3","BAAI/bge-m3","bge-m3"}};
vr_snapshot_request_result vr_snapshot_request_tuple(const vr_snapshot_request_input *in){
    if(!in||!in->typed||(!in->embedding_wrapper&&!in->model.data)||
       (in->embedding_wrapper&&!in->prior_wrapper_qualified)||!bounded(in->gate)){HOLD();}
    if(!equal(in->gate,"true")&&!equal(in->gate,"1"))return result(409U,"conflict: V1 model download disabled");
    vr_snapshot_text raw_engine=in->embedding_wrapper?lit("embedding"):(in->engine.data?in->engine:lit("cuda-whisper"));
    vr_snapshot_text model=in->model.data?in->model:(in->embedding_wrapper?lit("BAAI/bge-small-zh-v1.5"):(vr_snapshot_text){0});
    vr_snapshot_text engine=raw_engine;
    if(!bounded(engine)||!bounded(model)||!model.data||!trim(&engine)||!trim(&model)){HOLD();}
    char normalized[65];if(engine.len>=sizeof(normalized)){HOLD();}
    for(size_t i=0;i<engine.len;i++){
        unsigned char c=(unsigned char)engine.data[i];if(!name_char(c)){HOLD();}normalized[i]=(char)lower(c);}
    normalized[engine.len]='\0';
    if(strcmp(normalized,"openvino")&&strcmp(normalized,"cuda-whisper")&&strcmp(normalized,"embedding")){
        vr_snapshot_request_result out={0};out.status=400U;
        (void)snprintf(out.detail,sizeof(out.detail),"invalid input: unsupported model download engine: %s",normalized);return out;
    }
    if(!model.len){INVALID("model is required");}
    vr_snapshot_text repo=model,def={0};char expanded[INPUT_CAP*2U+1U];size_t used=0;
    for(size_t i=0;i<sizeof(aliases)/sizeof(*aliases);i++)if(!strcmp(normalized,aliases[i].engine)&&equal(model,aliases[i].model)){
        repo=lit(aliases[i].repo);def=lit(aliases[i].name);break;}
    if(!def.data){for(size_t i=0;i<model.len;i++){
        if(model.data[i]=='/'){expanded[used++]='-';expanded[used++]='-';}else expanded[used++]=model.data[i];}
        expanded[used]='\0';def=(vr_snapshot_text){expanded,used};}
    if(!bounded(in->name)){HOLD();}
    vr_snapshot_text name=in->name.len?in->name:def;if(!trim(&name)){HOLD();}
    char selected[97];size_t n=0;
    if(equal(raw_engine,"embedding")){
        if(!name.len){INVALID("model is required");}
        for(size_t i=0;i<name.len;i++)if((unsigned char)name.data[i]>127U){HOLD();}
        for(size_t i=0;i<name.len&&n<96U;i++){
            unsigned char c=(unsigned char)name.data[i];
            if(c=='/'||c=='\\'){selected[n++]='-';if(n<96U)selected[n++]='-';}
            else selected[n++]=name_char(c)?(char)c:'-';
        }
        selected[n]='\0';if(!n||!strcmp(selected,".")||!strcmp(selected,"..")){INVALID("invalid embedding model name");}
    }else{
        if(!name.len||name.len>64U||!alnum((unsigned char)name.data[0])){INVALID("invalid model name");}
        for(size_t i=0;i<name.len;i++)if(!name_char((unsigned char)name.data[i])){INVALID("invalid model name");}
        n=name.len;memcpy(selected,name.data,n);selected[n]='\0';
    }
    if(!bounded(in->revision)){HOLD();}
    vr_snapshot_text revision=in->revision.len?in->revision:lit("main");size_t count;
    if(revision.len>256U||!segments(revision,false,&count)){INVALID("invalid model revision");}
    if(repo.len>4096U||!segments(repo,true,&count)||count>50U){INVALID("invalid Hugging Face repository or file path");}
    if(count>2U){INVALID("invalid HF model repository ID");}
    vr_snapshot_request_result out={0};out.ready=true;out.force=in->force;
    memcpy(out.repo,repo.data,repo.len);memcpy(out.name,selected,n);memcpy(out.revision,revision.data,revision.len);return out;
}
