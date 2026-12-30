#include "social_publish_v1.h"
#include "videoroll/manual_publish_guard.h"
#include "videoroll/agent_verification.h"
#include "videoroll/publish_meta.h"
#include "videoroll/publish_all_guard.h"
#include "videoroll/bilibili_direct.h"
#include "videoroll/bilibili_direct_enqueue.h"
#include "videoroll/storage.h"
#include "videoroll/json.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BODY_LIMIT (2U*1024U*1024U)
#define META_LIMIT (64U*1024U)
typedef enum{PLATFORM,META,ACCOUNT,VIDEO,PARTS,COVER,MODE,OPTIONS,SKIP,FORCE,FIELDS} field;
static const char *const names[FIELDS]={"platform","meta","account_id","video_key","video_parts","cover_key",
    "typeid_mode","platform_options","skip_review","force_retry"};
static bool depth_ok(const char *s,size_t n){
    unsigned depth=0;bool quote=false,escape=false;
    for(size_t i=0;i<n;i++){
        char c=s[i];
        if(quote){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++depth>127)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !quote&&!depth;
}
static bool present(yyjson_val *v){return v&&!yyjson_is_null(v);}
static bool fields(yyjson_val *root,yyjson_val *out[FIELDS]){
    if(yyjson_is_obj(root)){
        size_t i,max;yyjson_val *k,*v;
        yyjson_obj_foreach(root,i,max,k,v){
            for(size_t j=0;j<FIELDS;j++)if(yyjson_equals_str(k,names[j])){
                if(out[j])return false;
                out[j]=v;break;
            }
        }
    }else if(yyjson_is_arr(root)&&yyjson_arr_size(root)>=7U){
        /* Rust PublishPayload declares through typeid_mode first; only
         * platform_options/skip_review/force_retry have trailing defaults. */
        size_t count=yyjson_arr_size(root);
        for(size_t i=0;i<count&&i<FIELDS;i++)out[i]=yyjson_arr_get(root,i);
    }else return false;
    if(out[PLATFORM]&&!yyjson_is_str(out[PLATFORM]))return false;
    for(size_t i=ACCOUNT;i<=MODE;i++){
        if(!present(out[i]))continue;
        if(i==PARTS?!yyjson_is_arr(out[i]):!yyjson_is_str(out[i]))return false;
    }
    return (!out[SKIP]||yyjson_is_bool(out[SKIP]))&&(!out[FORCE]||yyjson_is_bool(out[FORCE]));
}
static int fail(vr_error *err,int status,const char *msg){
    vr_error_set(err,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:
        status==409?VR_ERROR_CONFLICT:status==502?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);
    return status;
}
static bool query(vr_db_pool *db,const char *sql,int count,const char *const params[],vr_db_result **result,vr_error *err){
    vr_db_transaction *tx=NULL;vr_db_result *set=NULL;
    *result=NULL;
    if(!vr_db_transaction_begin(db,&tx,err))return false;
    bool ok=vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&set,err)&&
        vr_db_transaction_query(tx,sql,count,params,result,err);
    vr_db_result_free(set);vr_db_transaction_rollback(tx);return ok;
}
static bool col_eq(vr_db_result *r,size_t col,const char *expected){
    size_t n=0;const char *s=vr_db_result_value(r,0,col,&n);return s&&n==strlen(expected)&&!memcmp(s,expected,n);
}
static bool uuid(yyjson_val *v,char out[37]){
    unsigned char b[16];
    if(!yyjson_is_str(v)||!vr_agent_uuid_parse(yyjson_get_str(v),yyjson_get_len(v),b))return false;
    return snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15])==36;
}
static bool env_true(const char *name){const char *v=getenv(name);return v&&!strcmp(v,"true");}
static bool bounded_object(yyjson_val *v,size_t max,bool nonempty){
    if(!yyjson_is_obj(v)||(nonempty&&!yyjson_obj_size(v)))return false;
    size_t n=0;char *raw=yyjson_val_write(v,0,&n);bool ok=raw&&n<=max;free(raw);return ok;
}
/* Rust social_publish::manual builds a one-target PublishAllRequest with
 * canonical account UUID and explicit metadata/options, then extracts the
 * target job and batch ID. Reuse the already-qualified durable receipt,
 * never fabricate new intent or invoke media/account/review/provider. */
