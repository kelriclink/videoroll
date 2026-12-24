#include "videoroll/workdir_report_fixture.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define RAW_MAX (2U*1024U*1024U)
#define OBS_MAX 50U
#define ERROR_MAX 1024U

static bool uint_value(yyjson_val *v,uint64_t *out){
    if(!yyjson_is_raw(v))return false;
    const char *p=yyjson_get_raw(v);size_t len=yyjson_get_len(v);uint64_t n=0;
    if(!p||!len)return false;
    for(size_t i=0;i<len;++i){
        unsigned char c=(unsigned char)p[i];
        if(c<'0'||c>'9')return false;
        unsigned d=(unsigned)(c-'0');
        if(n>(UINT64_MAX-d)/10U)return false;
        n=n*10U+d;
    }
    *out=n;return true;
}
static bool fields(yyjson_val *v,const char *const *names,size_t count,yyjson_val **out){
    if(!yyjson_is_obj(v)||yyjson_obj_size(v)!=count)return false;
    for(size_t i=0;i<count;++i)out[i]=NULL;
    yyjson_val *k,*item;size_t i,n;
    yyjson_obj_foreach(v,i,n,k,item){
        bool found=false;
        for(size_t j=0;j<count;++j)if(yyjson_get_len(k)==strlen(names[j])&&
                !memcmp(yyjson_get_str(k),names[j],yyjson_get_len(k))){
            if(out[j])return false;
            out[j]=item;found=true;break;
        }
        if(!found)return false;
    }
    return true;
}
static bool span(yyjson_val *v,vr_workdir_report_text *out){
    if(!yyjson_is_str(v))return false;
    *out=(vr_workdir_report_text){yyjson_get_str(v),yyjson_get_len(v)};
    return true;
}
static bool after_row(yyjson_val *v,vr_workdir_report_after *a){
    const char *const names[]={"scanned_dirs","reclaimable_dirs","total_bytes","reclaimable_bytes"};
    yyjson_val *out[4];
    return fields(v,names,4,out)&&uint_value(out[0],&a->scanned_dirs)&&
        uint_value(out[1],&a->reclaimable_dirs)&&uint_value(out[2],&a->total_bytes)&&
        uint_value(out[3],&a->reclaimable_bytes);
}
static bool observation(yyjson_val *v,vr_workdir_report_observation *o){
    const char *const names[]={"marker","size_bytes"};yyjson_val *out[2];
    return fields(v,names,2,out)&&span(out[0],&o->marker)&&uint_value(out[1],&o->size_bytes);
}
static int project(yyjson_val *raw,char **json,const char **detail){
    *json=NULL;*detail="synthetic workdir report shape outside qualified bounds";
    if(!yyjson_is_str(raw)||!yyjson_get_len(raw)||yyjson_get_len(raw)>RAW_MAX)return 501;
    const char *p=yyjson_get_str(raw);size_t len=yyjson_get_len(raw);
    yyjson_doc *check=yyjson_read(p,len,0);
    if(!check)return 501;
    yyjson_doc_free(check);
    yyjson_doc *doc=yyjson_read(p,len,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return 501;
    const char *const keys[]={"after","observations","errors"};yyjson_val *out[3];
    int status=501;
    vr_workdir_report_after after;
    if(!fields(yyjson_doc_get_root(doc),keys,3,out)||!after_row(out[0],&after)||
       !yyjson_is_arr(out[1])||!yyjson_is_arr(out[2])||
       yyjson_arr_size(out[1])>OBS_MAX||yyjson_arr_size(out[2])>ERROR_MAX)goto done;
    vr_workdir_report_observation obs[OBS_MAX];
    vr_workdir_report_text errors[ERROR_MAX];
    yyjson_val *item;size_t i,n;
    yyjson_arr_foreach(out[1],i,n,item)if(!observation(item,&obs[i]))goto done;
    yyjson_arr_foreach(out[2],i,n,item)if(!span(item,&errors[i]))goto done;
    status=vr_workdir_report_overlay(&after,obs,yyjson_arr_size(out[1]),errors,yyjson_arr_size(out[2]),json,detail);
done:
    yyjson_doc_free(doc);return status;
}
static yyjson_mut_val *run(yyjson_mut_doc *doc,yyjson_val *v){
    yyjson_mut_val *o=yyjson_mut_obj(doc);if(!o)return NULL;
    const char *detail=NULL;char *json=NULL;
    int status=project(v,&json,&detail);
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
        yyjson_mut_val *o=run(doc,v);
        if(!o||!yyjson_mut_arr_append(arr,o)){ok=false;break;}
    }
    p=ok?yyjson_mut_write(doc,0,NULL):NULL;yyjson_mut_doc_free(doc);yyjson_doc_free(in);
    if(!p)return 2;
    puts(p);free(p);return 0;
}
