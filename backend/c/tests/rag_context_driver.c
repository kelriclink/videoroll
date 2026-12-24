#define _POSIX_C_SOURCE 200809L
#include "videoroll/rag_context_fixture.h"
#include "videoroll/agent_verification.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>

static vr_rag_context_span text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_rag_context_span){yyjson_get_str(v),yyjson_get_len(v)}:
        (vr_rag_context_span){NULL,0U};
}
static bool list(yyjson_val *raw,vr_rag_context_hit **owned,vr_rag_context_hits *out){
    *owned=NULL;*out=(vr_rag_context_hits){0};
    if(!yyjson_is_arr(raw))return false;
    size_t count=yyjson_arr_size(raw);
    if(count>VR_RAG_CONTEXT_HIT_LIMIT)return false;
    if(count){*owned=calloc(count,sizeof(**owned));if(!*owned)return false;}
    out->items=*owned;out->count=count;
    for(size_t i=0;i<count;++i){
        yyjson_val *row=yyjson_arr_get(raw,i),*ref=yyjson_obj_get(row,"source_ref");
        vr_rag_context_hit *hit=&(*owned)[i];
        vr_rag_context_span id=text(yyjson_obj_get(row,"id"));
        if(!yyjson_is_obj(row)||!id.data||!vr_agent_uuid_parse(id.data,id.length,hit->id)||
           (ref&&!yyjson_is_null(ref)&&!yyjson_is_str(ref)))return false;
        hit->kind=text(yyjson_obj_get(row,"kind"));
        hit->source_ref=text(ref);hit->content=text(yyjson_obj_get(row,"content"));
        if(!hit->kind.data||!hit->content.data)return false;
    }
    return true;
}
static void uuid_text(const unsigned char bytes[16],char out[37]){
    static const char hex[]="0123456789abcdef";size_t at=0U;
    for(size_t i=0;i<16U;++i){
        if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';
        out[at++]=hex[bytes[i]>>4U];out[at++]=hex[bytes[i]&15U];
    }
    out[at]='\0';
}
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *input=yyjson_read(line,(size_t)n,0);
        yyjson_val *r=input?yyjson_doc_get_root(input):NULL,*raw=yyjson_obj_get(r,"cues");
        yyjson_val *original=yyjson_obj_get(r,"original_enabled"),*native=yyjson_obj_get(r,"native_enabled"),
            *top=yyjson_obj_get(r,"original_top_k"),*max=yyjson_obj_get(r,"native_max_items"),
            *chars=yyjson_obj_get(r,"max_context_chars");
        size_t count=yyjson_is_arr(raw)?yyjson_arr_size(raw):0U;
        bool okay=yyjson_is_arr(raw)&&count<=VR_RAG_CONTEXT_CUE_LIMIT&&yyjson_is_bool(original)&&yyjson_is_bool(native)&&
            yyjson_is_uint(top)&&yyjson_is_uint(max)&&yyjson_is_uint(chars);
        vr_rag_context_span *cues=NULL;
        if(okay&&count){
            cues=calloc(count,sizeof(*cues));okay=cues!=NULL;
            for(size_t i=0;okay&&i<count;++i){cues[i]=text(yyjson_arr_get(raw,i));okay=cues[i].data!=NULL;}
        }
        vr_rag_context_hit *owned[3]={0};vr_rag_context_hits lists[3]={0};
        static const char *const names[]={"exact","vector","native"};
        for(size_t i=0;okay&&i<3U;++i)okay=list(yyjson_obj_get(r,names[i]),&owned[i],&lists[i]);
        vr_rag_context_settings settings={.original_enabled=yyjson_get_bool(original),.native_enabled=yyjson_get_bool(native),
            .original_top_k=(size_t)yyjson_get_uint(top),.native_max_items=(size_t)yyjson_get_uint(max),
            .max_context_chars=(size_t)yyjson_get_uint(chars)};
        vr_rag_context_result result={0};
        okay=okay&&vr_rag_context_prepare(&settings,cues,count,lists[0],lists[1],lists[2],&result);
        yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *out=doc?yyjson_mut_obj(doc):NULL;
        bool valid=out&&yyjson_mut_obj_add_bool(doc,out,"ok",okay);
        if(valid&&okay){
            yyjson_mut_val *ids=yyjson_mut_obj_add_arr(doc,out,"evidence_ids");
            valid=ids&&yyjson_mut_obj_add_val(doc,out,"sample",yyjson_mut_strncpy(doc,result.sample,result.sample_length))&&
                yyjson_mut_obj_add_val(doc,out,"prompt",yyjson_mut_strncpy(doc,result.prompt,result.prompt_length))&&
                yyjson_mut_obj_add_strcpy(doc,out,"digest",result.digest);
            for(size_t i=0;valid&&i<result.evidence_count;++i){
                char id[37];uuid_text(result.evidence_ids[i],id);
                valid=yyjson_mut_arr_add_strcpy(doc,ids,id);
            }
        }
        if(valid)yyjson_mut_doc_set_root(doc,out);
        char *response=valid?yyjson_mut_write(doc,0,NULL):NULL;
        if(response)puts(response);else rc=2;
        free(response);vr_rag_context_clear(&result);free(cues);
        for(size_t i=0;i<3U;++i)free(owned[i]);
        yyjson_mut_doc_free(doc);yyjson_doc_free(input);
        if(rc)break;
    }
    free(line);return rc;
}
