#include "videoroll/bili_collection_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static vr_bili_collection_text text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_bili_collection_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_bili_collection_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *v){
    yyjson_mut_val *o=yyjson_mut_obj(d);if(!o)return NULL;
    const char *op=yyjson_get_str(yyjson_obj_get(v,"op")),*detail=NULL;
    char *json=NULL;int status;
    if(op&&!strcmp(op,"lookup")){
        yyjson_val *p=yyjson_obj_get(v,"pages"),*known=yyjson_obj_get(v,"known");
        size_t count=yyjson_arr_size(p),n=0;
        vr_bili_collection_text pages[100]={0};yyjson_val *item;size_t i,m;
        yyjson_arr_foreach(p,i,m,item){if(i>=100)break;pages[n++]=text(item);}
        status=vr_bili_collection_lookup(text(yyjson_obj_get(v,"title")),known&&!yyjson_is_null(known),
            yyjson_get_sint(known),pages,count<100?count:100,&json,&detail);
    }else if(op&&!strcmp(op,"author")){
        status=vr_bili_collection_author(text(yyjson_obj_get(v,"raw")),&json,&detail);
    }else status=vr_bili_collection_assigned(text(yyjson_obj_get(v,"raw")),&json,&detail);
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
