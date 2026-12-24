/* Debug-only pure synthetic stdin driver; no transport or publication. */
#include "videoroll/bilibili_tag_resolution_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static vr_bili_tag_text text(yyjson_val *v) {
    return yyjson_is_str(v)?(vr_bili_tag_text){yyjson_get_str(v),yyjson_get_len(v)}:
        (vr_bili_tag_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *v) {
    yyjson_mut_val *out=yyjson_mut_obj(d);
    if (!out) return NULL;
    yyjson_val *raw=yyjson_obj_get(v,"explicit");
    size_t n=yyjson_arr_size(raw);
    vr_bili_tag_text *tags=n?calloc(n,sizeof(*tags)):NULL;
    if (n && !tags) return NULL;
    for (size_t i=0;i<n;i++) tags[i]=text(yyjson_arr_get(raw,i));
    const char *detail=NULL;char *audit=NULL;
    int status=vr_bili_tag_resolution(tags,n,yyjson_get_bool(yyjson_obj_get(v,"automatic")),
        yyjson_get_bool(yyjson_obj_get(v,"external")),text(yyjson_obj_get(v,"analysis")),
        text(yyjson_obj_get(v,"recommendation")),&audit,&detail);
    free(tags);
    bool ok=yyjson_mut_obj_add_int(d,out,"status",status);
    if (detail) ok=ok && yyjson_mut_obj_add_strcpy(d,out,"detail",detail);
    if (audit) {
        yyjson_doc *r=yyjson_read(audit,strlen(audit),0);
        ok=ok && r && yyjson_mut_obj_add_val(d,out,"audit",yyjson_val_mut_copy(d,yyjson_doc_get_root(r)));
        yyjson_doc_free(r);
    }
    free(audit);
    return ok?out:NULL;
}
int main(void) {
    size_t cap=16U*1024U*1024U;
    char *raw=malloc(cap+1U);
    if (!raw) return 2;
    size_t bytes=fread(raw,1,cap+1U,stdin);
    yyjson_doc *in=bytes<=cap?yyjson_read(raw,bytes,0):NULL;
    free(raw);
    if (!in || !yyjson_is_arr(yyjson_doc_get_root(in))) { yyjson_doc_free(in);return 2; }
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *array=doc?yyjson_mut_arr(doc):NULL;
    if (!array) { yyjson_mut_doc_free(doc);yyjson_doc_free(in);return 2; }
    yyjson_mut_doc_set_root(doc,array);
    size_t i,n;yyjson_val *v;bool ok=true;
    yyjson_arr_foreach(yyjson_doc_get_root(in),i,n,v)
        if (!yyjson_mut_arr_append(array,run(doc,v))) { ok=false;break; }
    raw=ok?yyjson_mut_write(doc,0,NULL):NULL;
    yyjson_mut_doc_free(doc);yyjson_doc_free(in);
    if (!raw) return 2;
    puts(raw);free(raw);return 0;
}
