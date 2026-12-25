#include "videoroll/bilibili_direct_enqueue.h"
#include "videoroll/bilibili_direct_prepare.h"
#include "videoroll/publish_prepared_admission.h"
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define PLAN_MAX (2U*1024U*1024U)
static int fail(vr_error *e,int status,const char *s){
    vr_error_set(e,status==500?VR_ERROR_INTERNAL:VR_ERROR_UNAVAILABLE,"%s",s);return status;
}
static bool active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static const char *string(yyjson_val *v){
    if(!yyjson_is_str(v))return NULL;
    const char *s=yyjson_get_str(v);return s&&strlen(s)==yyjson_get_len(v)?s:NULL;
}
static bool field_is(yyjson_val *o,const char *key,const char *expected){
    const char *v=string(yyjson_obj_get(o,key));return v&&!strcmp(v,expected);
}
static bool digest(const char *s){
    if(!s||strlen(s)!=64)return false;
    for(size_t i=0;i<64;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
/* Candidate is locally constructed through B108; nonetheless recheck its
 * projection at the B89 typed boundary. No media bytes or request-supplied
 * proof is accepted here. B89 owns all task/asset/physical/lease checks. */
static bool prepare_projection(const vr_bili_direct_candidate *c,const vr_config *cfg,
    yyjson_doc *doc,vr_bili_prepared_publish *out,char **parts_json){
    *parts_json=NULL;memset(out,0,sizeof(*out));
    if(c->has_account!=c->has_fingerprint||(c->has_fingerprint&&!digest(c->cookie_fingerprint))||
       (!c->has_fingerprint&&c->cookie_fingerprint[0])||!cfg->storage_root||!*cfg->storage_root)return false;
    yyjson_val *root=yyjson_doc_get_root(doc),*video=yyjson_obj_get(root,"video"),
        *parts=yyjson_obj_get(root,"parts"),*original=yyjson_obj_get(root,"video_parts"),
        *cv=yyjson_obj_get(root,"cover_key");
    if(!yyjson_is_obj(root)||!yyjson_is_obj(video)||!field_is(video,"type","storage")||
       !yyjson_is_arr(parts)||!yyjson_is_arr(original)||!cv)return false;
    size_t count=yyjson_arr_size(parts);
    if((count!=1U&&count!=2U)||yyjson_arr_size(original)!=(count==1U?0U:2U))return false;
    out->task_id=c->task_id;out->account_id=c->has_account?c->account_id:NULL;
    out->storage_root=cfg->storage_root;out->archive_meta_json=c->archive_meta_json;
    out->cookie_fingerprint=c->has_fingerprint?c->cookie_fingerprint:NULL;
    out->video_key=string(yyjson_obj_get(video,"key"));
    out->typeid_mode=string(yyjson_obj_get(root,"typeid_mode"));
    if(!out->video_key||!out->typeid_mode)return false;
    if(!yyjson_is_null(cv)&&!(out->cover_key=string(cv)))return false;
    out->part_count=count;
    for(size_t i=0;i<count;i++){
        yyjson_val *part=yyjson_arr_get(parts,i);
        if(!yyjson_is_obj(part)||!field_is(part,"kind",i?"video_dubbed":"video_final"))return false;
        out->parts[i].key=string(yyjson_obj_get(part,"key"));out->parts[i].title=string(yyjson_obj_get(part,"title"));
        if(!out->parts[i].key||!out->parts[i].title)return false;
        if(count==2U){
            yyjson_val *op=yyjson_arr_get(original,i),*ref=yyjson_obj_get(op,"video");
            if(!yyjson_is_obj(op)||!yyjson_is_obj(ref)||!field_is(ref,"type","storage")||
               !field_is(ref,"key",out->parts[i].key)||!field_is(op,"title",out->parts[i].title))return false;
        }
    }
    if(strcmp(out->parts[0].key,out->video_key)||
       (count==1U&&*out->parts[0].title)||
       (count==2U&&(!*out->parts[0].title||!*out->parts[1].title||!strcmp(out->parts[0].key,out->parts[1].key))))return false;
    size_t n=0;*parts_json=yyjson_val_write(original,0,&n);
    if(!*parts_json||n>PLAN_MAX){free(*parts_json);*parts_json=NULL;return false;}
    out->video_parts_json=*parts_json;return true;
}
int vr_bili_direct_enqueue(vr_db_pool *db,const vr_config *cfg,
    const char *body,size_t length,const atomic_bool *cancel,
    vr_review_transport transport,void *transport_context,char **response,bool *plain_error,vr_error *e){
    if(!response||!plain_error)return fail(e,500,"internal server error");
    *response=NULL;*plain_error=false;
#if !defined(VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE) || VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE != 1 || !defined(VR_ENABLE_QUALIFIED_BILIBILI_PREPARE) || VR_ENABLE_QUALIFIED_BILIBILI_PREPARE != 1
    return fail(e,501,"Bilibili direct admission bridge is not enabled");
#endif
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT) || VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT != 1
    if(transport)return fail(e,501,"AI publication review transport is not enabled");
#endif
    if(!db||!cfg)return fail(e,500,"internal server error");
    vr_bili_direct_candidate c={0};vr_bili_prepared_publish prepared={0};
    yyjson_doc *plan=NULL;char *parts_json=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *set=NULL;
    int status=vr_bili_direct_prepare_candidate(db,cfg,body,length,cancel,&c,plain_error,e);
    if(status!=200)goto done;
    if(!c.media_plan_json||strlen(c.media_plan_json)>PLAN_MAX||
       !(plan=yyjson_read(c.media_plan_json,strlen(c.media_plan_json),0))||
       !prepare_projection(&c,cfg,plan,&prepared,&parts_json)){
        status=fail(e,501,"Bilibili prepared candidate projection is not qualified");goto done;
    }
    /* Same exact typed ArchiveMeta snapshot used for review and B89 intent.
     * Force=false; no skip flag, no fake stored approval or externally
     * supplied review result. No transaction spans model/credential work. */
    status=vr_publish_review_ensure_approved(db,cfg->storage_root,c.task_id,
         c.archive_meta_json,cancel,transport,transport_context,e);
    if(status!=200)goto done;
    if(!active(cancel)){status=fail(e,503,"Bilibili preparation canceled");goto done;}
    status=500;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&set,e))goto done;
    vr_db_result_free(set);set=NULL;
    /* Independent direct route does NOT create an implicit task-action
     * batch, add platform to its receipt, or permit automatic parent bypass.
     * Explicit batch ownership and original prior receipt checks are B89. */
    status=vr_bili_publish_prepared_tx(tx,&prepared,c.has_batch?c.batch_id:NULL,
        false,NULL,cancel,response,e);
    if(status!=200)goto done;
    if(!active(cancel)){status=fail(e,503,"Bilibili admission canceled");goto done;}
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;status=500;goto done;}tx=NULL;
    status=200;
done:
    vr_db_result_free(set);if(tx)vr_db_transaction_rollback(tx);
    if(status!=200){free(*response);*response=NULL;}
    free(parts_json);yyjson_doc_free(plan);vr_bili_direct_candidate_clear(&c);
    if(status==500)fail(e,500,"internal server error");
    return status;
}
