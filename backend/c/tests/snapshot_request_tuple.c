#include "videoroll/snapshot_request_tuple.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
#define LINE_CAP (128U*1024U)
static vr_snapshot_text text(yyjson_val *o,const char *k){yyjson_val *v=yyjson_obj_get(o,k);return(vr_snapshot_text){yyjson_get_str(v),yyjson_is_str(v)?yyjson_get_len(v):0U};}
static bool flag(yyjson_val *o,const char *k){return yyjson_get_bool(yyjson_obj_get(o,k));}
int main(void){
    char *line=malloc(LINE_CAP);assert(line);
    while(fgets(line,(int)LINE_CAP,stdin)){
        size_t n=strlen(line);assert(n&&line[n-1U]=='\n');yyjson_doc *d=yyjson_read(line,n,0);assert(d);
        yyjson_val *o=yyjson_doc_get_root(d);
        vr_snapshot_request_input in={.typed=flag(o,"typed"),.embedding_wrapper=flag(o,"embedding_wrapper"),
            .prior_wrapper_qualified=flag(o,"prior_wrapper_qualified"),.gate=text(o,"gate"),.engine=text(o,"engine"),
            .model=text(o,"model"),.name=text(o,"name"),.revision=text(o,"revision"),.force=flag(o,"force")};
        vr_snapshot_request_result r=vr_snapshot_request_tuple(&in);
        yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);assert(out);yyjson_mut_val *root=yyjson_mut_obj(out);assert(root);yyjson_mut_doc_set_root(out,root);
        assert(yyjson_mut_obj_add_bool(out,root,"ready",r.ready));assert(yyjson_mut_obj_add_uint(out,root,"status",r.status));
        if(r.ready){assert(!r.detail[0]&&r.status==0U);assert(yyjson_mut_obj_add_str(out,root,"repo",r.repo));
            assert(yyjson_mut_obj_add_str(out,root,"name",r.name));assert(yyjson_mut_obj_add_str(out,root,"revision",r.revision));assert(yyjson_mut_obj_add_bool(out,root,"force",r.force));}
        else{assert(!r.repo[0]&&!r.name[0]&&!r.revision[0]&&r.detail[0]);assert(yyjson_mut_obj_add_str(out,root,"detail",r.detail));}
        char *s=yyjson_mut_write(out,0,NULL);assert(s);puts(s);free(s);yyjson_mut_doc_free(out);yyjson_doc_free(d);
    }
    free(line);return ferror(stdin)?1:0;
}
