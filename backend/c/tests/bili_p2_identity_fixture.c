#include "videoroll/bili_p2_identity_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static vr_p2_identity_text text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_p2_identity_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_p2_identity_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *v){
    yyjson_mut_val *o=yyjson_mut_obj(d);if(!o)return NULL;
    const char *op=yyjson_get_str(yyjson_obj_get(v,"op")),*detail=NULL;
    yyjson_val *uploaded=yyjson_obj_get(v,"uploaded"),*historical=yyjson_obj_get(v,"historical");
    vr_p2_identity_snapshot snapshot={
        .aid=yyjson_get_sint(yyjson_obj_get(v,"aid")),.uploaded_cid=yyjson_get_sint(uploaded),
        .new_cid=yyjson_get_sint(yyjson_obj_get(v,"new_cid")),
        .historical_cid=yyjson_get_sint(yyjson_obj_get(historical,"cid")),
        .has_uploaded=uploaded&&!yyjson_is_null(uploaded),.has_historical=historical&&!yyjson_is_null(historical),
        .historical_bvid=text(yyjson_obj_get(historical,"bvid")),.operator_evidence=text(yyjson_obj_get(v,"evidence")),
    };
    vr_p2_identity_mode mode=VR_P2_INITIAL;
    if(op&&!strcmp(op,"second"))mode=VR_P2_SECOND;
    if(op&&!strcmp(op,"after"))mode=VR_P2_AFTER;
    bool result=false;
    int status=vr_bili_p2_identity_read(mode,text(yyjson_obj_get(v,"current")),text(yyjson_obj_get(v,"previous")),&snapshot,&result,&detail);
    bool ok=yyjson_mut_obj_add_int(d,o,"status",status);
    if(detail)ok=ok&&yyjson_mut_obj_add_strcpy(d,o,"detail",detail);
    if(status==200)ok=ok&&yyjson_mut_obj_add_bool(d,o,"result",result);
    return ok?o:NULL;
}
int main(void){
    const size_t cap=16U*1024U*1024U;char *p=malloc(cap+1U);if(!p)return 2;
    size_t bytes=fread(p,1,cap+1U,stdin);yyjson_doc *in=bytes<=cap?yyjson_read(p,bytes,0):NULL;free(p);
    if(!in||!yyjson_is_arr(yyjson_doc_get_root(in))){yyjson_doc_free(in);return 2;}
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=d?yyjson_mut_arr(d):NULL;
    if(!arr){yyjson_mut_doc_free(d);yyjson_doc_free(in);return 2;}
    yyjson_mut_doc_set_root(d,arr);yyjson_val *v;size_t i,n;bool ok=true;
    yyjson_arr_foreach(yyjson_doc_get_root(in),i,n,v)if(!yyjson_mut_arr_append(arr,run(d,v))){ok=false;break;}
    p=ok?yyjson_mut_write(d,0,NULL):NULL;yyjson_mut_doc_free(d);yyjson_doc_free(in);
    if(!p)return 2;
    puts(p);free(p);return 0;
}
