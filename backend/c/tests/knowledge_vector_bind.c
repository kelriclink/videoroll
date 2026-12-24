#include "videoroll/knowledge_vector_bind.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
#define LINE_CAP (2U*1024U*1024U)
static vr_embedding_text_span str(yyjson_val *v){return(vr_embedding_text_span){yyjson_get_str(v),yyjson_is_str(v)?yyjson_get_len(v):0U};}
static vr_embedding_text_span field(yyjson_val *o,const char *key){return str(yyjson_obj_get(o,key));}
static bool flag(yyjson_val *o,const char *key){return yyjson_get_bool(yyjson_obj_get(o,key));}
int main(void){
    char *line=malloc(LINE_CAP);assert(line);
    while(fgets(line,(int)LINE_CAP,stdin)){
        size_t n=strlen(line);assert(n&&line[n-1U]=='\n');yyjson_doc *d=yyjson_read(line,n,0);assert(d);
        yyjson_val *o=yyjson_doc_get_root(d),*a=yyjson_obj_get(o,"aliases"),*b=yyjson_obj_get(o,"vector_bits");
        assert(yyjson_is_arr(a));size_t count=yyjson_arr_size(a);vr_embedding_text_span *aliases=NULL;
        if(count<=VR_EMBEDDING_TEXT_MAX_ALIASES){aliases=calloc(count?count:1U,sizeof(*aliases));assert(aliases);}
        for(size_t i=0;aliases&&i<count;i++)aliases[i]=str(yyjson_arr_get(a,i));
        vr_embedding_vector vec={0};
        if(yyjson_is_arr(b)){
            vec.count=yyjson_arr_size(b);
            if(vec.count<=VR_EMBEDDING_VECTOR_MAX_DIMENSIONS)for(size_t i=0;i<vec.count;i++){
                uint32_t bits=(uint32_t)yyjson_get_uint(yyjson_arr_get(b,i));memcpy(&vec.values[i],&bits,sizeof(bits));}
        }
        vr_knowledge_vector_input in={.validated=flag(o,"validated"),.load_qualified=flag(o,"load_qualified"),
            .fields={.kind=field(o,"kind"),.term=field(o,"term"),.translation=field(o,"translation"),.domain=field(o,"domain"),
                     .title=field(o,"title"),.content=field(o,"content"),.description=field(o,"description")},
            .aliases=aliases,.alias_count=count,.provider=field(o,"provider"),.model=field(o,"model"),
            .expected_dimensions=yyjson_get_uint(yyjson_obj_get(o,"dims")),
            .outcome=(vr_knowledge_vector_outcome)yyjson_get_int(yyjson_obj_get(o,"outcome")),.vector=yyjson_is_arr(b)?&vec:NULL};
        vr_knowledge_vector_bind_result r=vr_knowledge_vector_bind(&in);
        yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);assert(out);yyjson_mut_val *root=yyjson_mut_obj(out);assert(root);yyjson_mut_doc_set_root(out,root);
        assert(yyjson_mut_obj_add_bool(out,root,"ready",r.ready));assert(yyjson_mut_obj_add_uint(out,root,"status",r.status));
        if(r.ready){assert(r.model&&!r.detail&&r.status==0U);assert(r.literal?yyjson_mut_obj_add_str(out,root,"literal",r.literal):yyjson_mut_obj_add_null(out,root,"literal"));
            assert(yyjson_mut_obj_add_str(out,root,"embedding_model",r.model));assert(yyjson_mut_obj_add_str(out,root,"embedding_text_hash",r.hash));}
        else{assert(!r.literal&&!r.model&&!r.hash[0]&&r.detail);assert(yyjson_mut_obj_add_str(out,root,"detail",r.detail));}
        char *s=yyjson_mut_write(out,0,NULL);assert(s);puts(s);free(s);vr_knowledge_vector_bind_clear(&r);
        yyjson_mut_doc_free(out);free(aliases);yyjson_doc_free(d);
    }
    free(line);return ferror(stdin)?1:0;
}
