#define _POSIX_C_SOURCE 200809L
#include "videoroll/model_download_route.h"
/* Private raw/auth/owner registration absent. Hard false before accessing
 * request, DB, env or root proof; no public booleans authorize effects. */
static bool route_authority(void){return false;}
#if defined(VR_WITH_UNQUALIFIED_MODEL_DOWNLOAD_ROUTE) && VR_WITH_UNQUALIFIED_MODEL_DOWNLOAD_ROUTE == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR) && VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR == 1
#include "model_download_settings_private.h"
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
static bool receipt(const vr_whisper_snapshot_plan *plan,const char *root,uint64_t size,char **out){
    const vr_snapshot_request_result *t=vr_whisper_snapshot_tuple(plan);
    if(!t||!root)return false;
    size_t a=strnlen(root,8193U),b=strlen(t->name);
    if(!a||a>8192U||!b||b>96U)return false;
    char *path=malloc(a+b+2U);if(!path)return false;
    memcpy(path,root,a);path[a]='/';memcpy(path+a+1U,t->name,b+1U);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *v=d?yyjson_mut_obj(d):NULL;
    bool ok=v&&yyjson_mut_obj_add_strcpy(d,v,"name",t->name)&&
        yyjson_mut_obj_add_strcpy(d,v,"path",path)&&yyjson_mut_obj_add_uint(d,v,"size_bytes",size);
    if(ok){yyjson_mut_doc_set_root(d,v);*out=yyjson_mut_write(d,0,NULL);ok=*out!=NULL;}
    yyjson_mut_doc_free(d);free(path);return ok;
}
static void detail_from(vr_model_download_route_result *r,const char *detail){
    if(r->body||!detail)return;
    r->plain=false;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *v=d?yyjson_mut_obj(d):NULL;
    if(v&&yyjson_mut_obj_add_strcpy(d,v,"detail",detail)){
        yyjson_mut_doc_set_root(d,v);r->body=yyjson_mut_write(d,0,NULL);
    }
    yyjson_mut_doc_free(d);
}
#endif
bool vr_model_download_route_execute(bool embedding,const char *request,size_t len,
    const vr_snapshot_operator_input *owner,int64_t deadline,const atomic_bool *cancel,
    vr_model_download_route_result *r){
    if(!r||r->body||r->staging.retained_tx||r->staging.ownership_uncertain||r->staging.promoted)return false;
    *r=(vr_model_download_route_result){.status=501,.detail="model download route not qualified"};
    if(!route_authority())return false;
#if defined(VR_WITH_UNQUALIFIED_MODEL_DOWNLOAD_ROUTE) && VR_WITH_UNQUALIFIED_MODEL_DOWNLOAD_ROUTE == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR) && VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR == 1
    if(!owner||!owner->authenticated){r->status=401;r->detail="Unauthorized";goto finish;}
    if(!owner->canonical_raw){r->status=404;r->detail="Not Found";goto finish;}
    if(!owner->operator_qualified||!owner->config_generation_qualified||
       owner->embedding_root!=embedding||!owner->root.exclusive_all_writers_and_active_model_users||
       !owner->settings_db||!owner->settings_lane||!md_cfg_live(deadline,cancel)){
        r->status=503;goto finish;
    }
    vr_whisper_snapshot_plan *plan=NULL;vr_embedding_download_request *parsed=NULL;
    char *root_setting=NULL;bool success=false;
    if(embedding){
        vr_embedding_download_error e={0};
        /* Genuine typed extractor precedes config query, including the
         * disabled writable setting branch. No raw catalog returned. */
        if(!vr_embedding_download_parse_request(request,len,cancel,&parsed,&e)){
            r->status=e.status;r->detail="embedding download typed request rejected";
            detail_from(r,e.detail);goto done;
        }
        md_cfg_result cfg=md_cfg_project(owner->settings_db,owner->settings_lane,true,deadline,cancel,&root_setting);
        if(cfg!=MD_CFG_OK){
            r->status=cfg==MD_CFG_IO?500U:503U;r->detail="embedding model settings unavailable";
            if(cfg==MD_CFG_UNCERTAIN)r->staging.ownership_uncertain=true;
            goto done;
        }
        const char *v=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
        vr_embedding_download_config config={.config_ok=true,.writes_enabled=v&&(!strcmp(v,"1")||!strcmp(v,"true")),
            .effective_root={root_setting,strlen(root_setting)}};
        if(!vr_embedding_snapshot_prepare(parsed,&config,owner->approved_root,cancel,&plan,&e)){
            r->status=e.status;r->detail="embedding download request or root held";
            detail_from(r,e.detail);goto done;
        }
    }else{
        if(!vr_whisper_snapshot_begin_typed(request,len,cancel,&plan,&r->status,&r->body,&r->plain)){
            r->detail="Whisper download request rejected";goto done;
        }
    }
    if(!vr_snapshot_operator_execute(plan,owner,deadline,cancel,&r->staging)){
        r->status=r->staging.status;r->detail=r->staging.detail;goto done;
    }
    if(!receipt(plan,owner->approved_root,r->staging.size,&r->body)){
        r->status=500;r->detail="internal server error";goto done; /* installed model never rolled back */
    }
    r->status=200;r->detail=NULL;success=true;
done:
    free(root_setting);vr_embedding_download_request_free(parsed);vr_whisper_snapshot_free(plan);
    if(success)return true;
finish:
    detail_from(r,r->detail);return false;
#else
    (void)embedding;(void)request;(void)len;(void)owner;(void)deadline;(void)cancel;return false;
#endif
}
