#define _POSIX_C_SOURCE 200809L
#include "videoroll/agent_serial_virtual_fixture.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_text(yyjson_val *v,const char *s){
    size_t n=strlen(s);return yyjson_is_str(v)&&yyjson_get_len(v)==n&&!memcmp(yyjson_get_str(v),s,n);
}
static bool uint_value(yyjson_val *v,uint64_t *out){
    if(!yyjson_is_uint(v))return false;
    *out=yyjson_get_uint(v);return true;
}
static bool count_value(yyjson_val *v,size_t *out){
    uint64_t x;
    if(!uint_value(v,&x)||x>VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT)return false;
    *out=(size_t)x;return true;
}
static bool action(yyjson_val *v,vr_serial_virtual_action *out){
    if(is_text(v,"finish"))*out=VR_SERIAL_ACTION_FINISH;
    else if(is_text(v,"search_knowledge"))*out=VR_SERIAL_ACTION_KNOWLEDGE;
    else if(is_text(v,"search_web"))*out=VR_SERIAL_ACTION_WEB;
    else if(is_text(v,"other"))*out=VR_SERIAL_ACTION_OTHER;
    else return false;
    return true;
}
static bool role(yyjson_val *v,vr_serial_virtual_role *out){
    if(is_text(v,"assistant"))*out=VR_SERIAL_ROLE_ASSISTANT;
    else if(is_text(v,"user"))*out=VR_SERIAL_ROLE_USER;
    else if(is_text(v,"other"))*out=VR_SERIAL_ROLE_OTHER;
    else return false;
    return true;
}
static bool kind(yyjson_val *v,vr_serial_virtual_kind *out){
    if(is_text(v,"model"))*out=VR_SERIAL_RESERVE_MODEL;
    else if(is_text(v,"knowledge"))*out=VR_SERIAL_RESERVE_KNOWLEDGE;
    else if(is_text(v,"web"))*out=VR_SERIAL_RESERVE_WEB;
    else if(is_text(v,"wiki"))*out=VR_SERIAL_RESERVE_WIKI;
    else if(is_text(v,"page"))*out=VR_SERIAL_RESERVE_PAGE;
    else return false;
    return true;
}
static bool limits(yyjson_val *v,vr_serial_virtual_limits *out){
    yyjson_val *g=yyjson_obj_get(v,"gate");
    if(!yyjson_is_bool(g)||!count_value(yyjson_obj_get(v,"max_steps"),&out->max_steps)||
       !count_value(yyjson_obj_get(v,"max_web"),&out->max_web))return false;
    out->gate=yyjson_get_bool(g);return true;
}
static bool counts(yyjson_val *v,vr_serial_virtual_counts *out){
    return uint_value(yyjson_obj_get(v,"model"),&out->model)&&
        uint_value(yyjson_obj_get(v,"knowledge"),&out->knowledge)&&uint_value(yyjson_obj_get(v,"web"),&out->web);
}
static bool shape(yyjson_val *v,vr_serial_virtual_shape *out,vr_serial_virtual_role *roles,vr_serial_virtual_step *steps){
    uint64_t rev;
    if(!uint_value(yyjson_obj_get(v,"revision"),&rev)||rev>UINT32_MAX||
       !counts(yyjson_obj_get(v,"calls"),&out->calls))return false;
    out->revision=(uint32_t)rev;
    yyjson_val *g=yyjson_obj_get(v,"gate_count"),*p=yyjson_obj_get(v,"pending");
    if(!g||!p)return false;
    out->gate_present=!yyjson_is_null(g);
    if(out->gate_present&&!count_value(g,&out->gate_count))return false;
    out->pending_present=!yyjson_is_null(p);
    if(out->pending_present&&!action(p,&out->pending_action))return false;
    yyjson_val *r=yyjson_obj_get(v,"roles"),*s=yyjson_obj_get(v,"steps");
    if(!yyjson_is_arr(r)||!yyjson_is_arr(s)||yyjson_arr_size(r)>VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT||
       yyjson_arr_size(s)>VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT)return false;
    out->roles=roles;out->role_count=yyjson_arr_size(r);out->steps=steps;out->step_count=yyjson_arr_size(s);
    for(size_t i=0;i<out->role_count;++i)if(!role(yyjson_arr_get(r,i),&roles[i]))return false;
    for(size_t i=0;i<out->step_count;++i){
        yyjson_val *step=yyjson_arr_get(s,i);
        if(!uint_value(yyjson_obj_get(step,"index"),&steps[i].index)||
           !action(yyjson_obj_get(step,"action"),&steps[i].action))return false;
    }
    return count_value(yyjson_obj_get(v,"knowledge_count"),&out->knowledge_count)&&
        count_value(yyjson_obj_get(v,"web_count"),&out->web_count);
}
static bool status(yyjson_mut_doc *d,yyjson_mut_val *o,vr_serial_virtual_status s){
    const char *name=NULL,*error=NULL;
    switch(s){
    case VR_SERIAL_VIRTUAL_OK:name="ok";break;
    case VR_SERIAL_VIRTUAL_INVALID:name="invalid";error="invalid serial research checkpoint";break;
    case VR_SERIAL_VIRTUAL_SIZE:name="unavailable";error="serial research checkpoint size exhausted";break;
    case VR_SERIAL_VIRTUAL_UNSUPPORTED:name="invalid";error="unsupported serial tool";break;
    case VR_SERIAL_VIRTUAL_BUDGET:name="unavailable";error="serial research request budget exhausted";break;
    default:return false;
    }
    return yyjson_mut_obj_add_strcpy(d,o,"status",name)&&
        (error?yyjson_mut_obj_add_strcpy(d,o,"error",error):yyjson_mut_obj_add_null(d,o,"error"));
}
static bool add_counts(yyjson_mut_doc *d,yyjson_mut_val *o,vr_serial_virtual_counts v){
    yyjson_mut_val *a=yyjson_mut_obj_add_obj(d,o,"calls");
    return a&&yyjson_mut_obj_add_uint(d,a,"model",v.model)&&yyjson_mut_obj_add_uint(d,a,"knowledge",v.knowledge)&&
        yyjson_mut_obj_add_uint(d,a,"web",v.web);
}
static bool run(yyjson_val *in,yyjson_mut_doc *d,yyjson_mut_val *o){
    if(!yyjson_is_obj(in))return false;
    yyjson_val *op=yyjson_obj_get(in,"op");
    uint64_t measured;
    if(is_text(op,"size"))
        return uint_value(yyjson_obj_get(in,"encoded_size"),&measured)&&status(d,o,vr_serial_virtual_size(measured));
    vr_serial_virtual_limits l={0};
    if(!limits(yyjson_obj_get(in,"limits"),&l))return false;
    yyjson_val *v=yyjson_obj_get(in,"shape");
    if(is_text(op,"validate")){
        vr_serial_virtual_role roles[VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT];
        vr_serial_virtual_step steps[VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT];vr_serial_virtual_shape ck={0};
        return uint_value(yyjson_obj_get(in,"encoded_size"),&measured)&&shape(v,&ck,roles,steps)&&
            status(d,o,vr_serial_virtual_validate(&l,&ck,measured));
    }
    if(!is_text(op,"reserve"))return false;
    vr_serial_virtual_counts calls={0};yyjson_val *ops=yyjson_obj_get(in,"reserve");
    if(!counts(yyjson_obj_get(v,"calls"),&calls)||!yyjson_is_arr(ops)||yyjson_arr_size(ops)>VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT)return false;
    /* No shape validation or measurement on reserve, like the source method. */
    if(l.max_steps<1U||l.max_steps>8U||l.max_web>4U)return false;
    yyjson_mut_val *arr=yyjson_mut_obj_add_arr(d,o,"events");if(!arr)return false;
    for(size_t i=0;i<yyjson_arr_size(ops);++i){
        vr_serial_virtual_kind k; if(!kind(yyjson_arr_get(ops,i),&k))return false;
        vr_serial_virtual_status s=vr_serial_virtual_reserve(&l,&calls,k);
        yyjson_mut_val *entry=yyjson_mut_obj(d);
        if(!entry||!status(d,entry,s)||!add_counts(d,entry,calls)||!yyjson_mut_arr_append(arr,entry))return false;
    }
    return add_counts(d,o,calls);
}
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *in=yyjson_read(line,(size_t)n,0);yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
        yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;
        bool ok=o&&run(in?yyjson_doc_get_root(in):NULL,d,o)&&yyjson_mut_obj_add_bool(d,o,"ok",true);
        if(!ok){
            yyjson_mut_doc_free(d);d=yyjson_mut_doc_new(NULL);o=d?yyjson_mut_obj(d):NULL;
            if(!o||!yyjson_mut_obj_add_bool(d,o,"ok",false))rc=2;
        }
        if(!rc)yyjson_mut_doc_set_root(d,o);
        char *s=rc?NULL:yyjson_mut_write(d,0,NULL);if(s)puts(s);else rc=2;
        free(s);yyjson_mut_doc_free(d);yyjson_doc_free(in);if(rc)break;
    }
    free(line);return rc;
}