static int single_mixed_replay(vr_db_pool *db,const vr_config *cfg,const char *task,
    const char *platform,const char *account,
    const char *original,size_t original_n,const atomic_bool *cancel,
    char **response,vr_error *err){
    if(!response)return fail(err,501,"native social publication admission is not migrated");
    /* Reproject from original tokens. Reprinting an already-parsed double
     * can lose -0 or change the significand seen by the mixed guard. */
    yyjson_doc *tokens=yyjson_read(original,original_n,YYJSON_READ_NUMBER_AS_RAW);
    yyjson_val *v[FIELDS]={0};
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL),*out=NULL;yyjson_doc *batch_doc=NULL;
    char *body=NULL,*batch=NULL;int status=500;bool plain=false;
    if(!d||!tokens||!fields(yyjson_doc_get_root(tokens),v))goto done;
    yyjson_mut_val *root=yyjson_mut_obj(d),*ps=yyjson_mut_arr(d),*a=yyjson_mut_obj(d),
        *m=yyjson_mut_obj(d),*o=yyjson_mut_obj(d);
    if(!root||!ps||!a||!m||!o||!yyjson_mut_arr_add_str(d,ps,platform)||
       !yyjson_mut_obj_add_str(d,a,platform,account)||
       !yyjson_mut_obj_add_val(d,m,platform,yyjson_val_mut_copy(d,v[META]))||
       !yyjson_mut_obj_add_val(d,o,platform,present(v[OPTIONS])?yyjson_val_mut_copy(d,v[OPTIONS]):yyjson_mut_obj(d))||
       !yyjson_mut_obj_add_val(d,root,"platforms",ps)||!yyjson_mut_obj_add_val(d,root,"account_ids",a)||
       !yyjson_mut_obj_add_val(d,root,"platform_meta",m)||!yyjson_mut_obj_add_val(d,root,"platform_options",o)||
       !yyjson_mut_obj_add_val(d,root,"video_key",present(v[VIDEO])?yyjson_val_mut_copy(d,v[VIDEO]):yyjson_mut_null(d))||
       !yyjson_mut_obj_add_val(d,root,"cover_key",present(v[COVER])?yyjson_val_mut_copy(d,v[COVER]):yyjson_mut_null(d)))goto done;
    yyjson_mut_doc_set_root(d,root);size_t n=0;
    body=yyjson_mut_write(d,0,&n);if(!body||n>BODY_LIMIT)goto done;
    status=vr_publish_all_guard(db,cfg,task,body,n,cancel,&batch,&plain,err);
    if(status!=200)goto done;
    status=500;if(!batch||(cancel&&atomic_load(cancel)))goto done;
    batch_doc=yyjson_read(batch,strlen(batch),YYJSON_READ_NUMBER_AS_RAW);if(!batch_doc)goto done;
    yyjson_val *batch_root=yyjson_doc_get_root(batch_doc),*results=yyjson_obj_get(batch_root,"results"),
        *job=yyjson_obj_get(results,platform),*id=yyjson_obj_get(batch_root,"batch_id");
    /* Only actual single-target durable row. The shared receipt validates
     * identity; hold inconsistent legacy shape instead of synthesizing it. */
    if(!yyjson_is_obj(results)||yyjson_obj_size(results)!=1U||!yyjson_is_obj(job)||!yyjson_is_str(id)){
        status=fail(err,501,"mixed one-target receipt outside qualified shape");goto done;}
    /* A corrupted expected_targets row could agree with its own job but
     * no longer with the actual canonical one-target manual request. Do
     * not return one account's receipt as another account's admission. */
    char batch_id[37],job_id[37];
    if(!uuid(id,batch_id)||!uuid(yyjson_obj_get(job,"job_id"),job_id)||
       !yyjson_equals_str(yyjson_obj_get(job,"platform"),platform)||
       !yyjson_equals_str(yyjson_obj_get(job,"account_id"),account)){
        status=fail(err,409,"conflict: mixed batch receipt identity mismatch");goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *visible=yyjson_val_mut_copy(out,job);
    if(!visible||!yyjson_mut_obj_add_val(out,visible,"batch_id",yyjson_val_mut_copy(out,id)))goto done;
    yyjson_mut_doc_set_root(out,visible);*response=yyjson_mut_write(out,0,&n);
    if(!*response||n>BODY_LIMIT||(cancel&&atomic_load(cancel)))goto done;
    status=200;
done:
    if(status!=200){free(*response);*response=NULL;}
    free(body);free(batch);yyjson_doc_free(batch_doc);yyjson_mut_doc_free(d);yyjson_mut_doc_free(out);
    yyjson_doc_free(tokens);
    return status;
}
static int social(vr_db_pool *db,const vr_config *cfg,const char *task,yyjson_val *const v[FIELDS],bool bad_source,
    const char *original,size_t original_n,const atomic_bool *cancel,char **response,bool *prefixed,vr_error *err){
    char id[37];const char *platform=NULL;
    if(!present(v[ACCOUNT]))return fail(err,400,"invalid SAU manual publish fields");
    if(yyjson_equals_str(v[PLATFORM],"douyin"))platform="douyin";
    else if(yyjson_equals_str(v[PLATFORM],"xiaohongshu"))platform="xiaohongshu";
    else if(yyjson_equals_str(v[PLATFORM],"kuaishou"))platform="kuaishou";
    else return fail(err,400,"unsupported SAU publish platform");
    if(!uuid(v[ACCOUNT],id))return fail(err,400,"SAU account_id must be a UUID");
    if(yyjson_get_bool(v[SKIP])||yyjson_get_bool(v[FORCE])||present(v[MODE])||present(v[PARTS]))
        return fail(err,400,"SAU V2 does not accept review bypass, forced retry, Bilibili-only typeid or video_parts");
    if(!present(v[META]))return fail(err,400,"SAU publication requires explicit platform metadata");
    if(!bounded_object(v[META],META_LIMIT,true))return fail(err,400,"SAU metadata must be a nonempty JSON object <=64 KiB");
    if(present(v[OPTIONS])&&!bounded_object(v[OPTIONS],16U*1024U,false))return fail(err,400,"SAU platform options must be JSON object <=16 KiB");
    if(env_true("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY")&&env_true("VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH")&&env_true("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH")){
        *prefixed=true;return single_mixed_replay(db,cfg,task,platform,id,original,original_n,cancel,response,err);
    }
    if(bad_source)return fail(err,409,"SAU publication requires authorized and active source");
    if(!cfg->social_publish_allowed||!cfg->social_publisher_url||!cfg->legacy_internal_secret||
        strlen(cfg->legacy_internal_secret)<16U||!cfg->social_storage_root)
        return fail(err,409,"SAU platform disabled or not configured in native V2");
    vr_db_result *r=NULL;
    if(!query(db,"SELECT COALESCE((SELECT value_json->$1::text='true'::jsonb FROM app_settings WHERE key='publish.platforms'),false)",1,&platform,&r,err))return 500;
    bool enabled=col_eq(r,0,"t");vr_db_result_free(r);
    if(!enabled)return fail(err,409,"SAU platform disabled or not configured in native V2");
    if(!response)return fail(err,501,"native social publication admission requires a response");
    if(!vr_publish_mixed_value_qualified(original,original_n))
        return fail(err,501,"SAU request cannot be fingerprinted safely");
    int status=vr_social_publish_v1(db,cfg,task,platform,id,v[VIDEO],v[COVER],v[META],v[OPTIONS],cancel,response,err);
    *prefixed=true;
    return status;
}
/* Original on-disk metadata first, earlier JSONB snapshot only if absent.
 * Fixed task UUID path and bounded no-follow regular file read. */
