#include "videoroll/dubbing_virtual_outer.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse(const char *line,vr_dvo_input *in){
    yyjson_doc *d=yyjson_read(line,strlen(line),0);if(!d)return false;
    yyjson_val *root=yyjson_doc_get_root(d);
    bool ok=yyjson_is_arr(root)&&yyjson_arr_size(root)==7U;
    uint64_t v[7]={0};
    for(size_t i=0;ok&&i<7U;++i){
        yyjson_val *x=yyjson_arr_get(root,i);ok=yyjson_is_uint(x);if(ok)v[i]=yyjson_get_uint(x);
    }
    ok=ok&&v[0]<=1023U&&v[1]<=VR_DVO_TRUE&&v[2]<=VR_DVO_NONBOOL&&
        v[3]<=VR_DVO_LOCK_INVALID&&v[4]<=VR_DVO_START_NEW;
    if(ok)*in=(vr_dvo_input){
        .enabled=(v[0]&1U)!=0,.restart=(v[0]&2U)!=0,.model_marker=(v[0]&4U)!=0,
        .original_object=(v[0]&8U)!=0,.ready=(v[0]&16U)!=0,.active_ok=(v[0]&32U)!=0,
        .stop_ok=(v[0]&64U)!=0,.persist_ok=(v[0]&128U)!=0,.compensate_ok=(v[0]&256U)!=0,
        .status_ok=(v[0]&512U)!=0,.requested=(vr_dvo_marker)v[1],.prior=(vr_dvo_marker)v[2],
        .lock=(vr_dvo_lock)v[3],.start=(vr_dvo_start)v[4],.python_count=v[5],.rust_count=v[6]};
    yyjson_doc_free(d);return ok;
}
static bool emit(const vr_dvo_result *r){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return false;
    yyjson_mut_val *root=yyjson_mut_obj(d),*body=yyjson_mut_obj(d);
    bool ok=root&&body;
    if(ok){
        yyjson_mut_doc_set_root(d,root);
        ok=yyjson_mut_obj_add_uint(d,root,"attempts",r->attempts)&&
           yyjson_mut_obj_add_uint(d,root,"status",r->status)&&yyjson_mut_obj_add_val(d,root,"body",body)&&
           (r->has_requested?yyjson_mut_obj_add_bool(d,root,"requested_resident",r->requested):yyjson_mut_obj_add_null(d,root,"requested_resident"))&&
           (r->has_active?yyjson_mut_obj_add_uint(d,root,"active_count",r->active_count):yyjson_mut_obj_add_null(d,root,"active_count"));
    }
    if(ok&&r->persisted){
        yyjson_mut_val *patch=yyjson_mut_obj(d);
        ok=patch&&yyjson_mut_obj_add_val(d,root,"persisted_marker",patch)&&
           yyjson_mut_obj_add_bool(d,patch,"enabled",r->persisted_enabled)&&
           yyjson_mut_obj_add_bool(d,patch,"resident",r->persisted_resident)&&
           (!r->preserved_marker||yyjson_mut_obj_add_str(d,patch,"fixture_preserved","fixture-marker"));
    }else if(ok)ok=yyjson_mut_obj_add_null(d,root,"persisted_marker");
    if(ok&&r->status==200U)ok=yyjson_mut_obj_add_str(d,body,"fixture_status","fixture-returned");
    else if(ok)ok=yyjson_mut_obj_add_str(d,body,"detail",r->detail);
    char *s=ok?yyjson_mut_write(d,0,NULL):NULL;
    ok=s&&puts(s)>=0;free(s);yyjson_mut_doc_free(d);return ok;
}
int main(void){
    char line[256];
    while(fgets(line,sizeof(line),stdin)){
        if(!strchr(line,'\n')&&!feof(stdin))return 2;
        vr_dvo_input in;vr_dvo_result r;
        if(!parse(line,&in)||!vr_dubbing_virtual_outer(&in,&r)){
            if(puts("HOLD")<0)return 2;
        }else if(!emit(&r))return 2;
    }
    return ferror(stdin)?2:0;
}
