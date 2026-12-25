#define _POSIX_C_SOURCE 200809L
#include "videoroll/local_embedding_execution.h"
#include "videoroll/local_native_binding.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/crypto.h"
#include <stdint.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <yyjson.h>

#define REQUEST_MAX (256U*1024U)
#define RESPONSE_MAX (12U*1024U*1024U)
#define TEXT_MAX (128U*1024U)
#define PATH_CAP 4096U
typedef enum {OV_CPU,OV_GPU,OV_GPU0,OV_GPU1} ov_device;
typedef enum {OV_OBSERVED,OV_UNAVAILABLE,OV_INVALID,OV_HELD} ov_result;
typedef vr_native_embedding_owner ov_owner;
typedef struct {
    char trusted_root[PATH_CAP+1U],requested_dir[PATH_CAP+1U],model_path[PATH_CAP+1U];
    ov_owner *owner;
} ov_model;
typedef struct {
    /* Trusted root comes only from deployment configuration
     * SUBTITLE_RAG_EMBEDDING_MODEL_DIR, not caller requested_dir. Default
     * /models/embeddings selects that root. Resolve pinned same-mount model
     * directory under it (no symlink/escape or arbitrary model code),
     * canonical identity/revision. Hold exclusive cooperating model-use
     * lease shared with upload/download/delete and existing runtime users. */
    ov_result (*pin_model)(const char *requested_dir,bool use_default_root,
        const char name[97],ov_device,int64_t deadline,const atomic_bool *,ov_model *);
    bool (*still_owned)(const ov_model *);
    /* Owned fixed OpenVINO native --serve executable, trusted runtime/lib/
     * cache/device and GPU lock path, offline allowlisted env, both global
     * exchange permits (even CPU embedding), bounded BE32 exchange under
     * shared deadline. No arbitrary argv/command/callback from request.
     * Transfer only exact reply frame from pinned child identity; output
     * data belongs to controller, length is actual allocated byte count.
     * Future session/pool implementation must prove identity, no conflict,
     * cancellation, teardown/reap or safe idle ownership and no secret
     * logging, not reuse the devices-only probe adapter. */
    ov_result (*exchange)(const ov_model *,const unsigned char *frame,size_t bytes,
        size_t max_reply,int64_t deadline,const atomic_bool *,unsigned char **reply,size_t *reply_bytes);
    /* Consume exact owner/lease once; confirm known stopped/reaped or
     * independently fenced retained session. Uncertainty remains held. */
    bool (*release)(ov_model *,bool retain_uncertain);
} ov_operator;
/* B161 connects actual B151 child transport; no private authority exists.
 * Preserve B121's independent default-off and complete typed validation. */
