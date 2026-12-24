#include "videoroll/asr_option_diagnostic.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool markers(yyjson_val *list, vr_aod_marker *out,size_t count) {
    if (!yyjson_is_arr(list) || yyjson_arr_size(list)!=count) return false;
    for (size_t i=0;i<count;++i) {
        yyjson_val *v=yyjson_arr_get(list,i);
        if (!yyjson_is_uint(v) || yyjson_get_uint(v)>=VR_AOD_MARKER_COUNT) return false;
        out[i]=(vr_aod_marker)yyjson_get_uint(v);
    }
    return true;
}

static bool parse(const char *line,vr_aod_input *in) {
    yyjson_doc *doc=yyjson_read(line,strlen(line),0);
    if (!doc) return false;
    yyjson_val *root=yyjson_doc_get_root(doc);
    bool ok=yyjson_is_arr(root) && yyjson_arr_size(root)==3U;
    yyjson_val *mode=ok?yyjson_arr_get(root,0):NULL;
    ok=ok && yyjson_is_uint(mode) && yyjson_get_uint(mode)<=VR_AOD_MINIMAL;
    if (ok) {
        in->mode=(vr_aod_mode)yyjson_get_uint(mode);
        ok=markers(yyjson_arr_get(root,1),in->supplied,8U) &&
           markers(yyjson_arr_get(root,2),in->stored,6U);
    }
    yyjson_doc_free(doc);
    return ok;
}

static bool emit(const vr_aod_result *r) {
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    if (!d) return false;
    yyjson_mut_val *obj=yyjson_mut_obj(d),*options=yyjson_mut_arr(d);
    bool ok=obj && options;
    if (ok) {
        yyjson_mut_doc_set_root(d,obj);
        ok=yyjson_mut_obj_add_str(d,obj,"scope",r->scope);
    }
    if (ok && r->error[0]) ok=yyjson_mut_obj_add_str(d,obj,"error",r->error);
    else if (ok) ok=yyjson_mut_obj_add_val(d,obj,"options",options);
    for (size_t i=0;ok && i<r->count;++i) {
        yyjson_mut_val *pair=yyjson_mut_arr(d);
        ok=pair && yyjson_mut_arr_append(pair,yyjson_mut_str(d,r->pairs[i].label)) &&
           yyjson_mut_arr_append(pair,yyjson_mut_str(d,r->pairs[i].value)) &&
           yyjson_mut_arr_append(options,pair);
    }
    char *wire=ok?yyjson_mut_write(d,0,NULL):NULL;
    ok=wire && puts(wire)>=0;
    free(wire);
    yyjson_mut_doc_free(d);
    return ok;
}

int main(void) {
    char line[512];
    while (fgets(line,sizeof(line),stdin)) {
        if (!strchr(line,'\n') && !feof(stdin)) return 2;
        vr_aod_input input;
        vr_aod_result result;
        if (!parse(line,&input) || !vr_asr_option_diagnostic(&input,&result)) {
            if (puts("HOLD")<0) return 2;
        } else if (!emit(&result)) return 2;
    }
    return ferror(stdin)?2:0;
}
