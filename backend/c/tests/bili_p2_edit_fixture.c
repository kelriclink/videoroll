/* Debug-only inert synthetic owner edit payload fixture, no account/media. */
#include "videoroll/bili_p2_edit_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static vr_p2_edit_text text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_p2_edit_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_p2_edit_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *v){
    yyjson_mut_val *root=yyjson_mut_obj(d);if(!root)return NULL;
    const char *detail=NULL;char *json=NULL;
    int status=vr_bili_p2_edit_payload(text(yyjson_obj_get(v,"owner")),
        yyjson_get_sint(yyjson_obj_get(v,"aid")),text(yyjson_obj_get(v,"filename")),
        yyjson_get_sint(yyjson_obj_get(v,"cid")),text(yyjson_obj_get(v,"title")),
        text(yyjson_obj_get(v,"fixture_token")),&json,&detail);
    bool ok=yyjson_mut_obj_add_int(d,root,"status",status);
    if(detail)ok=ok&&yyjson_mut_obj_add_strcpy(d,root,"detail",detail);
    if(json){
        yyjson_doc *r=yyjson_read(json,strlen(json),0);
        ok=ok&&r&&yyjson_mut_obj_add_val(d,root,"body",yyjson_val_mut_copy(d,yyjson_doc_get_root(r)));
        yyjson_doc_free(r);
    }
    free(json);return ok?root:NULL;
}
int main(void){
    const size_t cap=16U*1024U*1024U;char *p=malloc(cap+1U);if(!p)return 2;
    size_t n=fread(p,1,cap+1U,stdin);yyjson_doc *in=n<=cap?yyjson_read(p,n,0):NULL;free(p);
    if(!in||!yyjson_is_arr(yyjson_doc_get_root(in))){yyjson_doc_free(in);return 2;}
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=d?yyjson_mut_arr(d):NULL;
    if(!arr){yyjson_mut_doc_free(d);yyjson_doc_free(in);return 2;}
    yyjson_mut_doc_set_root(d,arr);
    yyjson_val *v;size_t i,m;bool ok=true;
    yyjson_arr_foreach(yyjson_doc_get_root(in),i,m,v)
        if(!yyjson_mut_arr_append(arr,run(d,v))){ok=false;break;}
    p=ok?yyjson_mut_write(d,0,NULL):NULL;yyjson_mut_doc_free(d);yyjson_doc_free(in);
    if(!p)return 2;
    puts(p);free(p);return 0;
}
