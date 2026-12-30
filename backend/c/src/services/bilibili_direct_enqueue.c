#include "videoroll/bilibili_direct_enqueue.h"
#include "bilibili_direct_private.h"
#include "videoroll/publish_prepared_admission.h"
#include <stdlib.h>
#include <string.h>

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
bool vr_bili_direct_project(const vr_bili_direct_candidate *c,const vr_config *cfg,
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
typedef struct {
    vr_publish_media_scope *scope;vr_db_pool *db;const vr_config *cfg;
    const vr_bili_direct_candidate *candidate;const vr_bili_prepared_publish *prepared;
} direct_locked_context;
#if defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) && VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT == 1
static int one_locked(vr_db_transaction *tx,const char *sql,int count,const char *const values[],const char *detail,vr_error *e){
    vr_db_result *r=NULL;int status=500;
    if(vr_db_transaction_query(tx,sql,count,values,&r,e)){
        if(vr_db_result_rows(r)==1U)status=200;
        else{vr_error_set(e,VR_ERROR_CONFLICT,"%s",detail);status=409;}
    }
    vr_db_result_free(r);return status;
}
static int direct_locked(void *opaque,vr_db_transaction *tx,const vr_bili_prepared_publish *x,
    const char *batch,const atomic_bool *cancel,vr_error *e){
    direct_locked_context *c=opaque;
    if(!c||!tx||x!=c->prepared||!active(cancel))return fail(e,501,"Bilibili locked direct proof not qualified");
    const vr_bili_direct_candidate *a=c->candidate;
    if(!a||strcmp(a->task_id,x->task_id)||a->has_batch!=(batch!=NULL)||(batch&&strcmp(a->batch_id,batch))||
       a->has_account!=(x->account_id!=NULL)||(x->account_id&&strcmp(a->account_id,x->account_id)))
        return fail(e,501,"Bilibili locked direct identity not qualified");
    int status=vr_publish_media_direct_scope_bound_draft(c->scope,c->db,c->cfg,x->task_id,tx,cancel,e);if(status!=200)return status;
    /* Policy and credential digests were derived from the exact SELECT
     * row that supplied prepare/credential normalization, not a second
     * pool read or user-supplied digest. Absent settings row cannot be
     * protected with a row lock; hold only a new intent. */
    if(!digest(a->platform_row_digest)||!digest(a->credential_row_digest))
        return fail(e,501,"Bilibili locked settings row absent or not qualified");
    const char *policy=a->platform_row_digest,*cred=a->credential_row_digest;
    status=one_locked(tx,"SELECT key FROM app_settings WHERE key='publish.platforms' AND octet_length(value_json::text)<=2097152"
       " AND encode(sha256(convert_to(value_json::text,'UTF8')),'hex')=$1"
       " AND CASE WHEN jsonb_typeof(value_json->'bilibili')='boolean' THEN (value_json->>'bilibili')::boolean ELSE true END FOR SHARE",
       1,&policy,"Bilibili platform settings changed",e);
    if(status!=200)return status;
    if(a->has_account){
        const char *p[]={a->account_id,cred};
        if(!a->has_fingerprint||!x->cookie_fingerprint||strcmp(a->cookie_fingerprint,x->cookie_fingerprint))
            return fail(e,501,"Bilibili credential fingerprint not qualified");
        status=one_locked(tx,"SELECT id FROM accounts WHERE id=$1::uuid AND platform::text='bilibili' AND is_active"
          " AND octet_length(secrets_encrypted)<=16384 AND encode(sha256(convert_to(jsonb_build_array(secrets_encrypted,rotated_at AT TIME ZONE 'UTC')::text,'UTF8')),'hex')=$2 FOR UPDATE",
          2,p,"Bilibili account or credentials changed",e);
    }else{
        status=one_locked(tx,"SELECT key FROM app_settings WHERE key='bilibili.auth' AND octet_length(value_json::text)<=2097152"
          " AND encode(sha256(convert_to(value_json::text,'UTF8')),'hex')=$1 FOR SHARE",1,&cred,"Bilibili default credential settings changed",e);
    }
    if(status!=200)return status;
    if(!x->part_count||x->part_count>2||!x->video_key||strcmp(x->parts[0].key,x->video_key))return fail(e,501,"Bilibili locked parts not qualified");
    /* This callback is reached after original fast prior receipt and
     * exclusion checks. Original direct only tests regular/nonempty
     * P1/P2/cover, no shared filesystem identity or ffprobe required. */
    for(size_t i=0;i<x->part_count;i++){
        status=vr_publish_media_direct_asset_tx_draft(c->scope,tx,i?VR_MEDIA_DUB:VR_MEDIA_FINAL,x->parts[i].key,cancel,e);
        if(status!=200)return status;
    }
    if(x->cover_key){
        status=vr_publish_media_direct_asset_tx_draft(c->scope,tx,VR_MEDIA_COVER,x->cover_key,cancel,e);if(status!=200)return status;
    }
    return vr_publish_media_recheck_tx_draft(c->scope,tx,cancel,e);
}
#endif
int vr_bili_direct_locked_context_valid_draft(vr_bili_direct_locked_check check,void *opaque,vr_db_transaction *tx,
    const vr_bili_prepared_publish *x,const char *batch,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1
    return fail(e,501,"Bilibili locked direct context not qualified");
#else
    direct_locked_context *c=opaque;
    if(check!=direct_locked||!c||!x||c->prepared!=x||!c->candidate||
       c->candidate->has_batch!=(batch!=NULL)||(batch&&strcmp(batch,c->candidate->batch_id)))
        return fail(e,501,"Bilibili locked direct context not qualified");
    return vr_publish_media_direct_scope_bind_tx_draft(c->scope,c->db,c->cfg,x->task_id,tx,cancel,e);
#endif
}
typedef enum { DIRECT_DRAFT, DIRECT_V1, TASK_ACTION_V1 } direct_mode;

static int direct_enqueue_core(vr_db_pool *db,const vr_config *cfg,vr_publish_media_scope *scope,direct_mode mode,
    const char *body,size_t length,const atomic_bool *cancel,
    vr_review_transport transport,void *transport_context,bool trusted,const vr_review_trusted_authority *authority,char **response,bool *plain_error,bool *commit_uncertain,vr_error *e){
    if(!response||!plain_error)return fail(e,500,"internal server error");
    *response=NULL;*plain_error=false;
    bool v1=mode!=DIRECT_DRAFT;
#if !defined(VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE) || VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE != 1 || !defined(VR_ENABLE_QUALIFIED_BILIBILI_PREPARE) || VR_ENABLE_QUALIFIED_BILIBILI_PREPARE != 1
    if(!v1)return fail(e,501,"Bilibili direct admission bridge is not enabled");
#endif
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT) || VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT != 1
    if(transport)return fail(e,501,"AI publication review transport is not enabled");
#endif
    if(trusted){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1
        return fail(e,501,"Bilibili trusted locked media scope not qualified");
#endif
        if(!scope||!commit_uncertain||!vr_review_trusted_binding_allowed(authority)||transport||transport_context||!cancel)
            return fail(e,501,"publication review trusted authority not qualified");
        if(!active(cancel))return fail(e,503,"Bilibili preparation canceled");
    }else if(authority||transport||transport_context)return fail(e,501,"publication review transport authority not qualified");
    if(!db||!cfg)return fail(e,500,"internal server error");
    vr_bili_direct_candidate c={0};vr_bili_prepared_publish prepared={0};
    yyjson_doc *plan=NULL;char *parts_json=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *set=NULL;
    int status;
    if(v1)status=vr_bili_direct_prepare_v1(db,cfg,body,length,cancel,&c,plain_error,e);
    else if(scope)status=vr_bili_direct_prepare_bound_draft(db,cfg,scope,body,length,cancel,&c,plain_error,e);
    else status=vr_bili_direct_prepare_candidate(db,cfg,body,length,cancel,&c,plain_error,e);
    if(status!=200)goto done;
    if(mode==TASK_ACTION_V1&&c.has_batch){
        *plain_error=true;status=400;goto done;
    }
    if(!c.media_plan_json||strlen(c.media_plan_json)>PLAN_MAX||
       !(plan=yyjson_read(c.media_plan_json,strlen(c.media_plan_json),0))||
       !vr_bili_direct_project(&c,cfg,plan,&prepared,&parts_json)){
        status=fail(e,v1?500:501,"Bilibili prepared candidate projection is not qualified");goto done;
    }
    /* Same exact typed ArchiveMeta snapshot used for review and B89 intent.
     * Force=false; no skip flag, no fake stored approval or externally
     * supplied review result. No transaction spans model/credential work. */
    if(v1)status=vr_publish_review_ensure_approved_v1(db,cfg->storage_root,c.task_id,c.archive_meta_json,cancel,e);
    else if(trusted)status=vr_publish_review_ensure_approved_trusted(db,cfg->storage_root,c.task_id,
         c.archive_meta_json,authority,cancel,e);
    else status=vr_publish_review_ensure_approved(db,cfg->storage_root,c.task_id,
         c.archive_meta_json,cancel,NULL,NULL,e);
    if(status!=200)goto done;
    if(!active(cancel)){status=fail(e,503,"Bilibili preparation canceled");goto done;}
    if(mode==TASK_ACTION_V1){
        /* Shared task wrapper builds the platform-bearing receipt before
         * committing the batch, job, workflow and worker fences together. */
        status=vr_bili_publish_prepared(db,&prepared,cancel,response,e);goto done;
    }
    status=500;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&set,e))goto done;
    vr_db_result_free(set);set=NULL;
    /* Independent direct route does NOT create an implicit task-action
     * batch, add platform to its receipt, or permit automatic parent bypass.
     * Explicit batch ownership and original prior receipt checks are B89. */
