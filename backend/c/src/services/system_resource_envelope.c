#define _GNU_SOURCE
#include "videoroll/system_resource_envelope.h"
#include "videoroll/system_resource_readiness.h"
#include "yyjson.h"
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TEXT_CAP 4096U
#define ENVELOPE_CAP (8U*1024U*1024U)
typedef struct {yyjson_mut_doc *doc;bool ok;} build;
static yyjson_mut_val *obj(build *b){yyjson_mut_val *v=yyjson_mut_obj(b->doc);if(!v)b->ok=false;return v;}
static yyjson_mut_val *arr(build *b){yyjson_mut_val *v=yyjson_mut_arr(b->doc);if(!v)b->ok=false;return v;}
static yyjson_mut_val *nullv(build *b){yyjson_mut_val *v=yyjson_mut_null(b->doc);if(!v)b->ok=false;return v;}
static yyjson_mut_val *boolv(build *b,bool x){yyjson_mut_val *v=yyjson_mut_bool(b->doc,x);if(!v)b->ok=false;return v;}
static yyjson_mut_val *realv(build *b,double x){yyjson_mut_val *v=yyjson_mut_real(b->doc,x);if(!v)b->ok=false;return v;}
static yyjson_mut_val *strv(build *b,const char *s){
    if(!s)return nullv(b);
    size_t n=strnlen(s,TEXT_CAP+1U);if(n>TEXT_CAP){b->ok=false;return NULL;}
    yyjson_mut_val *v=yyjson_mut_strncpy(b->doc,s,n);if(!v)b->ok=false;return v;
}
static void add(build *b,yyjson_mut_val *o,const char *name,yyjson_mut_val *v){
    if(!o||!v||!yyjson_mut_obj_add_val(b->doc,o,name,v))b->ok=false;
}
static yyjson_mut_val *fragment(build *b,const char *raw){
    if(!raw){b->ok=false;return NULL;}
    size_t n=strnlen(raw,ENVELOPE_CAP+1U);
    yyjson_doc *d=n<=ENVELOPE_CAP?yyjson_read(raw,n,0):NULL;
    if(!d){b->ok=false;return NULL;}
    yyjson_mut_val *v=yyjson_val_mut_copy(b->doc,yyjson_doc_get_root(d));yyjson_doc_free(d);
    if(!v)b->ok=false;
    return v;
}
static bool device_valid(const char *s){
    static const char prefix[]="/dev/dri/renderD";
    size_t n=strnlen(s,TEXT_CAP+1U);
    if(n>TEXT_CAP||n<=sizeof(prefix)-1U||memcmp(s,prefix,sizeof(prefix)-1U))return false;
    for(size_t i=sizeof(prefix)-1U;i<n;++i)if(s[i]<'0'||s[i]>'9')return false;
    return true;
}
/* Original gpu_sample metadata and public detail projection; availability
 * and already-trimmed values are only supplied by synthetic fixture. */
