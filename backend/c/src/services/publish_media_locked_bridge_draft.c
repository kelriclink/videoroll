#include "videoroll/publish_media_locked_bridge_draft.h"
#include <string.h>
static int held(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",s);return 501;}
static bool role(vr_publish_media_role value,vr_publish_media_kind *kind){
    switch(value){case VR_PUBLISH_MEDIA_FINAL:*kind=VR_MEDIA_FINAL;return true;
    case VR_PUBLISH_MEDIA_COVER:*kind=VR_MEDIA_COVER;return true;
    case VR_PUBLISH_MEDIA_DUB:*kind=VR_MEDIA_DUB;return true;
    case VR_PUBLISH_MEDIA_RAW:*kind=VR_MEDIA_RAW;return true;
    case VR_PUBLISH_MEDIA_METADATA:*kind=VR_MEDIA_METADATA;return true;}return false;
}
static int stage(void *context,const char *task,vr_publish_media_role r,const char *key,const char *sha,uint64_t bytes,
    const atomic_bool *cancel,vr_error *e){
    vr_publish_media_scope *s=context;vr_publish_media_kind k;
    if(!role(r,&k)||!s||!task||!key)return held(e,"publication media stage not qualified");
    /* Verify task ownership BEFORE any open, including a mistakenly
     * supplied scope for another task (scope itself remains opaque). */
    int rc=vr_publish_media_scope_task_draft(s,task,cancel,e);if(rc!=200)return rc;
    rc=vr_publish_media_asset_draft(s,k,key,cancel,e);if(rc!=200)return rc;
    return vr_publish_media_require_draft(s,task,NULL,k,key,sha,bytes,cancel,e);
}
static int locked(void *context,vr_db_transaction *tx,const vr_mixed_prepared_publish *mixed,
    const vr_social_prepared_publish *social,const vr_publish_auto_parent *parent,const atomic_bool *cancel,vr_error *e){
    vr_publish_media_scope *s=context;
    if(!s||!tx||(!mixed)==(!social)||(parent&&!mixed))return held(e,"publication locked media proof not qualified");
    const char *task=mixed?mixed->task_id:social->task_id,*root=mixed?mixed->storage_root:social->storage_root;
    const char *video=mixed?mixed->video_key:social->video_key,*cover=mixed?mixed->cover_key:social->cover_key;
    if(!task||!root||!video||(parent&&(!parent->task_id||strcmp(task,parent->task_id))))return held(e,"publication locked task/media proof not qualified");
    int rc=vr_publish_media_require_draft(s,task,root,VR_MEDIA_FINAL,video,NULL,0,cancel,e);
    if(rc!=200)return rc;
    if(cover){rc=vr_publish_media_require_draft(s,task,root,VR_MEDIA_COVER,cover,NULL,0,cancel,e);if(rc!=200)return rc;}
    if(mixed){
        if(!mixed->target_count||mixed->target_count>4)return held(e,"publication target proof not qualified");
        for(size_t i=0;i<mixed->target_count;i++)if(mixed->targets[i].bilibili){
            const vr_bili_prepared_publish *b=mixed->targets[i].bilibili;
            if(!b->task_id||strcmp(task,b->task_id)||!b->storage_root||strcmp(root,b->storage_root)||
               !b->part_count||b->part_count>2)return held(e,"publication part scope not qualified");
            for(size_t j=0;j<b->part_count;j++){
                rc=vr_publish_media_require_draft(s,task,root,j?VR_MEDIA_DUB:VR_MEDIA_FINAL,b->parts[j].key,NULL,0,cancel,e);
                if(rc!=200)return rc;
            }
            if(b->cover_key){rc=vr_publish_media_require_draft(s,task,root,VR_MEDIA_COVER,b->cover_key,NULL,0,cancel,e);if(rc!=200)return rc;}
        }
    }
    return vr_publish_media_recheck_tx_draft(s,tx,cancel,e);
}
int vr_publish_media_bind_locked_draft(vr_publish_all_proof_adapters *ops,vr_publish_media_scope *scope,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return held(e,"publication locked media adapter not qualified");
#endif
    if(!ops||!scope||ops->media_context||ops->media_stage||ops->media_locked||ops->media_probe)
        return held(e,"publication locked media adapter output not empty");
    int rc=vr_publish_media_scope_task_draft(scope,NULL,NULL,e);if(rc!=200)return rc;
    ops->media_context=scope;ops->media_probe=vr_publish_media_probe_adapter_draft;ops->media_stage=stage;ops->media_locked=locked;return 200;
}

int vr_publish_media_locked_verify_draft(const vr_publish_all_proof_adapters *ops,const char *task,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return held(e,"publication locked media adapter not qualified");
#endif
    if(!ops||!task||ops->media_probe!=vr_publish_media_probe_adapter_draft||ops->media_stage!=stage||ops->media_locked!=locked)
        return held(e,"publication locked media adapter origin not qualified");
    return vr_publish_media_scope_task_draft(ops->media_context,task,cancel,e);
}
