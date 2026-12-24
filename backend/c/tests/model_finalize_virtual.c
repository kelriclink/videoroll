#include "videoroll/model_finalize_virtual.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static bool flag(yyjson_val *o,const char *k){return yyjson_get_bool(yyjson_obj_get(o,k));}
int main(void){
    char line[4096];
    while(fgets(line,(int)sizeof(line),stdin)){
        yyjson_doc *d=yyjson_read(line,strlen(line),0);assert(d);
        yyjson_val *o=yyjson_doc_get_root(d);
        vr_model_finalize_virtual_input in={.prior_exists=flag(o,"prior_exists"),.prior_stream_ok=flag(o,"prior_stream_ok"),
           .backup_move_ok=flag(o,"backup_move_ok"),.stage_move_ok=flag(o,"stage_move_ok"),.restore_ok=flag(o,"restore_ok"),
           .backup_cleanup_ok=flag(o,"backup_cleanup_ok"),.inspect_ok=flag(o,"inspect_ok"),.stage_cleanup_ok=flag(o,"stage_cleanup_ok")};
        vr_model_finalize_virtual_result r=vr_model_finalize_virtual(&in);
        yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);assert(out);yyjson_mut_val *root=yyjson_mut_obj(out);assert(root);yyjson_mut_doc_set_root(out,root);
        assert(yyjson_mut_obj_add_uint(out,root,"dest",(unsigned)r.dest));assert(yyjson_mut_obj_add_bool(out,root,"backup",r.old_backup));
        assert(yyjson_mut_obj_add_bool(out,root,"staging",r.new_staging));assert(yyjson_mut_obj_add_uint(out,root,"attempts",r.attempts));
        assert(yyjson_mut_obj_add_bool(out,root,"ready",r.ready));assert(yyjson_mut_obj_add_uint(out,root,"status",r.status));
        assert(r.detail?yyjson_mut_obj_add_str(out,root,"detail",r.detail):yyjson_mut_obj_add_null(out,root,"detail"));
        char *s=yyjson_mut_write(out,0,NULL);assert(s);puts(s);free(s);yyjson_mut_doc_free(out);yyjson_doc_free(d);
    }
    return ferror(stdin)?1:0;
}
