/* Debug-only synthetic response classifier/description projection. */
#include "videoroll/bili_receipt_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static vr_bili_receipt_text text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_bili_receipt_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_bili_receipt_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *v){
    yyjson_mut_val *root=yyjson_mut_obj(d);if(!root)return NULL;
    const char *op=yyjson_get_str(yyjson_obj_get(v,"op")),*detail=NULL;char *json=NULL;
    bool revision=op&&!strcmp(op,"description");int status;
    if(revision){
        yyjson_val *v2=yyjson_obj_get(v,"desc_v2");
        status=vr_bili_description_proposal(text(yyjson_obj_get(v,"desc")),v2&&!yyjson_is_null(v2),&json,&detail);
    }else{
        vr_bili_receipt_mode mode=VR_BILI_SUBMIT_RECEIPT;
        if(op&&!strcmp(op,"upload"))mode=VR_BILI_OK_UPLOAD;
        else if(op&&!strcmp(op,"submit_ok"))mode=VR_BILI_OK_SUBMIT;
        status=vr_bili_receipt_classify(text(yyjson_obj_get(v,"raw")),mode,
            (size_t)yyjson_get_uint(yyjson_obj_get(v,"parts")),&json,&detail);
    }
    bool ok=yyjson_mut_obj_add_int(d,root,"status",status);
    if(detail)ok=ok&&yyjson_mut_obj_add_strcpy(d,root,"detail",detail);
    if(json){
        yyjson_doc *r=yyjson_read(json,strlen(json),0);
        ok=ok&&r&&yyjson_mut_obj_add_val(d,root,revision?"proposal":"receipt",
            yyjson_val_mut_copy(d,yyjson_doc_get_root(r)));
        yyjson_doc_free(r);
    }else if(revision&&status==200)ok=ok&&yyjson_mut_obj_add_null(d,root,"proposal");
    free(json);return ok?root:NULL;
}
int main(void){
    const size_t cap=16U*1024U*1024U;char *p=malloc(cap+1U);if(!p)return 2;
    size_t bytes=fread(p,1,cap+1U,stdin);yyjson_doc *in=bytes<=cap?yyjson_read(p,bytes,0):NULL;free(p);
    if(!in||!yyjson_is_arr(yyjson_doc_get_root(in))){yyjson_doc_free(in);return 2;}
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=d?yyjson_mut_arr(d):NULL;
    if(!arr){yyjson_mut_doc_free(d);yyjson_doc_free(in);return 2;}
    yyjson_mut_doc_set_root(d,arr);yyjson_val *v;size_t i,n;bool ok=true;
    yyjson_arr_foreach(yyjson_doc_get_root(in),i,n,v)
        if(!yyjson_mut_arr_append(arr,run(d,v))){ok=false;break;}
    p=ok?yyjson_mut_write(d,0,NULL):NULL;yyjson_mut_doc_free(d);yyjson_doc_free(in);
    if(!p)return 2;
    puts(p);free(p);return 0;
}
