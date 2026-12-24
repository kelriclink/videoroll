#define _POSIX_C_SOURCE 200809L
#include "videoroll/realtime_contract.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static bool add_state(yyjson_mut_doc *d,yyjson_mut_val *root,const char *key,const vr_realtime_topics *topics){
    yyjson_mut_val *a=yyjson_mut_obj_add_arr(d,root,key);if(!a)return false;
    for(size_t i=0;i<topics->count;++i)if(!yyjson_mut_arr_add_str(d,a,topics->values[i]))return false;
    return true;
}
typedef struct {size_t count,fail_at;char *messages[3];const char *id,*at;} login_fixture;
static bool login_emit(void *ctx,const char *row,size_t n){
    login_fixture *f=ctx;
    if(f->count==f->fail_at||f->count>=3U)return false;
    if(!vr_realtime_snapshot("publishing",row,n,f->id,f->at,&f->messages[f->count]))return false;
    ++f->count;return true;
}
int main(void){
    vr_realtime_state state={0};vr_realtime_login_cache login={0};
    static const char id[]="00000000-0000-4000-8000-000000000001",at[]="2026-12-23T06:00:00Z";
    char *line=NULL;size_t cap=0;ssize_t len;int rc=0;
    while((len=getline(&line,&cap,stdin))>=0){
        if(len>131072){rc=2;break;}
        yyjson_doc *in=yyjson_read(line,(size_t)len,0);yyjson_val *root=in?yyjson_doc_get_root(in):NULL;
        const char *cmd=yyjson_get_str(yyjson_obj_get(root,"command"));
        yyjson_val *raw=yyjson_obj_get(root,"raw"),*origin=yyjson_obj_get(root,"origin"),*host=yyjson_obj_get(root,"host");
        const char *text=yyjson_get_str(raw);size_t n=yyjson_get_len(raw);char *message=NULL;unsigned close_code=0;bool clear_login=false,ok=true;
        login_fixture poll={.fail_at=SIZE_MAX,.id=id,.at=at};
        bool login_ok=true;
        if(!cmd)ok=false;
        else if(!strcmp(cmd,"client"))ok=vr_realtime_client(&state,text,n,&message,&close_code,&clear_login);
        else if(!strcmp(cmd,"notify"))ok=vr_realtime_notification(&state,text,n,id,at,&message);
        else if(!strcmp(cmd,"gap"))vr_realtime_gap(&state);
        else if(!strcmp(cmd,"flush"))ok=vr_realtime_flush(&state,&message);
        else if(!strcmp(cmd,"reset")){state=(vr_realtime_state){0};vr_realtime_login_clear(&login);ok=vr_realtime_ready(id,&message);}
        else if(!strcmp(cmd,"login_poll")){
            yyjson_val *failure=yyjson_obj_get(root,"fail_at");
            if(yyjson_is_uint(failure)&&yyjson_get_uint(failure)<=3U)poll.fail_at=(size_t)yyjson_get_uint(failure);
            login_ok=vr_realtime_login_poll(&login,&state,text,n,login_emit,&poll);
        }
        else if(!strcmp(cmd,"heartbeat"))ok=vr_realtime_heartbeat(&message);
        else if(!strcmp(cmd,"snapshot")){
            const char *topic=yyjson_get_str(yyjson_obj_get(root,"topic"));
            char *data=yyjson_val_write(yyjson_obj_get(root,"data"),0,NULL);
            ok=data&&vr_realtime_snapshot(topic,data,strlen(data),id,at,&message);free(data);
        }else if(strcmp(cmd,"origin"))ok=false;
        if(clear_login)vr_realtime_login_clear(&login);
        yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;
        yyjson_doc *m=message?yyjson_read(message,strlen(message),0):NULL;
        if(ok&&o){
            yyjson_mut_doc_set_root(d,o);
            yyjson_mut_val *val=m?yyjson_val_mut_copy(d,yyjson_doc_get_root(m)):yyjson_mut_null(d);
            ok=val&&yyjson_mut_obj_add_val(d,o,"message",val)&&
               yyjson_mut_obj_add_uint(d,o,"close",close_code)&&yyjson_mut_obj_add_bool(d,o,"clear_login",clear_login)&&
               add_state(d,o,"topics",&state.subscribed)&&add_state(d,o,"dirty",&state.dirty);
            if(ok&&!strcmp(cmd,"login_poll")){
                yyjson_mut_val *events=yyjson_mut_obj_add_arr(d,o,"login_events");
                ok=events&&yyjson_mut_obj_add_bool(d,o,"login_ok",login_ok);
                for(size_t i=0;ok&&i<poll.count;++i){
                    yyjson_doc *event=yyjson_read(poll.messages[i],strlen(poll.messages[i]),0);
                    yyjson_mut_val *copy=event?yyjson_val_mut_copy(d,yyjson_doc_get_root(event)):NULL;
                    ok=copy&&yyjson_mut_arr_append(events,copy);
                    yyjson_doc_free(event);
                }
            }
            if(ok&&!strcmp(cmd,"origin"))ok=yyjson_mut_obj_add_bool(d,o,"allowed",vr_realtime_origin_allowed(
                yyjson_get_str(origin),yyjson_get_len(origin),yyjson_get_str(host),yyjson_get_len(host)));
        }
        char *out=ok?yyjson_mut_write(d,0,NULL):NULL;
        if(out)puts(out);else rc=2;
        for(size_t i=0;i<poll.count;++i)free(poll.messages[i]);
        free(out);free(message);yyjson_doc_free(m);yyjson_mut_doc_free(d);yyjson_doc_free(in);
        if(rc)break;
    }
    vr_realtime_login_clear(&login);free(line);return rc;
}
