#include "videoroll/sau_login_label_fixture.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

static bool lit(yyjson_val *v,const char *text){
    size_t n=strlen(text);
    return yyjson_is_str(v)&&yyjson_get_len(v)==n&&!memcmp(yyjson_get_str(v),text,n);
}
static bool fields(yyjson_val *v,vr_sau_login_label_observation *observation,bool *secondary){
    if(!yyjson_is_obj(v)||yyjson_obj_size(v)!=2U)return false;
    yyjson_val *key,*item,*obs=NULL,*sec=NULL;size_t i,n;
    yyjson_obj_foreach(v,i,n,key,item){
        if(lit(key,"observation")&&!obs)obs=item;
        else if(lit(key,"secondary_ok")&&!sec)sec=item;
        else return false;
    }
    if(!yyjson_is_bool(sec))return false;
    *secondary=yyjson_get_bool(sec);
    if(lit(obs,"observed_timeout"))*observation=VR_SAU_LOGIN_LABEL_TIMEOUT;
    else if(lit(obs,"observed_canceled"))*observation=VR_SAU_LOGIN_LABEL_CANCELED;
    else if(lit(obs,"observed_state_unavailable"))*observation=VR_SAU_LOGIN_LABEL_STATE_UNAVAILABLE;
    else if(lit(obs,"observed_ok"))*observation=VR_SAU_LOGIN_LABEL_OK;
    else if(lit(obs,"observed_nonzero"))*observation=VR_SAU_LOGIN_LABEL_NONZERO;
    else if(lit(obs,"observed_wait_error"))*observation=VR_SAU_LOGIN_LABEL_WAIT_ERROR;
    else return false;
    return true;
}
static yyjson_mut_val *run(yyjson_mut_doc *doc,yyjson_val *v){
    yyjson_mut_val *o=yyjson_mut_obj(doc);if(!o)return NULL;
    vr_sau_login_label_observation obs;bool secondary;
    const char *label=NULL,*message=NULL;
    int status=fields(v,&obs,&secondary)?vr_sau_login_label_fixture(obs,secondary,&label,&message):501;
    bool ok=yyjson_mut_obj_add_int(doc,o,"status",status);
    if(status==200){
        yyjson_mut_val *r=yyjson_mut_obj(doc);
        ok=ok&&r&&yyjson_mut_obj_add_str(doc,r,"status",label)&&yyjson_mut_obj_add_str(doc,r,"message",message)&&
            yyjson_mut_obj_add_bool(doc,r,"hypothetical",true)&&
            yyjson_mut_obj_add_val(doc,o,"result",r);
    }else ok=ok&&yyjson_mut_obj_add_str(doc,o,"detail","synthetic observation outside qualified bounds");
    return ok?o:NULL;
}
int main(void){
    const size_t cap=2U*1024U*1024U;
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
