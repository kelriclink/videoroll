#include "videoroll/local_embedding_receipt.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define LINE_CAP (2U*1024U*1024U)
static vr_embedding_specimen text(yyjson_val *o,const char *k){yyjson_val *v=yyjson_obj_get(o,k);
    return(vr_embedding_specimen){yyjson_get_str(v),yyjson_is_str(v)?yyjson_get_len(v):0U};}
static bool flag(yyjson_val *o,const char *k){return yyjson_get_bool(yyjson_obj_get(o,k));}
static bool present(yyjson_val *o,const char *k){yyjson_val *v=yyjson_obj_get(o,k);return v&&!yyjson_is_null(v);}
static double number(yyjson_val *o,const char *k){return yyjson_get_num(yyjson_obj_get(o,k));}
static uint64_t u64(yyjson_val *o,const char *k){return yyjson_get_uint(yyjson_obj_get(o,k));}
int main(void){
    char *line=malloc(LINE_CAP);assert(line);
    while(fgets(line,(int)LINE_CAP,stdin)){
        size_t n=strlen(line);assert(n&&line[n-1U]=='\n');yyjson_doc *d=yyjson_read(line,n,0);assert(d);
        yyjson_val *o=yyjson_doc_get_root(d);
        vr_local_embedding_input in={.load_qualified=flag(o,"load_qualified"),.provider=text(o,"provider"),.model=text(o,"model"),
            .device=text(o,"device"),.timeout=number(o,"timeout"),.dims=u64(o,"dims"),.text=text(o,"text"),
            .override_provider=text(o,"override_provider"),.override_model=text(o,"override_model"),.override_device=text(o,"override_device"),
            .key_present=flag(o,"key_present"),.base_present=flag(o,"base_present"),.model_dir_present=flag(o,"model_dir_present"),
            .timeout_present=present(o,"override_timeout"),.override_timeout=number(o,"override_timeout"),
            .dims_present=present(o,"override_dims"),.override_dims=u64(o,"override_dims"),
            .prior_local_qualified=flag(o,"prior_local_qualified"),.returned_value=yyjson_obj_get(o,"returned")};
        vr_local_embedding_result r=vr_local_embedding_receipt(&in);
        yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);assert(out);yyjson_mut_val *root=yyjson_mut_obj(out);assert(root);yyjson_mut_doc_set_root(out,root);
        assert(yyjson_mut_obj_add_uint(out,root,"status",r.status));
        if(r.body){assert(r.status==200U&&!r.detail);yyjson_doc *b=yyjson_read(r.body,strlen(r.body),0);assert(b);
            assert(yyjson_mut_obj_add_val(out,root,"body",yyjson_val_mut_copy(out,yyjson_doc_get_root(b))));yyjson_doc_free(b);}
        else{assert(r.status!=200U&&r.detail);assert(yyjson_mut_obj_add_str(out,root,"detail",r.detail));}
        char *s=yyjson_mut_write(out,0,NULL);assert(s);puts(s);free(s);free(r.body);yyjson_mut_doc_free(out);yyjson_doc_free(d);
    }
    free(line);return ferror(stdin)?1:0;
}