#if defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) && VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT == 1
    if(scope){
        direct_locked_context context={scope,db,cfg,&c,&prepared};
        status=vr_bili_publish_prepared_tx_locked_draft(tx,&prepared,c.has_batch?c.batch_id:NULL,
            direct_locked,&context,cancel,response,e);
    }else
#endif
    status=vr_bili_publish_prepared_tx(tx,&prepared,c.has_batch?c.batch_id:NULL,
        false,NULL,cancel,response,e);
    if(status!=200)goto done;
    if(!active(cancel)){status=fail(e,503,"Bilibili admission canceled");goto done;}
#if defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) && VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT == 1
    if(scope){
        status=vr_publish_media_direct_commit_begin_draft(scope,tx,e);if(status!=200)goto done;
        bool committed=vr_db_transaction_commit(tx,e);tx=NULL;
        int observed=vr_publish_media_direct_commit_end_draft(scope,committed,e);
        if(!committed||observed!=200){if(commit_uncertain)*commit_uncertain=true;status=500;goto done;}
    }else
#endif
    {if(!vr_db_transaction_commit(tx,e)){tx=NULL;status=500;goto done;}tx=NULL;}
    status=200;
done:
    vr_db_result_free(set);
    if(tx&&!vr_db_transaction_rollback_checked(tx))status=500;
    if(status!=200){free(*response);*response=NULL;}
    free(parts_json);yyjson_doc_free(plan);vr_bili_direct_candidate_clear(&c);
    if(status==500)fail(e,500,"internal server error");
    return status;
}