static int saved(vr_db_pool *db,const vr_config *cfg,const char *id,yyjson_doc **out,vr_error *err){
    char key[64],*raw=NULL;size_t n=0;*out=NULL;
    if(snprintf(key,sizeof(key),"meta/%s/publish_meta.json",id)<=0)return 500;
    if(vr_storage_read_file(cfg->storage_root,key,META_LIMIT,&raw,&n,err)){
        if(depth_ok(raw,n))*out=yyjson_read(raw,n,0);
        free(raw);
        if(!*out)return fail(err,400,"original publish metadata corrupt");
        if(!yyjson_is_obj(yyjson_doc_get_root(*out)))return fail(err,400,"original publish metadata is not an object");
        return 200;
    }
    if(err->code!=VR_ERROR_NOT_FOUND){
        if(err->code==VR_ERROR_INVALID_ARGUMENT&&!strcmp(err->message,"storage file exceeds the read budget"))
            return fail(err,400,"publish metadata exceeds read budget");
        return 500;
    }
    vr_db_result *r=NULL;
    if(!query(db,"SELECT CASE WHEN octet_length(value_json::text)<=65536 THEN value_json::text ELSE NULL END FROM vr2_publish_meta WHERE task_id=$1::uuid",1,&id,&r,err))return 500;
    int status=200;
    if(vr_db_result_rows(r)){
        const char *body=vr_db_result_value(r,0,0,&n);
        if(!body||!depth_ok(body,n)||!(*out=yyjson_read(body,n,0)))status=500;
    }
    vr_db_result_free(r);return status;
}
static yyjson_mut_val *ref(yyjson_mut_doc *d,const char *s,size_t n){
    yyjson_mut_val *r=yyjson_mut_obj(d);
    if(!r||!yyjson_mut_obj_add_str(d,r,"type","storage")||
       !yyjson_mut_obj_add_val(d,r,"key",yyjson_mut_strncpy(d,s,n)))return NULL;
    return r;
}
static bool bili_request(yyjson_val *const v[FIELDS],const char *task,const char *account,
    const char *key,size_t key_len,const char *mode,size_t mode_len,yyjson_val *meta,
    char **body,size_t *length,vr_error *err){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);char *raw=NULL;size_t n=0;
    vr_json_document *doc=NULL;
    bool ok=false;
    if(!d)return false;
    yyjson_mut_val *r=yyjson_mut_obj(d),*video=ref(d,key,key_len);
    if(!r||!video||!yyjson_mut_obj_add_val(d,r,"video",video)||
       !yyjson_mut_obj_add_val(d,r,"typeid_mode",yyjson_mut_strncpy(d,mode,mode_len)))goto done;
    if(present(v[PARTS])&&!yyjson_mut_obj_add_val(d,r,"video_parts",yyjson_val_mut_copy(d,v[PARTS])))goto done;
    if(present(v[COVER])){
        yyjson_mut_val *cover=ref(d,yyjson_get_str(v[COVER]),yyjson_get_len(v[COVER]));
        if(!cover||!yyjson_mut_obj_add_val(d,r,"cover",cover))goto done;
    }
    if(task&&(!yyjson_mut_obj_add_str(d,r,"task_id",task)||
       (account&&!yyjson_mut_obj_add_str(d,r,"account_id",account))||
       !yyjson_mut_obj_add_val(d,r,"meta",yyjson_val_mut_copy(d,meta))))goto done;
    yyjson_mut_doc_set_root(d,r);raw=yyjson_mut_write(d,0,&n);if(!raw)goto done;
    /* Rust constructs the task action from Value, so duplicate keys inside
     * provided media or metadata use the final value before DTO decoding. */
    ok=vr_json_parse(raw,n,BODY_LIMIT,&doc,err)&&
        vr_json_write_canonical(doc,BODY_LIMIT,body,length,err);
