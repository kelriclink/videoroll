/* Debug-only synthetic creator row fixture, not live verification. */
#include "videoroll/bili_activity_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static vr_activity_text text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_activity_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_activity_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *v){
    yyjson_mut_val *out=yyjson_mut_obj(d);if(!out)return NULL;
    const char *op=yyjson_get_str(yyjson_obj_get(v,"op")),*detail=NULL;char *body=NULL;
    int status;size_t length=0;bool keyword=op&&!strcmp(op,"keyword"),mapping=op&&!strcmp(op,"mapping");
    if(keyword){
        yyjson_val *tags=yyjson_obj_get(v,"tags");size_t n=yyjson_arr_size(tags);
        vr_activity_text *t=n?calloc(n,sizeof(*t)):NULL;if(n&&!t)return NULL;
        for(size_t i=0;i<n;i++)t[i]=text(yyjson_arr_get(tags,i));
        status=vr_activity_keyword(text(yyjson_obj_get(v,"activity_name")),t,n,
            text(yyjson_obj_get(v,"title")),&body,&length,&detail);free(t);
    }else if(mapping){
        status=vr_activity_mapping(text(yyjson_obj_get(v,"name")),text(yyjson_obj_get(v,"rows")),
            text(yyjson_obj_get(v,"public_rules")),&body,&detail);
    }else{
        yyjson_val *topic=yyjson_obj_get(v,"topic"),*mission=yyjson_obj_get(v,"mission");
        status=vr_activity_verify(yyjson_is_int(topic),yyjson_get_sint(topic),yyjson_is_int(mission),
            yyjson_get_sint(mission),(uint8_t)yyjson_get_uint(yyjson_obj_get(v,"copyright")),
            text(yyjson_obj_get(v,"rows")),&detail);
    }
    bool ok=yyjson_mut_obj_add_int(d,out,"status",status);
    if(detail)ok=ok&&yyjson_mut_obj_add_strcpy(d,out,"detail",detail);
    if(body&&keyword)ok=ok&&yyjson_mut_obj_add_val(d,out,"keyword",yyjson_mut_strncpy(d,body,length));
    if(body&&mapping){
        yyjson_doc *parsed=yyjson_read(body,strlen(body),0);
        ok=ok&&parsed&&yyjson_mut_obj_add_val(d,out,"mapping",yyjson_val_mut_copy(d,yyjson_doc_get_root(parsed)));
        yyjson_doc_free(parsed);
    }
    free(body);return ok?out:NULL;
}
int main(void){
    const size_t cap=16U*1024U*1024U;char *p=malloc(cap+1U);if(!p)return 2;
    size_t bytes=fread(p,1,cap+1U,stdin);yyjson_doc *in=bytes<=cap?yyjson_read(p,bytes,0):NULL;free(p);
    if(!in||!yyjson_is_arr(yyjson_doc_get_root(in))){yyjson_doc_free(in);return 2;}
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=d?yyjson_mut_arr(d):NULL;
    if(!arr){yyjson_mut_doc_free(d);yyjson_doc_free(in);return 2;}
    yyjson_mut_doc_set_root(d,arr);
    yyjson_val *v;size_t i,n;bool ok=true;
    yyjson_arr_foreach(yyjson_doc_get_root(in),i,n,v)
        if(!yyjson_mut_arr_append(arr,run(d,v))){ok=false;break;}
    p=ok?yyjson_mut_write(d,0,NULL):NULL;yyjson_mut_doc_free(d);yyjson_doc_free(in);
    if(!p)return 2;
    puts(p);free(p);return 0;
}