static int v1_error(int status,bool plain_error,vr_error *e){
    if(status==502)return fail(e,502,"upstream temporarily unavailable");
    if(plain_error||!e)return status;
    const char *prefix=NULL;
    vr_error_code code=VR_ERROR_NONE;
    switch(status){
    case 400: prefix="invalid input: ";code=VR_ERROR_INVALID_ARGUMENT;break;
    case 404: prefix="resource not found: ";code=VR_ERROR_NOT_FOUND;break;
    case 409: prefix="conflict: ";code=VR_ERROR_CONFLICT;break;
    default: return status;
    }
    if(strncmp(e->message,prefix,strlen(prefix))){
        vr_error original=*e;
        vr_error_set(e,code,"%s%s",prefix,original.message);
    }
    return status;
}

int vr_bili_direct_enqueue_v1(vr_db_pool *db,const vr_config *cfg,const char *body,size_t length,
    const atomic_bool *cancel,char **response,bool *plain_error,vr_error *e){
    int status=direct_enqueue_core(db,cfg,NULL,DIRECT_V1,body,length,cancel,NULL,NULL,false,NULL,response,plain_error,NULL,e);
    return v1_error(status,plain_error&&*plain_error,e);
}

int vr_bili_task_enqueue_v1(vr_db_pool *db,const vr_config *cfg,const char *body,size_t length,
    const atomic_bool *cancel,char **response,vr_error *e){
    bool invalid_fields=false;
    int status=direct_enqueue_core(db,cfg,NULL,TASK_ACTION_V1,body,length,cancel,NULL,NULL,false,NULL,response,&invalid_fields,NULL,e);
    if(invalid_fields){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid input: invalid Bilibili task publish fields");
        return 400;
    }
    return v1_error(status,false,e);
}

