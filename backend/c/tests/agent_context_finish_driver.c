#define _POSIX_C_SOURCE 200809L
#include "videoroll/agent_context_finish_fixture.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static vr_agent_finish_span span(yyjson_val *v){
    return yyjson_is_str(v)?(vr_agent_finish_span){yyjson_get_str(v),yyjson_get_len(v)}:
        (vr_agent_finish_span){0};
}
static bool is_text(yyjson_val *v,const char *s){
    vr_agent_finish_span p=span(v);return p.data&&p.length==strlen(s)&&!memcmp(p.data,s,p.length);
}
static int hex(char c){
    if(c>='0'&&c<='9')return c-'0';
    if(c>='a'&&c<='f')return c-'a'+10;
    return -1;
}
static bool uuid(yyjson_val *v,vr_agent_finish_id *out){
    vr_agent_finish_span s=span(v);if(!s.data||s.length!=36U)return false;
    size_t at=0U;
    for(size_t i=0;i<16U;++i){
        if(i==4U||i==6U||i==8U||i==10U){if(s.data[at++]!='-')return false;}
        int a=hex(s.data[at++]),b=hex(s.data[at++]);
        if(a<0||b<0)return false;
        out->id[i]=(unsigned char)(a*16+b);
    }
    return true;
}
static void uuid_text(vr_agent_finish_id id,char out[37]){
    static const char h[]="0123456789abcdef";size_t at=0U;
    for(size_t i=0;i<16U;++i){
        if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';
        out[at++]=h[id.id[i]>>4U];out[at++]=h[id.id[i]&15U];
    }
    out[at]='\0';
}
static bool sample(yyjson_val *raw,char **out,size_t *n){
    if(!yyjson_is_arr(raw)||yyjson_arr_size(raw)>VR_AGENT_FINISH_CUE_LIMIT)return false;
    size_t count=yyjson_arr_size(raw);
    vr_agent_finish_span *cues=count?calloc(count,sizeof(*cues)):NULL;
    if(count&&!cues)return false;
    for(size_t i=0;i<count;++i)cues[i]=span(yyjson_arr_get(raw,i));
    bool ok=vr_agent_finish_sample(cues,count,out,n);free(cues);return ok;
}
static bool run(yyjson_val *input,yyjson_mut_doc *doc,yyjson_mut_val *out){
    if(!yyjson_is_obj(input))return false;
    char *source=NULL;size_t length=0U;
    if(!sample(yyjson_obj_get(input,"cues"),&source,&length))return false;
    bool ok=yyjson_mut_obj_add_val(doc,out,"sample",yyjson_mut_strncpy(doc,source,length));
    yyjson_val *mode=yyjson_obj_get(input,"mode");
    if(!ok||is_text(mode,"sample")){free(source);return ok;}
    vr_agent_finish_mode op;
    if(is_text(mode,"merge"))op=VR_AGENT_FINISH_MERGE;
    else if(is_text(mode,"serial"))op=VR_AGENT_FINISH_SERIAL;
    else if(is_text(mode,"parallel"))op=VR_AGENT_FINISH_PARALLEL;
    else{free(source);return false;}
    yyjson_val *base=yyjson_obj_get(input,"base");
    yyjson_val *idv=yyjson_obj_get(base,"ids"),*wv=yyjson_obj_get(input,"web"),*dv=yyjson_obj_get(input,"docs");
    if(!yyjson_is_arr(idv)||!yyjson_is_arr(wv)||!yyjson_is_arr(dv)||
       yyjson_arr_size(idv)>VR_AGENT_FINISH_LIST_LIMIT||yyjson_arr_size(wv)>VR_AGENT_FINISH_LIST_LIMIT||
       yyjson_arr_size(dv)>VR_AGENT_FINISH_LIST_LIMIT){free(source);return false;}
    size_t ni=yyjson_arr_size(idv),nw=yyjson_arr_size(wv),nd=yyjson_arr_size(dv);
    vr_agent_finish_id ids[VR_AGENT_FINISH_LIST_LIMIT]={0};
    vr_agent_finish_web web[VR_AGENT_FINISH_LIST_LIMIT]={0};
    vr_agent_finish_doc docs[VR_AGENT_FINISH_LIST_LIMIT]={0};
    for(size_t i=0;i<ni;++i)if(!uuid(yyjson_arr_get(idv,i),&ids[i])){free(source);return false;}
    for(size_t i=0;i<nw;++i){
        yyjson_val *r=yyjson_arr_get(wv,i);
        web[i]=(vr_agent_finish_web){span(yyjson_obj_get(r,"title")),span(yyjson_obj_get(r,"url")),
            span(yyjson_obj_get(r,"snippet"))};
    }
    for(size_t i=0;i<nd;++i){
        yyjson_val *r=yyjson_arr_get(dv,i);
        if(!uuid(yyjson_obj_get(r,"id"),&docs[i].id)){free(source);return false;}
        docs[i].content=span(yyjson_obj_get(r,"content"));
    }
    vr_agent_finish_result result={0};
    ok=vr_agent_finish_context(op,(vr_agent_finish_span){source,length},yyjson_obj_get(input,"final"),
        span(yyjson_obj_get(base,"prompt")),ids,ni,web,nw,docs,nd,&result);
    if(ok){
        yyjson_mut_val *context=yyjson_mut_obj_add_obj(doc,out,"context");
        yyjson_mut_val *evidence=context?yyjson_mut_obj_add_arr(doc,context,"evidence_ids"):NULL;
        ok=evidence&&yyjson_mut_obj_add_val(doc,context,"prompt",yyjson_mut_strncpy(doc,result.prompt,result.prompt_length))&&
            yyjson_mut_obj_add_strcpy(doc,context,"digest",result.digest);
        for(size_t i=0;ok&&i<result.evidence_count;++i){
            char id[37];uuid_text(result.evidence[i],id);
            ok=yyjson_mut_arr_add_strcpy(doc,evidence,id);
        }
    }
    vr_agent_finish_clear(&result);free(source);return ok;
}
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *input=yyjson_read(line,(size_t)n,0);
        yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
        yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
        bool ok=obj&&run(input?yyjson_doc_get_root(input):NULL,doc,obj);
        if(ok)ok=yyjson_mut_obj_add_bool(doc,obj,"ok",true);
        if(!ok){yyjson_mut_doc_free(doc);doc=yyjson_mut_doc_new(NULL);obj=doc?yyjson_mut_obj(doc):NULL;
            if(!obj||!yyjson_mut_obj_add_bool(doc,obj,"ok",false))rc=2;}
        if(!rc)yyjson_mut_doc_set_root(doc,obj);
        char *response=rc?NULL:yyjson_mut_write(doc,0,NULL);
        if(response)puts(response);else rc=2;
        free(response);yyjson_mut_doc_free(doc);yyjson_doc_free(input);if(rc)break;
    }
    free(line);return rc;
}
