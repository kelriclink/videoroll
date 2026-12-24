#include "videoroll/bili_subtitle_plan_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static vr_bili_subtitle_plan_text text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_bili_subtitle_plan_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_bili_subtitle_plan_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *v){
    yyjson_mut_val *o=yyjson_mut_obj(d);if(!o)return NULL;
    const char *op=yyjson_get_str(yyjson_obj_get(v,"op")),*detail=NULL;
    char *json=NULL;int status;
    vr_bili_subtitle_plan_text raw=text(yyjson_obj_get(v,"raw"));
    if(op&&!strcmp(op,"tracks")){
        status=vr_bili_subtitle_select_tracks(raw,text(yyjson_obj_get(v,"target")),text(yyjson_obj_get(v,"source")),&json,&detail);
    }else{
        int64_t expected=yyjson_get_sint(yyjson_obj_get(v,"expected"));
        if(expected<INT16_MIN||expected>INT16_MAX){status=501;detail="synthetic expected part count outside i16";}
        else status=vr_bili_subtitle_project_cids(raw,op&&!strcmp(op,"owner"),
            yyjson_get_sint(yyjson_obj_get(v,"aid")),text(yyjson_obj_get(v,"bvid")),(int16_t)expected,&json,&detail);
    }
    bool ok=yyjson_mut_obj_add_int(d,o,"status",status);
    if(detail)ok=ok&&yyjson_mut_obj_add_strcpy(d,o,"detail",detail);
    if(json){
        yyjson_doc *doc=yyjson_read(json,strlen(json),0);
        ok=ok&&doc&&yyjson_mut_obj_add_val(d,o,"result",yyjson_val_mut_copy(d,yyjson_doc_get_root(doc)));
        yyjson_doc_free(doc);
    }
    free(json);return ok?o:NULL;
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
