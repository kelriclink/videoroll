#define _POSIX_C_SOURCE 200809L
#include "videoroll/embedding_snapshot_wrapper.h"
static bool embedding_snapshot_authority(void){return false;}
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT) && VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT == 1 && defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) && VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING == 1
#include <time.h>
#include <yyjson.h>
static bool live(int64_t deadline,const atomic_bool *cancel){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return false;
    int64_t now=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    return now>=0&&now<deadline&&(!cancel||!atomic_load(cancel));
}
static bool writes_enabled(void){
    const char *v=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    return v&&(!strcmp(v,"true")||!strcmp(v,"1"));
}
static bool receipt(const vr_whisper_snapshot_plan *plan,uint64_t size,char **out){
    const char *root=vr_snapshot_plan_embedding_root(plan);
    const vr_snapshot_request_result *tuple=vr_whisper_snapshot_tuple(plan);
    if(!root||!tuple)return false;
    size_t a=strlen(root),b=strlen(tuple->name);
    if(a>8192U||!b||b>96U)return false;
    char *path=malloc(a+b+2U);if(!path)return false;
    memcpy(path,root,a);path[a]='/';memcpy(path+a+1U,tuple->name,b+1U);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=d?yyjson_mut_obj(d):NULL;
    bool ok=obj&&yyjson_mut_obj_add_strcpy(d,obj,"name",tuple->name)&&
        yyjson_mut_obj_add_strcpy(d,obj,"path",path)&&yyjson_mut_obj_add_uint(d,obj,"size_bytes",size);
    if(ok){yyjson_mut_doc_set_root(d,obj);*out=yyjson_mut_write(d,0,NULL);ok=*out!=NULL;}
    yyjson_mut_doc_free(d);free(path);return ok;
}
#endif
static bool fail(vr_embedding_snapshot_result *r,unsigned code,const char *s){
    r->request_error.status=code;(void)snprintf(r->request_error.detail,sizeof(r->request_error.detail),"%s",s);return false;
}
bool vr_embedding_snapshot_execute(const char *body,size_t len,bool authenticated,bool canonical,
    bool owner,bool writer_lock,const vr_embedding_snapshot_config_ops *config,
    const vr_snapshot_staging_ops *ops,int64_t deadline,const atomic_bool *cancel,vr_embedding_snapshot_result *r){
    if(!r||r->staging.retained_tx||r->staging.ownership_uncertain||r->staging.promoted||r->response)return false;
    *r=(vr_embedding_snapshot_result){0};
    if(!embedding_snapshot_authority())return fail(r,501U,"embedding snapshot not qualified");
#if !defined(VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT) || VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT != 1 || !defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) || VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING != 1
    (void)body;(void)len;(void)authenticated;(void)canonical;(void)owner;(void)writer_lock;
    (void)config;(void)ops;(void)deadline;(void)cancel;
    return fail(r,501U,"embedding snapshot not qualified");
#else
    if(!authenticated)return fail(r,401U,"Unauthorized");
    if(!canonical)return fail(r,404U,"Not Found");
    if(!owner||!writer_lock||!config||!config->load_config||!ops||!live(deadline,cancel))
        return fail(r,503U,"embedding snapshot not qualified");
    vr_embedding_download_request *req=NULL;
    if(!vr_embedding_download_parse_request(body,len,cancel,&req,&r->request_error))return false;
    char *root=NULL,*approved=NULL;size_t root_len=0;
    vr_whisper_snapshot_plan *plan=NULL;bool ok=false;
    /* Rust typed extractor then config lookup, even when writes disabled. */
    bool loaded=live(deadline,cancel)&&config->load_config(config->context,deadline,cancel,&root,&root_len,&approved);
    vr_embedding_download_config cfg={.config_ok=loaded,.writes_enabled=writes_enabled(),
        .effective_root={root,root_len}};
    if(!vr_embedding_snapshot_prepare(req,&cfg,approved,cancel,&plan,&r->request_error))goto done;
    if(!live(deadline,cancel)){(void)fail(r,503U,"embedding snapshot canceled");goto done;}
    if(!vr_whisper_snapshot_stage_execute(plan,owner,writer_lock,ops,deadline,cancel,&r->staging))goto done;
    /* The staging operator verified exact promoted inode, inspected actual
     * size and released ownership. Never synthesize receipt on uncertainty. */
    if(!receipt(plan,r->staging.size,&r->response)){
        (void)fail(r,500U,"internal server error");goto done;
    }
    ok=true;
done:
    free(root);free(approved);vr_whisper_snapshot_free(plan);vr_embedding_download_request_free(req);
    return ok;
#endif
}
