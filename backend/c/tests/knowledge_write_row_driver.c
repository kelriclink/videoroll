#define _POSIX_C_SOURCE 200809L
#include "videoroll/knowledge_write_row_fixture.h"
#include "yyjson.h"
#include <float.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(double)==sizeof(uint64_t)&&DBL_MANT_DIG==53&&DBL_MAX_EXP==1024,"binary64 fixture");
static vr_knowledge_write_span span(yyjson_val *v){
    return yyjson_is_str(v)?(vr_knowledge_write_span){yyjson_get_str(v),yyjson_get_len(v)}:
        (vr_knowledge_write_span){0};
}
static int hex(char c){
    if(c>='0'&&c<='9')return c-'0';
    if(c>='a'&&c<='f')return c-'a'+10;
    return -1;
}
static bool score(yyjson_val *v,double *out){
    vr_knowledge_write_span s=span(v);if(!s.data||s.length!=16U)return false;
    uint64_t bits=0U;
    for(size_t i=0;i<s.length;++i){int a=hex(s.data[i]);if(a<0)return false;bits=(bits<<4U)|(uint64_t)a;}
    memcpy(out,&bits,sizeof(bits));return true;
}
static bool score_bits(double score_value,char out[17]){
    uint64_t bits;memcpy(&bits,&score_value,sizeof(bits));
    return snprintf(out,17U,"%016" PRIx64,bits)==16;
}
static bool run(yyjson_val *r,yyjson_mut_doc **out){
    *out=NULL;
    if(!yyjson_is_obj(r))return false;
    yyjson_val *body=yyjson_obj_get(r,"body"),*bind=yyjson_obj_get(r,"binding"),*existing=yyjson_obj_get(r,"virtual_existing");
    if(!yyjson_is_obj(body)||!yyjson_is_obj(bind)||!yyjson_is_bool(existing))return false;
    yyjson_val *aliases_raw=yyjson_obj_get(body,"aliases"),*literal=yyjson_obj_get(bind,"literal");
    if(!yyjson_is_arr(aliases_raw)||yyjson_arr_size(aliases_raw)>VR_KNOWLEDGE_WRITE_ROW_ALIASES||
       !literal||(!yyjson_is_null(literal)&&!yyjson_is_str(literal)))return false;
    vr_knowledge_write_span aliases[VR_KNOWLEDGE_WRITE_ROW_ALIASES];
    size_t count=yyjson_arr_size(aliases_raw);
    for(size_t i=0;i<count;++i)aliases[i]=span(yyjson_arr_get(aliases_raw,i));
    vr_knowledge_write_row_input in={
        .kind=span(yyjson_obj_get(body,"item_type")),.target_lang=span(yyjson_obj_get(body,"target_lang")),
        .term=span(yyjson_obj_get(body,"term")),.translation=span(yyjson_obj_get(body,"translation")),
        .domain=span(yyjson_obj_get(body,"domain")),.title=span(yyjson_obj_get(body,"title")),
        .content=span(yyjson_obj_get(body,"content")),.description=span(yyjson_obj_get(body,"description")),
        .status=span(yyjson_obj_get(body,"status")),.created_by=span(yyjson_obj_get(body,"created_by")),
        .aliases=aliases,.alias_count=count,.sources=yyjson_obj_get(body,"sources"),
        .virtual_existing=yyjson_get_bool(existing),.literal=span(literal),
        .model=span(yyjson_obj_get(bind,"model")),.hash=span(yyjson_obj_get(bind,"hash"))
    };
    if(!score(yyjson_obj_get(body,"confidence_bits"),&in.confidence)||!vr_knowledge_write_row(&in,out))return false;
    yyjson_mut_val *root=yyjson_mut_doc_get_root(*out),*row=yyjson_mut_obj_get(root,"row");
    double stored=yyjson_mut_get_real(yyjson_mut_obj_get(row,"confidence"));char bits[17];
    return score_bits(stored,bits)&&yyjson_mut_obj_add_strcpy(*out,root,"confidence_bits",bits)&&
        yyjson_mut_obj_add_bool(*out,root,"ok",true);
}
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *input=yyjson_read(line,(size_t)n,0);yyjson_mut_doc *out=NULL;
        bool ok=run(input?yyjson_doc_get_root(input):NULL,&out);
        if(!ok){
            yyjson_mut_doc_free(out);out=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=out?yyjson_mut_obj(out):NULL;
            if(!o||!yyjson_mut_obj_add_bool(out,o,"ok",false))rc=2;
            else yyjson_mut_doc_set_root(out,o);
        }
        char *s=rc?NULL:yyjson_mut_write(out,0,NULL);if(s)puts(s);else rc=2;
        free(s);yyjson_mut_doc_free(out);yyjson_doc_free(input);if(rc)break;
    }
    free(line);return rc;
}