done:
    free(raw);vr_json_document_free(doc);yyjson_mut_doc_free(d);return ok;
}
int vr_manual_publish_action(vr_db_pool *db,const vr_config *cfg,const char *id,
    const char *body,size_t length,const atomic_bool *cancel,char **response,bool *plain_error,vr_error *err){
    if(response)*response=NULL;
    *plain_error=false;vr_error_clear(err);
    yyjson_doc *request=NULL,*saved_doc=NULL,*normalized_doc=NULL;
    char *raw_meta=NULL,*normalized=NULL,*asset=NULL,*direct_body=NULL;
    size_t asset_len=0,direct_length=0;
    vr_db_result *r=NULL;
    int status=500;
    if(!body||!length||length>BODY_LIMIT||!depth_ok(body,length)||!(request=yyjson_read(body,length,0))){
        *plain_error=true;status=fail(err,400,"Failed to parse the request body as JSON");goto done;
    }
    yyjson_val *v[FIELDS]={0};
    if(!fields(yyjson_doc_get_root(request),v)){
        *plain_error=true;status=fail(err,422,"Failed to deserialize the JSON body into the target type");goto done;
    }
    if(yyjson_is_arr(yyjson_doc_get_root(request))&&yyjson_arr_size(yyjson_doc_get_root(request))>FIELDS){
        *plain_error=true;status=fail(err,400,"Failed to parse the request body as JSON");goto done;
    }
    if(cancel&&atomic_load(cancel))goto done;
    if(!query(db,"SELECT source_license::text,status::text FROM tasks t WHERE t.id=$1::uuid AND "
        "(t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",1,&id,&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,404,"resource not found: V2 task not found");goto done;}
    bool bad_source=col_eq(r,0,"unknown")||col_eq(r,1,"canceled");
    vr_db_result_free(r);r=NULL;
    if(v[PLATFORM]&&!yyjson_equals_str(v[PLATFORM],"bilibili")){
        bool prefixed=false;status=social(db,cfg,id,v,bad_source,body,length,cancel,response,&prefixed,err);
        if(prefixed)goto done;
        goto prefix;
    }
    if(yyjson_get_bool(v[SKIP])||yyjson_get_bool(v[FORCE])){
        status=fail(err,400,"review bypass and forced Bilibili retry are not supported; reconcile first");goto prefix;
    }
    yyjson_val *mode_value=present(v[MODE])?v[MODE]:NULL;
    if(present(v[OPTIONS])){
        yyjson_val *o=v[OPTIONS],*inner=NULL;
        if(!yyjson_is_obj(o)){status=fail(err,400,"invalid Bilibili platform_options");goto prefix;}
        size_t i,max;yyjson_val *k,*value;
        yyjson_obj_foreach(o,i,max,k,value){
            if(!yyjson_equals_str(k,"bilibili")){status=fail(err,400,"invalid Bilibili platform_options");goto prefix;}
            inner=value;
        }
        /* platform_options is serde_json::Value, not a typed struct:
         * repeated decoded nested keys select the final value. */
        if(inner){
            if(!yyjson_is_obj(inner)){status=fail(err,400,"Bilibili platform_options must be an object");goto prefix;}
            yyjson_val *mode=NULL;
            yyjson_obj_foreach(inner,i,max,k,value){
                if(!yyjson_equals_str(k,"typeid_mode")){
                    status=fail(err,400,"unsupported Bilibili platform option");goto prefix;
                }
                mode=value;
            }
            if(mode&&!yyjson_is_str(mode)){status=fail(err,400,"typeid_mode must be a string");goto prefix;}
            if(mode)mode_value=mode;
        }
    }
    if(!query(db,"SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'bilibili')='boolean' THEN "
        "(value_json->>'bilibili')::boolean ELSE true END FROM app_settings WHERE key='publish.platforms'),true)",0,NULL,&r,err))goto done;
    if(!col_eq(r,0,"t")){status=fail(err,409,"Bilibili platform is disabled");goto prefix;}
    vr_db_result_free(r);r=NULL;
    if(!cfg->native_bilibili_allowed){status=fail(err,502,"upstream temporarily unavailable");goto done;}
    status=saved(db,cfg,id,&saved_doc,err);if(status!=200)goto prefix;
    if(present(v[META])){
        size_t n=0;
        if(!yyjson_is_obj(v[META])){status=fail(err,400,"publish_meta must be a JSON object");goto prefix;}
        raw_meta=yyjson_val_write(v[META],0,&n);
        if(!raw_meta){status=500;goto done;}
        if(!vr_publish_meta_normalize_json(raw_meta,n,&normalized,err)){status=400;goto prefix;}
        normalized_doc=yyjson_read(normalized,strlen(normalized),0);
        if(!normalized_doc){status=500;goto done;}
        if(saved_doc&&!yyjson_equals(yyjson_doc_get_root(saved_doc),yyjson_doc_get_root(normalized_doc))){
            status=fail(err,409,"metadata differs from the saved revision; save the draft first");goto prefix;
        }
    }else if(!saved_doc){status=fail(err,400,"save Bilibili metadata before publishing");goto prefix;}
    if(!present(v[VIDEO])){
        if(!query(db,"SELECT storage_key FROM assets WHERE task_id=$1::uuid AND kind='video_final'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1",1,&id,&r,err)){status=500;goto done;}
        const char *s=vr_db_result_rows(r)?vr_db_result_value(r,0,0,&asset_len):NULL;
        if(!s){status=fail(err,400,"no final video asset found; render first");goto prefix;}
        if(asset_len>65536U){status=500;goto done;}
        asset=malloc(asset_len+1U);if(!asset){status=500;goto done;}memcpy(asset,s,asset_len+1U);
        vr_db_result_free(r);r=NULL;
    }
    char account[37];
    if(present(v[ACCOUNT])&&!uuid(v[ACCOUNT],account)){status=fail(err,400,"invalid Bilibili task publish fields");goto prefix;}
    if(!response&&!normalized_doc){status=fail(err,501,"native publication admission is not migrated");goto done;}
    const char *key=asset?asset:yyjson_get_str(v[VIDEO]);size_t key_len=asset?asset_len:yyjson_get_len(v[VIDEO]);
    const char *mode=mode_value?yyjson_get_str(mode_value):"meta";size_t mode_len=mode_value?yyjson_get_len(mode_value):4U;
    yyjson_val *meta=yyjson_doc_get_root(saved_doc?saved_doc:normalized_doc);
    if(!bili_request(v,response?id:NULL,present(v[ACCOUNT])?account:NULL,key,key_len,mode,mode_len,meta,
                     &direct_body,&direct_length,err)){status=500;goto done;}
    if(response){
        status=vr_bili_task_enqueue_v1(db,cfg,direct_body,direct_length,cancel,response,err);
        goto done;
    }

    /* publish_all uses this read-only guard to project preflight errors.
     * Keep credential and admission work exclusive to the task action. */
    char *plan=NULL;
    status=vr_bilibili_direct_media_plan(direct_body,direct_length,&plan,err);
    free(plan);
    if(status==422)status=fail(err,400,"invalid Bilibili task publish fields");
    if(status!=200)goto prefix;
    if(present(v[ACCOUNT])){
        const char *params[]={account};
        if(!query(db,"SELECT platform::text,is_active,octet_length(secrets_encrypted) BETWEEN 1 AND 16384 FROM accounts WHERE id=$1::uuid",1,params,&r,err)){status=500;goto done;}
        if(!vr_db_result_rows(r)){status=fail(err,400,"selected Bilibili account does not exist");goto prefix;}
        if(!col_eq(r,0,"bilibili")||!col_eq(r,1,"t")){status=fail(err,409,"selected account is inactive or not a Bilibili account");goto prefix;}
        if(!col_eq(r,2,"t")){status=fail(err,409,"selected Bilibili account has no valid credentials");goto prefix;}
    }
    /* Stop before reading/decrypting any account secret, review model,
     * receipt/admission transaction, or external upload. */
    status=fail(err,501,"native publication admission is not migrated");goto done;
prefix:
    if(status==400||status==409){
        char msg[sizeof(err->message)];
        snprintf(msg,sizeof(msg),"%s",err->message);
        vr_error_set(err,status==400?VR_ERROR_INVALID_ARGUMENT:VR_ERROR_CONFLICT,"%s%s",status==400?"invalid input: ":"conflict: ",msg);
    }
done:
    if(status==500)vr_error_set(err,VR_ERROR_INTERNAL,"internal server error");
    vr_db_result_free(r);yyjson_doc_free(request);yyjson_doc_free(saved_doc);yyjson_doc_free(normalized_doc);
    free(raw_meta);free(normalized);free(asset);free(direct_body);
    return status;
}

/* Preflight-only entry point. The public single action owns its response buffer. */
int vr_manual_publish_guard(vr_db_pool *db,const vr_config *cfg,const char *id,
    const char *body,size_t length,const atomic_bool *cancel,bool *plain_error,vr_error *err){
    return vr_manual_publish_action(db,cfg,id,body,length,cancel,NULL,plain_error,err);
}