int vr_bili_direct_enqueue(vr_db_pool *db,const vr_config *cfg,const char *body,size_t length,const atomic_bool *cancel,
    vr_review_transport transport,void *transport_context,char **response,bool *plain_error,vr_error *e){
    return direct_enqueue_core(db,cfg,NULL,DIRECT_DRAFT,body,length,cancel,transport,transport_context,false,NULL,response,plain_error,NULL,e);
}
int vr_bili_direct_enqueue_locked_draft(vr_db_pool *db,const vr_config *cfg,vr_publish_media_scope *scope,
    const char *body,size_t length,const atomic_bool *cancel,vr_review_transport transport,void *transport_context,
    char **response,bool *plain_error,bool *commit_uncertain,vr_error *e){
    if(!response||*response||!plain_error||!commit_uncertain||*commit_uncertain)return fail(e,501,"Bilibili locked direct output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE) || VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE != 1
    return fail(e,501,"Bilibili locked direct admission not qualified");
#else
    char task[37]={0},account[37]={0};bool selected=false;
    int status=vr_bili_direct_scope_identity_draft(body,length,task,account,&selected,plain_error,e);if(status!=200)return status;
    status=vr_publish_media_direct_scope_verify_draft(scope,db,cfg,task,cancel,e);if(status!=200)return status;
    return direct_enqueue_core(db,cfg,scope,DIRECT_DRAFT,body,length,cancel,transport,transport_context,false,NULL,response,plain_error,commit_uncertain,e);
#endif
 }
int vr_bili_direct_enqueue_trusted(vr_db_pool *db,const vr_config *cfg,
    const char *body,size_t length,const vr_review_trusted_authority *authority,const atomic_bool *cancel,
    char **response,bool *plain_error,vr_error *e){
    (void)db;(void)cfg;(void)body;(void)length;(void)cancel;
    if(!response||*response||!plain_error)return fail(e,500,"internal server error");
    *plain_error=false;
    if(!vr_review_trusted_binding_allowed(authority))return fail(e,501,"publication review trusted authority not qualified");
    return fail(e,501,"Bilibili trusted locked media scope not qualified");
}
int vr_bili_direct_enqueue_trusted_locked_draft(vr_db_pool *db,const vr_config *cfg,vr_publish_media_scope *scope,
    const char *body,size_t length,const vr_review_trusted_authority *authority,const atomic_bool *cancel,
    char **response,bool *plain_error,bool *commit_uncertain,vr_error *e){
    if(!response||*response||!plain_error||!commit_uncertain||*commit_uncertain||!scope)
        return fail(e,501,"Bilibili locked direct output or scope not qualified");
    if(!vr_review_trusted_binding_allowed(authority))return fail(e,501,"publication review trusted authority not qualified");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE) || VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE != 1
    return fail(e,501,"Bilibili locked direct admission not qualified");
#else
    char task[37]={0},account[37]={0};bool selected=false;
    int status=vr_bili_direct_scope_identity_draft(body,length,task,account,&selected,plain_error,e);if(status!=200)return status;
    status=vr_publish_media_direct_scope_verify_draft(scope,db,cfg,task,cancel,e);if(status!=200)return status;
    return direct_enqueue_core(db,cfg,scope,DIRECT_DRAFT,body,length,cancel,NULL,NULL,true,authority,response,plain_error,commit_uncertain,e);
#endif
}
