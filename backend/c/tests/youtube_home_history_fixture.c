#include "videoroll/youtube_home_history_fixture.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

static vr_youtube_home_history_text text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_youtube_home_history_text){yyjson_get_str(v),yyjson_get_len(v)}:
                             (vr_youtube_home_history_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *doc,yyjson_val *v){
    yyjson_mut_val *o=yyjson_mut_obj(doc);if(!o)return NULL;
    const char *op=yyjson_get_str(yyjson_obj_get(v,"op")),*detail=NULL;
    char *json=NULL;int status=501;
    vr_youtube_home_history_text raw=text(yyjson_obj_get(v,"raw"));
    if(op&&!strcmp(op,"history")){
        yyjson_val *failure=yyjson_obj_get(v,"failure");
        if(failure&&!yyjson_is_null(failure)&&!yyjson_is_str(failure))
            detail="synthetic failure marker outside qualified bounds";
        else status=vr_youtube_home_history_project(raw,text(failure),&json,&detail);
    }else if(op&&!strcmp(op,"options"))
        status=vr_youtube_home_options_project(raw,&json,&detail);
    else detail="unknown synthetic Home projection";
    bool ok=yyjson_mut_obj_add_int(doc,o,"status",status);
    if(detail)ok=ok&&yyjson_mut_obj_add_strcpy(doc,o,"detail",detail);
    if(status==200){
        yyjson_doc *rj=json?yyjson_read(json,strlen(json),0):NULL;
        ok=ok&&rj&&yyjson_mut_obj_add_val(doc,o,"result",yyjson_val_mut_copy(doc,yyjson_doc_get_root(rj)));
        yyjson_doc_free(rj);
    }
    free(json);return ok?o:NULL;
}
int main(void){
    const size_t cap=16U*1024U*1024U;
    char *p=malloc(cap+1U);if(!p)return 2;
    size_t bytes=fread(p,1,cap+1U,stdin);
    yyjson_doc *in=bytes<=cap?yyjson_read(p,bytes,0):NULL;free(p);
    if(!in||!yyjson_is_arr(yyjson_doc_get_root(in))){yyjson_doc_free(in);return 2;}
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=doc?yyjson_mut_arr(doc):NULL;
    if(!arr){yyjson_mut_doc_free(doc);yyjson_doc_free(in);return 2;}
    yyjson_mut_doc_set_root(doc,arr);
    yyjson_val *v;size_t i,n;bool ok=true;
    yyjson_arr_foreach(yyjson_doc_get_root(in),i,n,v){
        yyjson_mut_val *out=run(doc,v);
        if(!out||!yyjson_mut_arr_append(arr,out)){ok=false;break;}
    }
    p=ok?yyjson_mut_write(doc,0,NULL):NULL;yyjson_mut_doc_free(doc);yyjson_doc_free(in);
    if(!p)return 2;
    puts(p);free(p);return 0;
}
