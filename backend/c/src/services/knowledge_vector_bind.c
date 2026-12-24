#include "videoroll/knowledge_vector_bind.h"
#include "videoroll/management.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#define MODEL_CAP 4096U
static bool equal(vr_embedding_text_span s,const char *x){size_t n=strlen(x);return s.data&&s.length==n&&!memcmp(s.data,x,n);}
static bool present(vr_embedding_text_span s){
    if(!s.data||s.length>VR_EMBEDDING_TEXT_MAX_BYTES)return false;
    size_t a,n;return vr_management_trim_unicode_space(s.data,s.length,&a,&n)&&n>0U;
}
static bool model_valid(vr_embedding_text_span s){
    if(!s.data||s.length>MODEL_CAP||memchr(s.data,0,s.length))return false;
    for(int32_t i=0;i<(int32_t)s.length;){UChar32 cp;U8_NEXT((const uint8_t*)s.data,i,(int32_t)s.length,cp);if(cp<0)return false;}
    return true;
}
static bool vector_accepted(const vr_embedding_vector *v,size_t expected,bool local){
    if(!v||expected<1U||expected>VR_EMBEDDING_VECTOR_MAX_DIMENSIONS||v->count!=expected)return false;
    bool nonzero=false;
    for(size_t i=0;i<v->count;i++){
        uint32_t bits;memcpy(&bits,&v->values[i],sizeof(bits));
        if((bits&UINT32_C(0x7f800000))==UINT32_C(0x7f800000))return false;
        if(bits&UINT32_C(0x7fffffff))nonzero=true;
    }
    return !local||nonzero;
}
static vr_knowledge_vector_bind_result stop(unsigned status,const char *detail){
    return(vr_knowledge_vector_bind_result){.status=status,.detail=detail};
}
static vr_knowledge_vector_bind_result no_vector(void){
    vr_knowledge_vector_bind_result out={0};out.model=malloc(1U);
    if(!out.model)return stop(0U,"fixture hold");
    *out.model='\0';out.ready=true;return out;
}
vr_knowledge_vector_bind_result vr_knowledge_vector_bind(const vr_knowledge_vector_input *in){
    if(!in||!in->validated||!in->load_qualified||!model_valid(in->model)||
        in->expected_dimensions<1U||in->expected_dimensions>VR_EMBEDDING_VECTOR_MAX_DIMENSIONS)return stop(0U,"fixture hold");
    bool term=equal(in->fields.kind,"term"),doc=equal(in->fields.kind,"document");
    bool local=equal(in->provider,"local"),openai=equal(in->provider,"openai");
    if((!term&&!doc)||(!local&&!openai)||
       (term&&(!present(in->fields.term)||!present(in->fields.translation)))||
       (doc&&!present(in->fields.title)&&!present(in->fields.content)))return stop(0U,"fixture hold");
    char *text=NULL,hash[65];size_t n=0;
    if(!vr_subtitle_embedding_text(&in->fields,in->aliases,in->alias_count,VR_EMBEDDING_ALIASES_CREATE,&text,&n,hash))
        return stop(0U,"fixture hold");
    /* Raw aliases retained by source text/hash; never storage-trimmed here.
     * Valid kind currently means a nonempty type line. Preserve source skip. */
    free(text);if(!n)return no_vector();
    if(in->outcome==VR_KNOWLEDGE_VECTOR_UNAVAILABLE)
        return term&&openai?no_vector():stop(502U,"upstream temporarily unavailable");
    if(in->outcome!=VR_KNOWLEDGE_VECTOR_RETURNED||!vector_accepted(in->vector,in->expected_dimensions,local))
        return stop(0U,"fixture hold");
    vr_error error;vr_knowledge_vector_bind_result out={0};
    if(!vr_subtitle_embedding_vector_literal(in->vector,&out.literal,&error))return stop(0U,"fixture hold");
    size_t size=in->provider.length+1U+in->model.length;
    out.model=malloc(size+1U);if(!out.model){free(out.literal);return stop(0U,"fixture hold");}
    memcpy(out.model,in->provider.data,in->provider.length);out.model[in->provider.length]=':';
    memcpy(out.model+in->provider.length+1U,in->model.data,in->model.length);out.model[size]='\0';
    memcpy(out.hash,hash,sizeof(out.hash));out.ready=true;return out;
}
void vr_knowledge_vector_bind_clear(vr_knowledge_vector_bind_result *out){
    if(out){free(out->literal);free(out->model);*out=(vr_knowledge_vector_bind_result){0};}
}