static bool local_authority(void){return vr_local_native_binding_ready();}
static ov_result bound_pin(const char *dir,bool use_default,const char name[97],ov_device device,
    int64_t deadline,const atomic_bool *cancel,ov_model *out){
    vr_native_embedding_pin pin={0};
    vr_native_binding_outcome s=vr_local_native_embedding_pin(dir,use_default,name,(vr_native_binding_device)device,deadline,cancel,&pin);
    memcpy(out->trusted_root,pin.trusted_root,sizeof(out->trusted_root));
    memcpy(out->requested_dir,pin.requested_dir,sizeof(out->requested_dir));
    memcpy(out->model_path,pin.model_path,sizeof(out->model_path));out->owner=pin.owner;
    return s==VR_NATIVE_BINDING_DONE?OV_OBSERVED:s==VR_NATIVE_BINDING_NO_EFFECT?OV_UNAVAILABLE:OV_HELD;
}
static bool bound_owned(const ov_model *m){return m&&vr_local_native_embedding_owned(m->owner);}
static ov_result bound_exchange(const ov_model *m,const unsigned char *frame,size_t bytes,size_t cap,
    int64_t deadline,const atomic_bool *cancel,unsigned char **reply,size_t *reply_bytes){
    vr_native_binding_outcome r=vr_local_native_embedding_exchange(m->owner,frame,bytes,cap,deadline,cancel,reply,reply_bytes);
    return r==VR_NATIVE_BINDING_DONE?OV_OBSERVED:r==VR_NATIVE_BINDING_NO_EFFECT?OV_UNAVAILABLE:OV_HELD;
}
static bool bound_release(ov_model *m,bool retain){return vr_local_native_embedding_release(&m->owner,retain);}
static const ov_operator *qualified_operator(void){
    static const ov_operator ops={bound_pin,bound_owned,bound_exchange,bound_release};
    return vr_local_native_binding_ready()?&ops:NULL;
}
static vr_embed_exec_outcome fail(vr_error *e,vr_error_code code,const char *detail,vr_embed_exec_outcome result){
    vr_error_set(e,code,"%s",detail);return result;
}
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool active(int64_t deadline,const atomic_bool *cancel){
    int64_t n=now_ms();return n>=0&&n<deadline&&(!cancel||!atomic_load(cancel));
}
static bool device_type(const char *s,ov_device *out){
    if(!s)return false;
    if(!strcasecmp(s,"openvino")||!strcasecmp(s,"openvino:cpu"))*out=OV_CPU;
    else if(!strcasecmp(s,"openvino:gpu"))*out=OV_GPU;
    else if(!strcasecmp(s,"openvino:gpu.0"))*out=OV_GPU0;
    else if(!strcasecmp(s,"openvino:gpu.1"))*out=OV_GPU1;
    else return false;
    return true;
}
static bool name_byte(unsigned char c){
    return(c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='.'||c=='_'||c=='-';
}
/* Rust replaces both separators by "--", maps each nonalphanumeric/non
 * ._- scalar to '-', takes96. ASCII subset exact; Unicode alphanumeric
 * classification/normalization and exotic path spellings conservatively held. */
static bool local_name(const char *model,char name[97],bool *held){
    *held=false;size_t n=model?strnlen(model,PATH_CAP+1U):0U,at=0;
    if(!n||n>PATH_CAP){*held=n>PATH_CAP;return false;}
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)model[i];
        if(c>=128U||c<32U||c==127U){*held=true;return false;}
        if(at>=96U)continue;
        if(c=='/'||c=='\\'){
            name[at++]='-';if(at<96U)name[at++]='-';
        }else name[at++]=name_byte(c)?(char)c:'-';
    }
    name[at]=0;
    return at&&strcmp(name,".")&&strcmp(name,"..");
}
static bool canonical_absolute(const char *path,size_t *length){
    size_t n=strnlen(path,PATH_CAP+1U);
    if(n<2U||n>PATH_CAP||path[0]!='/'||path[n-1U]=='/')return false;
    size_t start=1U;
    for(size_t i=1U;i<=n;++i){
        if(i<n&&path[i]!='/'){
            unsigned char c=(unsigned char)path[i];
            if(c<32U||c>=127U||c=='\\')return false;
            continue;
        }
        size_t k=i-start;
        if(!k||(k==1U&&path[start]=='.')||(k==2U&&path[start]=='.'&&path[start+1U]=='.'))return false;
        start=i+1U;
    }
    *length=n;return true;
}
static bool qualified_path(const ov_model *m,const char *name,bool use_default){
    size_t root,dir,path;
    if(!m->owner||!canonical_absolute(m->trusted_root,&root)||!canonical_absolute(m->requested_dir,&dir)||
       !canonical_absolute(m->model_path,&path))return false;
    if(dir<root||memcmp(m->trusted_root,m->requested_dir,root)||
       (dir>root&&m->requested_dir[root]!='/')||(use_default&&dir!=root))return false;
    size_t n=strlen(name);
    return path==dir+1U+n&&!memcmp(m->model_path,m->requested_dir,dir)&&m->model_path[dir]=='/'&&
       !memcmp(m->model_path+dir+1U,name,n);
}
static bool make_frame(const ov_model *m,const char *device,const char *text,size_t length,
        unsigned char **out,size_t *bytes){
    *out=NULL;*bytes=0;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;
    char *raw=NULL;size_t n=0;
    if(o&&yyjson_mut_obj_add_strcpy(d,o,"kind","embedding")&&
       yyjson_mut_obj_add_strcpy(d,o,"model_path",m->model_path)&&yyjson_mut_obj_add_strcpy(d,o,"device",device)&&
       yyjson_mut_obj_add_val(d,o,"text",yyjson_mut_strncpy(d,text,length))){
        yyjson_mut_doc_set_root(d,o);raw=yyjson_mut_write(d,0,&n);
    }
    yyjson_mut_doc_free(d);
    bool ok=raw&&n&&n<=REQUEST_MAX;
    if(ok){
        unsigned char *p=malloc(n+4U);
        if(p){uint32_t a=(uint32_t)n;for(unsigned i=0;i<4U;i++)p[i]=(unsigned char)(a>>(24U-8U*i));
            memcpy(p+4U,raw,n);*out=p;*bytes=n+4U;}else ok=false;
    }
    if(raw){vr_crypto_clear(raw,n);free(raw);}return ok;
}
static vr_embed_exec_outcome parse_frame(const unsigned char *reply,size_t bytes,size_t dims,
        vr_embedding_vector *out,vr_error *e){
    if(!reply||bytes<5U||bytes>RESPONSE_MAX+4U)return fail(e,VR_ERROR_UNAVAILABLE,"local inference output frame invalid",VR_EMBED_EXEC_FAILED);
    uint32_t n=((uint32_t)reply[0]<<24U)|((uint32_t)reply[1]<<16U)|((uint32_t)reply[2]<<8U)|(uint32_t)reply[3];
    if(!n||n>RESPONSE_MAX||bytes!=(size_t)n+4U)return fail(e,VR_ERROR_UNAVAILABLE,"local inference output frame invalid",VR_EMBED_EXEC_FAILED);
    vr_json_document *d=NULL;char *raw=NULL;size_t length=0;bool ok=false;vr_embed_exec_outcome result=VR_EMBED_EXEC_FAILED;
    if(!vr_json_parse((const char *)reply+4U,n,RESPONSE_MAX,&d,e)){
        if(e->code==VR_ERROR_OUT_OF_MEMORY)result=VR_EMBED_EXEC_HELD;
        else fail(e,VR_ERROR_UNAVAILABLE,"local inference output schema invalid",result);
        goto done;
    }
    vr_json_value root=vr_json_root_value(d),flag=vr_json_object_get_last_value(d,root,"ok");
    if(!vr_json_value_is_bool(d,flag,&ok)||!ok){
        fail(e,VR_ERROR_UNAVAILABLE,"local model inference failed (check runtime, model and device)",result);goto done;
    }
    vr_json_value value=vr_json_object_get_last_value(d,root,"result");
    if(!value){fail(e,VR_ERROR_UNAVAILABLE,"local inference response missing result",result);goto done;}
    /* Underlying vector parser already qualifies ≤1MiB local result
     * f32/dimension/nonzero. Hold larger result and numeric lexical edge
     * rather than changing original 12MiB envelope semantics. */
    if(!vr_json_value_write(d,value,VR_EMBEDDING_RESPONSE_MAX_BYTES,&raw,&length,e)){
        result=VR_EMBED_EXEC_HELD;goto done;
    }
    if(!vr_subtitle_embedding_response(VR_EMBEDDING_LOCAL,dims,raw,length,out,e))goto done;
    result=VR_EMBED_EXEC_OK;
done:
    if(raw){vr_crypto_clear(raw,length);free(raw);}vr_json_document_free(d);
    if(result!=VR_EMBED_EXEC_OK)memset(out,0,sizeof(*out));return result;
}
vr_embed_exec_outcome vr_local_embedding_execute(const char *model_dir,const char *model,
    const char *device,double timeout_seconds,size_t dimensions,const char *text,size_t length,
    const atomic_bool *cancel,vr_embedding_vector *out,vr_error *e){
    if(!out||!e)return VR_EMBED_EXEC_HELD;
    memset(out,0,sizeof(*out));
    /* Independent hard-off gate before paths, process, permits or device.
     * Even a direct call or enabling B92 provider macros cannot authorize. */
    if(!local_authority())return fail(e,VR_ERROR_UNAVAILABLE,"local embedding adapter is not qualified",VR_EMBED_EXEC_HELD);
    const ov_operator *op=qualified_operator();
    if(!op||!op->pin_model||!op->still_owned||!op->exchange||!op->release)
        return fail(e,VR_ERROR_UNAVAILABLE,"local embedding adapter is not qualified",VR_EMBED_EXEC_HELD);
    ov_device type;
    if(!device_type(device,&type))return fail(e,VR_ERROR_INVALID_ARGUMENT,"local embedding requires an OpenVINO device",VR_EMBED_EXEC_FAILED);
    size_t offset,trimmed;
    if(!text||length>TEXT_MAX||!vr_management_trim_unicode_space(text,length,&offset,&trimmed)||!trimmed)
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"local embedding text size invalid",VR_EMBED_EXEC_FAILED);
    if(memchr(text,0,length)||!model_dir||!isfinite(timeout_seconds)||timeout_seconds<1.||timeout_seconds>600.||
       !dimensions||dimensions>VR_EMBEDDING_VECTOR_MAX_DIMENSIONS)
        return fail(e,VR_ERROR_UNAVAILABLE,"local embedding settings outside qualified bounds",VR_EMBED_EXEC_HELD);
    char name[97];bool held=false;
    if(!local_name(model,name,&held))return fail(e,held?VR_ERROR_UNAVAILABLE:VR_ERROR_INVALID_ARGUMENT,
        held?"local embedding model name outside qualified subset":"invalid embedding model name",held?VR_EMBED_EXEC_HELD:VR_EMBED_EXEC_FAILED);
    bool use_default=!strcmp(model_dir,"/models/embeddings");size_t directory_length;
    if(!canonical_absolute(model_dir,&directory_length))return fail(e,VR_ERROR_UNAVAILABLE,"embedding model directory outside qualified subset",VR_EMBED_EXEC_HELD);
    (void)directory_length;
    int64_t now=now_ms();if(now<0)return VR_EMBED_EXEC_HELD;
    int64_t deadline=now+(int64_t)ceil(timeout_seconds*1000.);
    ov_model m={0};unsigned char *request=NULL,*reply=NULL;size_t req_n=0,reply_n=0;bool retain=false;
    vr_embed_exec_outcome result=VR_EMBED_EXEC_HELD;
    if(!active(deadline,cancel))goto done;
    ov_result state=op->pin_model(model_dir,use_default,name,type,deadline,cancel,&m);
    if(state!=OV_OBSERVED){
        retain=state==OV_HELD||m.owner!=NULL;result=retain?VR_EMBED_EXEC_HELD:VR_EMBED_EXEC_FAILED;
        fail(e,state==OV_INVALID?VR_ERROR_INVALID_ARGUMENT:VR_ERROR_UNAVAILABLE,
            state==OV_INVALID?"embedding directory outside trusted root":"local model not downloaded or ownership held",result);goto done;
    }
    if(!qualified_path(&m,name,use_default)||!op->still_owned(&m)||!active(deadline,cancel)){retain=true;goto done;}
    if(!make_frame(&m,device,text,length,&request,&req_n))goto done;
    state=op->exchange(&m,request,req_n,RESPONSE_MAX+4U,deadline,cancel,&reply,&reply_n);
    if(state!=OV_OBSERVED||!active(deadline,cancel)||!op->still_owned(&m)){
        retain=state==OV_HELD||!active(deadline,cancel)||!op->still_owned(&m);
        result=retain?VR_EMBED_EXEC_HELD:VR_EMBED_EXEC_FAILED;
        fail(e,VR_ERROR_UNAVAILABLE,"local model inference unavailable or held",result);goto done;
    }
    result=parse_frame(reply,reply_n,dimensions,out,e);
done:
    if(request){vr_crypto_clear(request,req_n);free(request);}
    if(reply){size_t wipe=reply_n>RESPONSE_MAX+4U?RESPONSE_MAX+4U:reply_n;vr_crypto_clear(reply,wipe);free(reply);}
    if(m.owner&&!op->release(&m,retain))result=VR_EMBED_EXEC_HELD;
    if(!active(deadline,cancel))result=VR_EMBED_EXEC_HELD;
    if(result!=VR_EMBED_EXEC_OK)memset(out,0,sizeof(*out));
    if(result==VR_EMBED_EXEC_HELD)vr_error_set(e,VR_ERROR_UNAVAILABLE,"local embedding execution or owner held");
    return result;
}
