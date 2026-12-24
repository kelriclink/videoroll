/* Explicit Debug-only synthetic stdin fixture; no DB/model/network. */
#include "videoroll/publish_review_model_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

static vr_review_text text(yyjson_val *v) {
    if (!yyjson_is_str(v)) return (vr_review_text){NULL,0};
    return (vr_review_text){yyjson_get_str(v),yyjson_get_len(v)};
}
static yyjson_mut_val *run(yyjson_mut_doc *out,yyjson_val *input) {
    yyjson_mut_val *root=yyjson_mut_obj(out);
    if (!root) return NULL;
    vr_review_model_plan plan={0};
    const char *detail=NULL;
    char *report=NULL;
    yyjson_val *ctx=yyjson_obj_get(input,"context");
    int status=vr_review_model_plan_make(text(yyjson_obj_get(input,"title")),
        text(yyjson_obj_get(input,"summary")),text(yyjson_obj_get(input,"subtitle")),
        text(yyjson_obj_get(input,"rules")),yyjson_is_uint(ctx),yyjson_get_uint(ctx),
        &plan,&detail);
    if (status==200) {
        yyjson_mut_val *p=yyjson_mut_obj(out),*windows=yyjson_mut_arr(out);
        if (!p || !windows || !yyjson_mut_obj_add_uint(out,p,"width",(uint64_t)plan.width) ||
            !yyjson_mut_obj_add_uint(out,p,"overlap",(uint64_t)plan.overlap) ||
            !yyjson_mut_obj_add_val(out,p,"windows",windows) ||
            !yyjson_mut_obj_add_val(out,root,"plan",p)) goto memory;
        for (size_t i=0;i<plan.count;i++) {
            yyjson_mut_val *span=yyjson_mut_arr(out);
            if (!span || !yyjson_mut_arr_append(span,yyjson_mut_uint(out,(uint64_t)plan.windows[i].offset)) ||
                !yyjson_mut_arr_append(span,yyjson_mut_uint(out,(uint64_t)plan.windows[i].length)) ||
                !yyjson_mut_arr_append(windows,span)) goto memory;
        }
        if (!yyjson_get_bool(yyjson_obj_get(input,"plan_only"))) {
            /* Gather views only; the core inspects their contents lazily. */
            yyjson_val *a=yyjson_obj_get(input,"envelopes");
            size_t count=yyjson_arr_size(a);
            vr_review_text *values=count?calloc(count,sizeof(*values)):NULL;
            if (count && !values) goto memory;
            for (size_t i=0;i<count;i++) values[i]=text(yyjson_arr_get(a,i));
            status=vr_review_model_aggregate(&plan,values,count,&report,&detail);
            free(values);
            if (status==200) {
                yyjson_doc *d=yyjson_read(report,strlen(report),0);
                bool ok=d && yyjson_mut_obj_add_val(out,root,"response",
                    yyjson_val_mut_copy(out,yyjson_doc_get_root(d)));
                yyjson_doc_free(d);
                if (!ok) goto memory;
            }
        }
    }
    if (!yyjson_mut_obj_add_int(out,root,"status",status) ||
        (detail && !yyjson_mut_obj_add_strcpy(out,root,"detail",detail))) goto memory;
    free(report);vr_review_model_plan_clear(&plan);return root;
memory:
    free(report);vr_review_model_plan_clear(&plan);return NULL;
}
int main(void) {
    const size_t cap=16U*1024U*1024U;
    char *input=malloc(cap+1U);
    if (!input) return 2;
    size_t bytes=fread(input,1,cap+1U,stdin);
    yyjson_doc *parsed=bytes<=cap?yyjson_read(input,bytes,0):NULL;
    free(input);
    if (!parsed || !yyjson_is_arr(yyjson_doc_get_root(parsed))) { yyjson_doc_free(parsed);return 2; }
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *array=out?yyjson_mut_arr(out):NULL;
    if (!array) { yyjson_mut_doc_free(out);yyjson_doc_free(parsed);return 2; }
    yyjson_mut_doc_set_root(out,array);
    yyjson_val *v;size_t i,n;
    bool ok=true;
    yyjson_arr_foreach(yyjson_doc_get_root(parsed),i,n,v)
        if (!yyjson_mut_arr_append(array,run(out,v))) { ok=false;break; }
    char *raw=ok?yyjson_mut_write(out,0,NULL):NULL;
    yyjson_mut_doc_free(out);yyjson_doc_free(parsed);
    if (!raw) return 2;
    puts(raw);free(raw);return 0;
}
