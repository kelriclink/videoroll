#include "videoroll/dictionary_vector_row.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define LINE_CAP (2U*1024U*1024U)
static vr_embedding_text_span text(yyjson_val *o,const char *k){yyjson_val *v=yyjson_obj_get(o,k);return(vr_embedding_text_span){yyjson_get_str(v),yyjson_is_str(v)?yyjson_get_len(v):0U};}
static bool flag(yyjson_val *o,const char *k){return yyjson_get_bool(yyjson_obj_get(o,k));}
int main(void){
    char *line=malloc(LINE_CAP);assert(line);
    while(fgets(line,(int)LINE_CAP,stdin)){
        size_t n=strlen(line);assert(n&&line[n-1U]=='\n');yyjson_doc *d=yyjson_read(line,n,0);assert(d);
        yyjson_val *o=yyjson_doc_get_root(d),*b=yyjson_obj_get(o,"vector_bits"),*confidence=yyjson_obj_get(o,"confidence");
        vr_embedding_vector vec={0};if(yyjson_is_arr(b)){
            vec.count=yyjson_arr_size(b);
            if(vec.count<=VR_EMBEDDING_VECTOR_MAX_DIMENSIONS)for(size_t i=0;i<vec.count;i++){
                uint32_t bits=(uint32_t)yyjson_get_uint(yyjson_arr_get(b,i));memcpy(&vec.values[i],&bits,sizeof(bits));}}
        vr_dictionary_vector_row_input in={.typed=flag(o,"typed"),.entry_found=flag(o,"entry_found"),.load_qualified=flag(o,"load_qualified"),
          .gate=text(o,"gate"),.entry_id=text(o,"entry_id"),.status=text(o,"status"),.rag_domain=text(o,"rag_domain"),
          .provider=text(o,"provider"),.model=text(o,"model"),.confidence_present=yyjson_is_num(confidence),.confidence=yyjson_get_num(confidence),
          .item=yyjson_obj_get(o,"item"),.expected_dimensions=yyjson_get_uint(yyjson_obj_get(o,"dims")),
          .outcome=(vr_knowledge_vector_outcome)yyjson_get_int(yyjson_obj_get(o,"outcome")),.vector=yyjson_is_arr(b)?&vec:NULL};
        vr_dictionary_vector_row_result r=vr_dictionary_vector_row(&in);
        yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);assert(out);yyjson_mut_val *root=yyjson_mut_obj(out);assert(root);yyjson_mut_doc_set_root(out,root);
        assert(yyjson_mut_obj_add_bool(out,root,"ready",r.ready));assert(yyjson_mut_obj_add_uint(out,root,"status",r.status));
        if(r.ready){assert(r.row&&r.status==0U&&!r.detail);yyjson_doc *row=yyjson_read(r.row,strlen(r.row),0);assert(row);
            assert(yyjson_mut_obj_add_val(out,root,"row",yyjson_val_mut_copy(out,yyjson_doc_get_root(row))));yyjson_doc_free(row);}
        else{assert(!r.row&&r.detail);assert(yyjson_mut_obj_add_str(out,root,"detail",r.detail));}
        char *s=yyjson_mut_write(out,0,NULL);assert(s);puts(s);free(s);free(r.row);yyjson_mut_doc_free(out);yyjson_doc_free(d);
    }
    free(line);return ferror(stdin)?1:0;
}