static yyjson_mut_val *intel(build *b,const vr_resource_envelope_input *in){
    if(!in->device_key)return nullv(b);
    bool valid=device_valid(in->device_key),exists=valid&&in->intel_exists;
    bool available=exists&&in->intel_vendor&&!strcmp(in->intel_vendor,"0x8086");
    const char *detail=!valid?"渲染设备路径无效":!exists?"未找到渲染设备":!available?"不是可识别的 Intel GPU":"已检测到 Intel 硬件；PMU 不可用或采样超时";
    yyjson_mut_val *o=obj(b),*eng=arr(b);bool supported=false;double max=0.;
    char *model=NULL,*pci_id=NULL;
    if(available){
        if(in->intel_pci){
            if(strnlen(in->intel_pci,TEXT_CAP+1U)>TEXT_CAP)b->ok=false;
            else {
                const char *pci=in->intel_pci;while(!strncmp(pci,"0x",2U))pci+=2U;
                if(asprintf(&model,"Intel GPU (%s)",in->intel_pci)<0||asprintf(&pci_id,"8086:%s",pci)<0)b->ok=false;
            }
        }
        if(in->pmu_json){
            yyjson_doc *d=yyjson_read(in->pmu_json,strlen(in->pmu_json),0);
            if(!d)b->ok=false;
            else{
                yyjson_val *v=yyjson_doc_get_root(d);
                if(yyjson_is_arr(v)&&yyjson_arr_size(v)){
                    supported=true;detail="已检测到 Intel 硬件；PMU 实际引擎采样";
                    yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val *row;
                    while((row=yyjson_arr_iter_next(&it))!=NULL){double p=yyjson_get_num(yyjson_obj_get(row,"percent"));if(p>max)max=p;}
                    eng=yyjson_val_mut_copy(b->doc,v);if(!eng)b->ok=false;
                }
                yyjson_doc_free(d);
            }
        }
    }
    add(b,o,"enabled",boolv(b,true));add(b,o,"checked",boolv(b,true));add(b,o,"available",boolv(b,available));
    add(b,o,"render_device",strv(b,in->device_key));add(b,o,"model_name",strv(b,model));
    add(b,o,"driver",strv(b,available?in->intel_driver:NULL));add(b,o,"pci_slot",strv(b,available?in->intel_slot:NULL));
    add(b,o,"pci_id",strv(b,pci_id));add(b,o,"usage_supported",boolv(b,supported));
    add(b,o,"usage_percent",supported?realv(b,max):nullv(b));add(b,o,"engines",eng);add(b,o,"detail",strv(b,detail));
    free(model);free(pci_id);return o;
}
static bool finish(build *b,yyjson_mut_val *root,char **body){
    if(b->ok&&root){size_t n=0;yyjson_mut_doc_set_root(b->doc,root);*body=yyjson_mut_write(b->doc,0,&n);if(n>ENVELOPE_CAP){free(*body);*body=NULL;}}
    yyjson_mut_doc_free(b->doc);return *body!=NULL;
}
/* NVIDIA public DTO validator for borrowed cached fragments. No hidden
 * keys, arbitrary process role or nonfinite/negative metric can be copied.
 * Strings already come from bounded synthetic producer. */
