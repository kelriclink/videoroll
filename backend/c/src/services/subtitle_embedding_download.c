#include "videoroll/subtitle_embedding_download.h"
#include "videoroll/subtitle_embedding_models.h"
#include "yyjson.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define BODY_CAP 32768U
#define FIELD_CAP 8192U
typedef enum {DL_DESTINATION,DL_MANIFEST,DL_STREAM,DL_STREAM_FAILED,DL_TERMINAL,DL_REJECTED} dl_phase;
struct vr_embedding_download_plan {
    vr_snapshot_request_result tuple;
    char *root;
    bool prior_exists;
    dl_phase phase;
    vr_embedding_manifest_plan *manifest;
    vr_embedding_download_error terminal;
};
static bool enabled(const vr_embedding_download_gate *gate){
#if defined(VR_EMBEDDING_DOWNLOAD_REVIEWED_FIXTURE_ONLY) && VR_EMBEDDING_DOWNLOAD_REVIEWED_FIXTURE_ONLY == 1
    return gate&&gate->raw_target_validated&&gate->auth_validated&&gate->isolated_synthetic_events;
#else
    (void)gate;return false;
#endif
}
static bool error(vr_embedding_download_error *e,unsigned status,const char *detail){
    if(e){e->status=status;(void)snprintf(e->detail,sizeof(e->detail),"%s",detail);}
    return false;
}
static bool fail(vr_embedding_download_plan *p,vr_embedding_download_error *e,unsigned status,const char *detail){
    if(p&&p->phase!=DL_STREAM_FAILED&&p->phase!=DL_REJECTED&&p->phase!=DL_TERMINAL){
        (void)error(&p->terminal,status,detail);
        p->phase=p->phase==DL_STREAM?DL_STREAM_FAILED:DL_REJECTED;
    }
    if(p&&p->terminal.status)return error(e,p->terminal.status,p->terminal.detail);
    return error(e,status,detail);
}
static bool hold(vr_embedding_download_plan *p,vr_embedding_download_error *e){return fail(p,e,503U,"embedding download outside qualified source envelope");}
static bool internal(vr_embedding_download_plan *p,vr_embedding_download_error *e){return fail(p,e,500U,"internal server error");}
static bool upstream(vr_embedding_download_plan *p,vr_embedding_download_error *e){return fail(p,e,502U,"upstream temporarily unavailable");}
static bool active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static bool depth(const char *s,size_t n){
    unsigned d=0;bool quote=false,esc=false;
    for(size_t i=0;i<n;i++){
        char c=s[i];
        if(quote){if(esc)esc=false;else if(c=='\\')esc=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++d>127U)return false;}
        else if(c=='}'||c==']'){if(d)--d;}
    }
    return true;
}
static bool key(yyjson_val *v,const char *name){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(name)&&!memcmp(yyjson_get_str(v),name,strlen(name));
}
static bool text(yyjson_val *v,vr_snapshot_text *out,bool optional){
    *out=(vr_snapshot_text){0};
    if(!v||(optional&&yyjson_is_null(v)))return true;
    if(!yyjson_is_str(v)||yyjson_get_len(v)>FIELD_CAP)return false;
    *out=(vr_snapshot_text){yyjson_get_str(v),yyjson_get_len(v)};return true;
}
struct vr_embedding_download_request {
    yyjson_doc *doc;
    vr_snapshot_text model,name,dir,revision;
    bool force;
};
void vr_embedding_download_request_free(vr_embedding_download_request *req){
    if(req){yyjson_doc_free(req->doc);free(req);}
}
bool vr_embedding_download_parse_request(const char *raw,size_t len,const atomic_bool *cancel,
    vr_embedding_download_request **out,vr_embedding_download_error *e){
    if(!out||*out)return internal(NULL,e);
    if(!active(cancel))return hold(NULL,e);
    if(!raw||len>BODY_CAP||!depth(raw,len))return hold(NULL,e);
    yyjson_doc *doc=yyjson_read(raw,len,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return error(e,400U,"invalid embedding download JSON");
    yyjson_val *root=yyjson_doc_get_root(doc),*v[5]={0};
    static const char *const keys[]={"model","name","model_dir","revision","force"};
    vr_embedding_download_request *p=NULL;bool result=false;
    if(yyjson_is_obj(root)){
        size_t i,n;yyjson_val *k,*value;
        yyjson_obj_foreach(root,i,n,k,value){
            for(size_t j=0;j<5U;j++)if(key(k,keys[j])){
                if(v[j]){(void)hold(NULL,e);goto done;}
                v[j]=value;break;
            }
        }
    }else if(yyjson_is_arr(root)){
        size_t n=yyjson_arr_size(root);
        if(n<4U||n>5U){(void)hold(NULL,e);goto done;}
        for(size_t i=0;i<n;i++)v[i]=yyjson_arr_get(root,i);
    }else{(void)hold(NULL,e);goto done;}
    vr_snapshot_text model,name,dir,rev;
    if(!text(v[0],&model,false)||!text(v[1],&name,true)||!text(v[2],&dir,true)||
       !text(v[3],&rev,true)||(v[4]&&!yyjson_is_bool(v[4]))){(void)hold(NULL,e);goto done;}
    p=calloc(1,sizeof(*p));if(!p){(void)internal(NULL,e);goto done;}
    p->doc=doc;doc=NULL;p->model=model;p->name=name;p->dir=dir;p->revision=rev;
    p->force=v[4]&&yyjson_get_bool(v[4]);*out=p;result=true;
    if(e)*e=(vr_embedding_download_error){0};
done:yyjson_doc_free(doc);return result;
}
bool vr_embedding_download_materialize_request(const vr_embedding_download_request *req,
    const vr_embedding_download_config *cfg,const atomic_bool *cancel,vr_snapshot_request_result *tuple,
    char **selected_root,vr_embedding_download_error *e){
    if(!req||!tuple||!selected_root||*selected_root)return internal(NULL,e);
    *tuple=(vr_snapshot_request_result){0};
    if(!active(cancel))return hold(NULL,e);
    /* Genuine embedding wrapper first loads effective translate settings
     * and selects root, even if snapshot writes are disabled. No DB reads. */
    if(!cfg||!cfg->config_ok)return internal(NULL,e);
    if(cfg->effective_root.len>FIELD_CAP||(!cfg->effective_root.data&&cfg->effective_root.len))return hold(NULL,e);
    char *path=NULL;
    int selection=vr_subtitle_embedding_root_select(cfg->effective_root.data,cfg->effective_root.len,req->dir.data,req->dir.len,&path);
    if(selection!=200){free(path);return internal(NULL,e);}
    const char *flag=cfg->writes_enabled?"true":"false";
    vr_snapshot_request_input in={.typed=true,.embedding_wrapper=true,.prior_wrapper_qualified=true,
        .gate={flag,strlen(flag)},.model=req->model,.name=req->name,.revision=req->revision,.force=req->force};
    vr_snapshot_request_result materialized=vr_snapshot_request_tuple(&in);
    if(!materialized.ready){
        free(path);
        if(materialized.status)return error(e,materialized.status,materialized.detail);
        return hold(NULL,e);
    }
    if(!active(cancel)){free(path);return hold(NULL,e);}
    *tuple=materialized;*selected_root=path;
    if(e)*e=(vr_embedding_download_error){0};
    return true;
}
bool vr_embedding_download_materialize(const vr_embedding_download_config *cfg,
    const char *raw,size_t len,const atomic_bool *cancel,vr_snapshot_request_result *tuple,
    char **selected_root,vr_embedding_download_error *e){
    if(!tuple||!selected_root||*selected_root)return internal(NULL,e);
    *tuple=(vr_snapshot_request_result){0};
    vr_embedding_download_request *req=NULL;
    if(!vr_embedding_download_parse_request(raw,len,cancel,&req,e))return false;
    bool ok=vr_embedding_download_materialize_request(req,cfg,cancel,tuple,selected_root,e);
    vr_embedding_download_request_free(req);return ok;
}
bool vr_embedding_download_begin(const vr_embedding_download_gate *gate,const vr_embedding_download_config *cfg,
    const char *raw,size_t len,const atomic_bool *cancel,vr_embedding_download_plan **out,vr_embedding_download_error *e){
    if(!out||*out)return internal(NULL,e);
    if(!enabled(gate))return error(e,501U,"C embedding download is not migrated yet");
    vr_snapshot_request_result tuple={0};char *root=NULL;
    if(!vr_embedding_download_materialize(cfg,raw,len,cancel,&tuple,&root,e))return false;
    vr_embedding_download_plan *p=calloc(1,sizeof(*p));
    if(!p){free(root);return internal(NULL,e);}
    p->tuple=tuple;p->root=root;p->phase=DL_DESTINATION;*out=p;return true;
}
bool vr_embedding_download_view_plan(const vr_embedding_download_plan *p,vr_embedding_download_view *view){
    if(!view)return false;
    memset(view,0,sizeof(*view));
    if(!p||p->phase!=DL_DESTINATION)return false;
    *view=(vr_embedding_download_view){&p->tuple,p->root};return true;
}
bool vr_embedding_download_destination(vr_embedding_download_plan *p,bool root_ok,bool probe_ok,bool prior_exists,
    vr_embedding_download_error *e){
    if(!p||p->phase!=DL_DESTINATION)return hold(p,e);
    if(!p->root||!root_ok||!probe_ok)return internal(p,e);
    if(prior_exists&&!p->tuple.force)return upstream(p,e);
    p->prior_exists=prior_exists;p->phase=DL_MANIFEST;return true;
}
static bool manifest_error(vr_embedding_download_plan *p,const char *s,vr_embedding_download_error *e){
    if(!s)return true;
    if(!strcmp(s,"manifest_invalid")||!strcmp(s,"upstream_failed"))return upstream(p,e);
    if(!strcmp(s,"manifest_too_many"))return fail(p,e,413U,"payload too large: Hugging Face model has too many files");
    if(!strcmp(s,"path_invalid"))return fail(p,e,400U,"invalid input: invalid Hugging Face repository or file path");
    if(!strcmp(s,"snapshot_limit"))return fail(p,e,413U,"payload too large: model snapshot exceeds 512 GiB");
    if(!strcmp(s,"size_overflow"))return fail(p,e,413U,"payload too large: model snapshot size overflow");
    if(!strcmp(s,"virtual_collision")||!strcmp(s,"file_io")||!strcmp(s,"internal"))return internal(p,e);
    return hold(p,e);
}
bool vr_embedding_download_manifest(vr_embedding_download_plan *p,bool upstream_ok,const char *raw,size_t len,
    bool stage_ok,const atomic_bool *cancel,vr_embedding_download_error *e){
    if(!p||p->phase!=DL_MANIFEST)return hold(p,e);
    if(!upstream_ok)return upstream(p,e);
    const char *bad=vr_embedding_manifest_begin(raw,len,cancel,&p->manifest);
    if(bad)return manifest_error(p,bad,e);
    if(!stage_ok)return internal(p,e);
    p->phase=DL_STREAM;return true;
}
bool vr_embedding_download_done(const vr_embedding_download_plan *p){
    return p&&p->phase==DL_STREAM&&vr_embedding_manifest_done(p->manifest);
}
bool vr_embedding_download_next(vr_embedding_download_plan *p,vr_embedding_manifest_file *file,vr_embedding_download_error *e){
    if(!p||p->phase!=DL_STREAM)return hold(p,e);
    return manifest_error(p,vr_embedding_manifest_next(p->manifest,file),e);
}
bool vr_embedding_download_response(vr_embedding_download_plan *p,size_t index,bool upstream_ok,bool create_ok,vr_embedding_download_error *e){
    if(!p||p->phase!=DL_STREAM)return hold(p,e);
    return manifest_error(p,vr_embedding_manifest_response(p->manifest,index,upstream_ok,create_ok),e);
}
bool vr_embedding_download_chunk(vr_embedding_download_plan *p,size_t index,uint64_t bytes,vr_embedding_download_error *e){
    if(!p||p->phase!=DL_STREAM)return hold(p,e);
    return manifest_error(p,vr_embedding_manifest_chunk(p->manifest,index,bytes),e);
}
bool vr_embedding_download_stream_failure(vr_embedding_download_plan *p,size_t index,bool upstream_error,vr_embedding_download_error *e){
    if(!p||p->phase!=DL_STREAM)return hold(p,e);
    return manifest_error(p,vr_embedding_manifest_stream_failure(p->manifest,index,upstream_error),e);
}
bool vr_embedding_download_sync(vr_embedding_download_plan *p,size_t index,bool sync_ok,vr_embedding_download_error *e){
    if(!p||p->phase!=DL_STREAM)return hold(p,e);
    return manifest_error(p,vr_embedding_manifest_sync(p->manifest,index,sync_ok),e);
}
bool vr_embedding_download_finalize(vr_embedding_download_plan *p,const vr_model_finalize_virtual_input *flags,
    vr_model_finalize_virtual_result *state,uint64_t *size,char **ledger,vr_embedding_download_error *e){
    if(state)*state=(vr_model_finalize_virtual_result){0};
    if(size)*size=0;
    if(!p||!flags||!state||!size||!ledger||*ledger||
       (p->phase!=DL_STREAM&&p->phase!=DL_STREAM_FAILED))return hold(p,e);
    uint64_t actual=0;char *data=NULL;
    if(p->phase==DL_STREAM){
        if(!vr_embedding_manifest_done(p->manifest))return hold(p,e);
        const char *bad=vr_embedding_manifest_take(p->manifest,&actual,&data);
        if(bad)(void)manifest_error(p,bad,e);
    }
    /* Derive prior and stream outcome; caller cannot forge earlier success. */
    bool stream_ok=p->phase==DL_STREAM;
    vr_model_finalize_virtual_input in=*flags;in.prior_exists=p->prior_exists;in.prior_stream_ok=stream_ok;
    *state=vr_model_finalize_virtual(&in);
    p->phase=DL_TERMINAL;
    if(!stream_ok){free(data);return error(e,p->terminal.status,p->terminal.detail);}
    if(!state->ready){free(data);(void)error(&p->terminal,state->status,state->detail);return error(e,state->status,state->detail);}
    *size=actual;*ledger=data;if(e)*e=(vr_embedding_download_error){0};return true;
}
void vr_embedding_download_cancel(vr_embedding_download_plan *p){if(p)(void)hold(p,NULL);}
void vr_embedding_download_free(vr_embedding_download_plan *p){
    if(!p)return;
    vr_embedding_manifest_free(p->manifest);free(p->root);free(p);
}
