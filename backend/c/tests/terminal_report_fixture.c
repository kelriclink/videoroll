#include "videoroll/terminal_report_fixture.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define RAW_MAX (2U*1024U*1024U)
#define ROW_MAX 32U
/* Exact typed unsigned integer literals only. Negative zero, floats and
 * exponent tokens do not silently become typed hypothetical counters. */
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
static bool int_value(yyjson_val *v,int64_t *out){
    uint64_t n;
    if(!uint_value(v,&n)||n>INT64_MAX)return false;
    *out=(int64_t)n;return true;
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
static bool shared_row(yyjson_val *v,vr_terminal_report_shared_row *r){
    const char *const names[]={"assets_len","subtitles_len","deleted_assets","native_assets","deleted_subs",
        "native_subtitles","task_deleted","native_count","task_pending","task_bytes"};
    yyjson_val *out[10];
    if(!fields(v,names,10,out))return false;
    return int_value(out[0],&r->assets_len)&&int_value(out[1],&r->subtitles_len)&&
        int_value(out[2],&r->deleted_assets)&&int_value(out[3],&r->native_assets)&&
        int_value(out[4],&r->deleted_subs)&&int_value(out[5],&r->native_subtitles)&&
        int_value(out[6],&r->task_deleted)&&int_value(out[7],&r->native_count)&&
        int_value(out[8],&r->task_pending)&&uint_value(out[9],&r->task_bytes);
}
static bool native_row(yyjson_val *v,vr_terminal_report_native_row *r){
    const char *const names[]={"removed","released"};yyjson_val *out[2];
    return fields(v,names,2,out)&&uint_value(out[0],&r->removed)&&uint_value(out[1],&r->released);
}
static int project(yyjson_val *raw,char **json,const char **detail){
    *json=NULL;*detail="synthetic numeric report shape outside qualified bounds";
    if(!yyjson_is_str(raw)||!yyjson_get_len(raw)||yyjson_get_len(raw)>RAW_MAX)return 501;
    const char *p=yyjson_get_str(raw);size_t len=yyjson_get_len(raw);
    yyjson_doc *check=yyjson_read(p,len,0);
    if(!check)return 501;
    yyjson_doc_free(check);
    yyjson_doc *doc=yyjson_read(p,len,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return 501;
    const char *const root_names[]={"shared","native"};yyjson_val *out[2];
    int status=501;
    if(!fields(yyjson_doc_get_root(doc),root_names,2,out)||
       !yyjson_is_arr(out[0])||!yyjson_is_arr(out[1])||
       yyjson_arr_size(out[0])>ROW_MAX||yyjson_arr_size(out[1])>ROW_MAX)goto done;
    vr_terminal_report_shared_row shared[ROW_MAX];
    vr_terminal_report_native_row native[ROW_MAX];
    yyjson_val *row;size_t i,n;
    yyjson_arr_foreach(out[0],i,n,row)if(!shared_row(row,&shared[i]))goto done;
    yyjson_arr_foreach(out[1],i,n,row)if(!native_row(row,&native[i]))goto done;
    status=vr_terminal_report_project(shared,yyjson_arr_size(out[0]),native,yyjson_arr_size(out[1]),json,detail);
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
