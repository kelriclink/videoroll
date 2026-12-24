#include "videoroll/bili_archive_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static vr_bili_archive_text text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_bili_archive_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_bili_archive_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *v){
    yyjson_mut_val *root=yyjson_mut_obj(d);if(!root)return NULL;
    yyjson_val *p=yyjson_obj_get(v,"parts");size_t count=yyjson_arr_size(p);
    vr_bili_archive_part parts[2]={0};size_t i,n;yyjson_val *item;
    if(count<=2)yyjson_arr_foreach(p,i,n,item){
        parts[i]=(vr_bili_archive_part){text(yyjson_obj_get(item,"filename")),text(yyjson_obj_get(item,"title")),yyjson_get_sint(yyjson_obj_get(item,"cid"))};
    }
    char *json=NULL,detail[256];
    int status=vr_bili_archive_body(text(yyjson_obj_get(v,"raw")),yyjson_get_bool(yyjson_obj_get(v,"direct")),parts,count,&json,detail);
    bool ok=yyjson_mut_obj_add_int(d,root,"status",status);
    if(detail[0])ok=ok&&yyjson_mut_obj_add_strcpy(d,root,"detail",detail);
    if(json){
        yyjson_doc *doc=yyjson_read(json,strlen(json),0);
        ok=ok&&doc&&yyjson_mut_obj_add_val(d,root,"body",yyjson_val_mut_copy(d,yyjson_doc_get_root(doc)));
        yyjson_doc_free(doc);
    }
    free(json);return ok?root:NULL;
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
