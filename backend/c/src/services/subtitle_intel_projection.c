#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_intel_projection.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define TEXT_CAP 4096U
#define VALUE_CAP 65536U
#define VALUE_NODE_CAP 8192U
#define BODY_CAP (1024U*1024U)

static bool rust_space(UChar32 cp){
    return (cp>=0x09&&cp<=0x0d)||cp==0x20||cp==0x85||cp==0xa0||cp==0x1680||
        (cp>=0x2000&&cp<=0x200a)||cp==0x2028||cp==0x2029||cp==0x202f||cp==0x205f||cp==0x3000;
}
static bool text_range(const char *s,bool trim,size_t *start,size_t *len){
    *start=0;*len=0;if(!s)return true;
    size_t n=strnlen(s,TEXT_CAP+1U);if(n>TEXT_CAP)return false;
    int32_t i=0,first=-1,last=0;
    while(i<(int32_t)n){int32_t a=i;UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0)return false;
        if(!rust_space(cp)){if(first<0)first=a;last=i;}}
    if(!trim){*len=n;return true;}
    if(first>=0){*start=(size_t)first;*len=(size_t)(last-first);}return true;
}
static bool budget(const yyjson_val *v,size_t depth,size_t *nodes,size_t *bytes){
    if(!v||++*nodes>VALUE_NODE_CAP||depth>127U)return false;
    if(yyjson_is_str(v)){size_t n=yyjson_get_len(v);if(n>VALUE_CAP-*bytes)return false;*bytes+=n;return true;}
    if(yyjson_is_num(v))return !yyjson_is_real(v)||isfinite(yyjson_get_real(v));
    if(yyjson_is_null(v)||yyjson_is_bool(v))return true;
    if(yyjson_is_arr(v)){yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val *x;
        while((x=yyjson_arr_iter_next(&it)))if(!budget(x,depth+1U,nodes,bytes))return false;
        return true;}
    if(yyjson_is_obj(v)){yyjson_obj_iter it=yyjson_obj_iter_with(v);yyjson_val *k;
        while((k=yyjson_obj_iter_next(&it)))if(!budget(k,depth+1U,nodes,bytes)||
            !budget(yyjson_obj_iter_get_val(k),depth+1U,nodes,bytes))return false;
        return true;}
    return false;
}
static bool add_text(yyjson_mut_doc *d,yyjson_mut_val *o,const char *k,const char *s,bool trim){
    size_t a,n;if(!text_range(s,trim,&a,&n))return false;
    return s?yyjson_mut_obj_add_strncpy(d,o,k,s+a,n):yyjson_mut_obj_add_null(d,o,k);
}
static bool has_gpu(const yyjson_val *devices){
    if(!yyjson_is_arr(devices))return false;
    yyjson_arr_iter it=yyjson_arr_iter_with(devices);yyjson_val *v;
    while((v=yyjson_arr_iter_next(&it)))if(yyjson_is_str(v)&&yyjson_get_len(v)>=3U&&
        !memcmp(yyjson_get_str(v),"GPU",3U))return true;
    return false;
}
bool vr_subtitle_intel_project(const vr_intel_projection_input *in,char **body){
    if(!body)return false;
    *body=NULL;if(!in||!in->render||!*in->render)return false;
    bool found=in->node_exists&&in->sys_exists,intel=false;size_t a,n;
    if(!text_range(in->render,false,&a,&n))return false;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return false;
    yyjson_mut_val *o=yyjson_mut_obj(d);if(!o){yyjson_mut_doc_free(d);return false;}
    yyjson_mut_doc_set_root(d,o);
    const char *error="native Rust does not load the Python OpenVINO runtime";
    const char *detail="";char missing[TEXT_CAP+64U];
    const yyjson_val *devices=NULL;yyjson_mut_val *projected=NULL;
    bool ok=true;
    if(found){
        ok=text_range(in->vendor,true,&a,&n);
        if(!ok)goto done;
        intel=in->vendor&&n==6U&&in->vendor[a]=='0'&&(in->vendor[a+1U]=='x'||in->vendor[a+1U]=='X')&&
            !memcmp(in->vendor+a+2U,"8086",4U);
        detail=intel?"检测到 Intel DRM 渲染设备":"渲染设备不是 Intel PCI 设备";
        switch(in->outcome){
        case VR_INTEL_UNCONFIGURED:error="local inference runtime not configured";break;
        case VR_INTEL_INVOKE_ERROR:error="OpenVINO runtime device query failed";break;
        case VR_INTEL_INVOKE_SUCCESS:{
            size_t nodes=0,bytes=0;
            if(in->result&&!budget(in->result,0U,&nodes,&bytes)){ok=false;goto done;}
            devices=yyjson_obj_get(in->result,"devices");error=NULL;
            break;}
        default:ok=false;goto done;
        }
    }else{
        static const char prefix[]="未找到渲染设备：";
        memcpy(missing,prefix,sizeof(prefix)-1U);
        memcpy(missing+sizeof(prefix)-1U,in->render,n+1U);detail=missing;
    }
    if(!found||in->outcome!=VR_INTEL_INVOKE_SUCCESS)projected=yyjson_mut_arr(d);
    else projected=devices?yyjson_val_mut_copy(d,devices):yyjson_mut_null(d);
    ok=projected&&yyjson_mut_obj_add_bool(d,o,"checked",true)&&
        yyjson_mut_obj_add_bool(d,o,"available",intel)&&add_text(d,o,"render_device",in->render,false)&&
        yyjson_mut_obj_add_null(d,o,"model_name")&&
        add_text(d,o,"driver",found?in->driver:NULL,false)&&
        add_text(d,o,"pci_slot",found?in->pci_slot:NULL,false)&&
        add_text(d,o,"pci_id",found?in->pci_id:NULL,true)&&
        yyjson_mut_obj_add_strcpy(d,o,"detail",detail)&&
        yyjson_mut_obj_add_val(d,o,"openvino_devices",projected)&&
        yyjson_mut_obj_add_bool(d,o,"openvino_gpu_available",has_gpu(devices))&&
        add_text(d,o,"openvino_error",error,false);
    if(ok){size_t size=0;*body=yyjson_mut_write(d,0,&size);ok=*body&&size<=BODY_CAP;}
done:
    yyjson_mut_doc_free(d);if(!ok){free(*body);*body=NULL;}return ok;
}
