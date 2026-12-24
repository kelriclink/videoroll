#include "videoroll/upload_terminal_fixture.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse(const char *line,vr_ut_input *input){
    yyjson_doc *d=yyjson_read(line,strlen(line),0);
    if(!d)return false;
    yyjson_val *r=yyjson_doc_get_root(d);
    bool ok=yyjson_is_arr(r)&&yyjson_arr_size(r)==4U;
    uint64_t v[3]={0};
    for(size_t i=0;ok&&i<3U;++i){
        yyjson_val *x=yyjson_arr_get(r,i);
        ok=yyjson_is_uint(x);if(ok)v[i]=yyjson_get_uint(x);
    }
    yyjson_val *cleanup=ok?yyjson_arr_get(r,3):NULL;
    ok=ok&&v[0]<=VR_UT_MAX_WIRE&&v[1]<=VR_UT_JOIN_ERROR&&yyjson_is_bool(cleanup);
    if(ok)*input=(vr_ut_input){(vr_ut_wire_case)v[0],(vr_ut_extract_case)v[1],v[2],yyjson_get_bool(cleanup)};
    yyjson_doc_free(d);return ok;
}

static bool emit(const vr_ut_result *r){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    if(!d)return false;
    yyjson_mut_val *root=yyjson_mut_obj(d),*w=yyjson_mut_obj(d),*body=yyjson_mut_obj(d);
    bool ok=root&&w&&body;
    if(ok){
        yyjson_mut_doc_set_root(d,root);
        ok=yyjson_mut_obj_add_val(d,root,"wire",w)&&
           yyjson_mut_obj_add_uint(d,root,"terminal_attempts",r->terminal_attempts)&&
           yyjson_mut_obj_add_uint(d,root,"status",r->status)&&
           yyjson_mut_obj_add_val(d,root,"body",body)&&
           yyjson_mut_obj_add_bool(d,w,"ready",r->wire.ready)&&
           yyjson_mut_obj_add_uint(d,w,"status",r->wire.status)&&
           yyjson_mut_obj_add_str(d,w,"detail",r->wire.detail)&&
           yyjson_mut_obj_add_str(d,w,"name",r->wire.name)&&
           yyjson_mut_obj_add_uint(d,w,"completed_bytes",r->wire.completed_bytes)&&
           yyjson_mut_obj_add_uint(d,w,"completed_writes",r->wire.completed_writes)&&
           yyjson_mut_obj_add_uint(d,w,"attempts",r->wire.attempts);
    }
    if(ok&&r->status==200U){
        ok=yyjson_mut_obj_add_str(d,body,"name",r->wire.name)&&
           yyjson_mut_obj_add_str(d,body,"path",r->path_marker)&&
           yyjson_mut_obj_add_uint(d,body,"size_bytes",r->size_marker);
    }else if(ok)ok=yyjson_mut_obj_add_str(d,body,"detail",r->detail);
    char *s=ok?yyjson_mut_write(d,0,NULL):NULL;
    ok=s&&puts(s)>=0;free(s);yyjson_mut_doc_free(d);return ok;
}

int main(void){
    char line[256];
    while(fgets(line,sizeof(line),stdin)){
        if(!strchr(line,'\n')&&!feof(stdin))return 2;
        vr_ut_input input;vr_ut_result result;
        if(!parse(line,&input)||!vr_upload_terminal_fixture(&input,&result)){
            if(puts("HOLD")<0)return 2;
        }else if(!emit(&result))return 2;
    }
    return ferror(stdin)?2:0;
}