static bool unsigned_value(yyjson_val *v,uint64_t max){
    if(yyjson_is_uint(v))return yyjson_get_uint(v)<=max;
    return yyjson_is_sint(v)&&yyjson_get_sint(v)>=0&&(uint64_t)yyjson_get_sint(v)<=max;
}
static bool same_string(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
static bool allowed_role(yyjson_val *v){
    return same_string(v,"CUDA ASR")||same_string(v,"Demucs")||
        same_string(v,"TTS / 常驻进程")||same_string(v,"GPU 计算进程");
}
static bool public_nvidia(yyjson_val *root){
    if(yyjson_is_null(root))return true;
    if(!yyjson_is_obj(root)||yyjson_obj_size(root)!=3U)return false;
    yyjson_val *stamp=yyjson_obj_get(root,"sampled_at"),
        *devices=yyjson_obj_get(root,"devices"),*processes=yyjson_obj_get(root,"processes");
    if(!yyjson_is_str(stamp)||yyjson_get_len(stamp)>TEXT_CAP||!yyjson_is_arr(devices)||
        !yyjson_is_arr(processes)||yyjson_arr_size(processes)>64U)return false;
    yyjson_val *row;size_t i,n;
    static const char *const metric[]={"total_mib","used_mib","free_mib","percent","temperature_c","power_w"};
    yyjson_arr_foreach(devices,i,n,row){
        if(!yyjson_is_obj(row)||yyjson_obj_size(row)!=8U||
           !unsigned_value(yyjson_obj_get(row,"index"),UINT32_MAX)||!yyjson_is_str(yyjson_obj_get(row,"name")))return false;
        for(size_t j=0;j<sizeof(metric)/sizeof(metric[0]);++j){
            yyjson_val *v=yyjson_obj_get(row,metric[j]);
            if(!yyjson_is_null(v)&&(!yyjson_is_num(v)||!isfinite(yyjson_get_num(v))||yyjson_get_num(v)<0.0))return false;
        }
    }
    yyjson_arr_foreach(processes,i,n,row){
        if(!yyjson_is_obj(row)||yyjson_obj_size(row)!=3U||
            !unsigned_value(yyjson_obj_get(row,"pid"),UINT32_MAX)||
            !unsigned_value(yyjson_obj_get(row,"used_mib"),UINT64_MAX)||
            !allowed_role(yyjson_obj_get(row,"role")))return false;
    }
    return true;
}
static yyjson_mut_val *cached_nvidia(build *b,const char *raw){
    if(!raw){b->ok=false;return NULL;}
    size_t n=strnlen(raw,ENVELOPE_CAP+1U);
    yyjson_doc *d=n<=ENVELOPE_CAP?yyjson_read(raw,n,0):NULL;
    if(!d){b->ok=false;return NULL;}
    yyjson_val *v=yyjson_doc_get_root(d);
    yyjson_mut_val *out=public_nvidia(v)?yyjson_val_mut_copy(b->doc,v):NULL;
    yyjson_doc_free(d);
    if(!out)b->ok=false;
    return out;
}
bool vr_resource_nvidia_envelope_project(const vr_resource_envelope_input *in,char **body){
    if(!body)return false;
    *body=NULL;if(!in||!in->nvidia_at)return false;
    char *nv=NULL;
    if(!vr_resource_nvidia_project(in->gpu,in->gpu_len,in->procs,in->procs_len,in->roles,in->role_count,&nv))return false;
    build b={yyjson_mut_doc_new(NULL),true};
    if(!b.doc){free(nv);return false;}
    yyjson_mut_val *root=fragment(&b,nv);free(nv);
    if(yyjson_mut_is_obj(root))add(&b,root,"sampled_at",strv(&b,in->nvidia_at));
    else if(!yyjson_mut_is_null(root))b.ok=false;
    return finish(&b,root,body);
}
bool vr_resource_envelope_project_cached_nvidia(const vr_resource_envelope_input *in,const char *nv,char **body){
    if(!body)return false;
    *body=NULL;if(!in||!in->local||!in->sampled_at||!nv)return false;
    char *local=NULL,*cuda=NULL;
    bool okay=vr_resource_local_json(in->local,&local)&&
        vr_resource_cuda_project(in->readiness,in->readiness_len,in->now,&cuda);
    if(!okay){free(local);free(cuda);return false;}
    build b={yyjson_mut_doc_new(NULL),true};
    if(!b.doc){free(local);free(cuda);return false;}
    yyjson_mut_val *root=fragment(&b,local),*nvidia=cached_nvidia(&b,nv),*readiness=fragment(&b,cuda);
    if(!yyjson_mut_is_obj(root))b.ok=false;
    add(&b,root,"sampled_at",strv(&b,in->sampled_at));add(&b,root,"intel_gpu",intel(&b,in));
    add(&b,root,"nvidia_gpu",nvidia);add(&b,root,"cuda_readiness",readiness);
    free(local);free(cuda);return finish(&b,root,body);
}
bool vr_resource_envelope_project(const vr_resource_envelope_input *in,char **body){
    if(!body)return false;
    *body=NULL;if(!in||!in->local||!in->sampled_at||!in->nvidia_at)return false;
    char *nv=NULL;
    if(!vr_resource_nvidia_envelope_project(in,&nv))return false;
    bool okay=vr_resource_envelope_project_cached_nvidia(in,nv,body);
    free(nv);return okay;
}
bool vr_resource_envelope_event(const char *sample,const char *event_id,char **body){
    if(!body)return false;
    *body=NULL;if(!sample||!event_id)return false;
    build b={yyjson_mut_doc_new(NULL),true};if(!b.doc)return false;
    yyjson_mut_val *root=obj(&b),*topics=arr(&b),*data=fragment(&b,sample);
    if(!yyjson_mut_is_obj(data))b.ok=false;
    yyjson_mut_val *v=yyjson_mut_uint(b.doc,1U),*topic=strv(&b,"resources");
    if(!topics||!topic||!yyjson_mut_arr_append(topics,topic))b.ok=false;
    add(&b,root,"v",v);add(&b,root,"type",strv(&b,"event"));add(&b,root,"event_id",strv(&b,event_id));
    add(&b,root,"topics",topics);add(&b,root,"name",strv(&b,"system.resources.sample"));add(&b,root,"data",data);
    return finish(&b,root,body);
}
