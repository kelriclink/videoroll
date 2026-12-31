#include "videoroll/bilibili_direct_prepare.h"
#include "bilibili_direct_private.h"
#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/agent_verification.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef vr_bili_text text;
static bool equals(text t,const char *str){return t.n==strlen(str)&&!memcmp(t.s,str,t.n);}
static text string(yyjson_val *v){return (text){yyjson_get_str(v),yyjson_get_len(v)};}
static int fail(vr_error *e,int status,const char *s){
    vr_error_set(e,status==400||status==422?VR_ERROR_INVALID_ARGUMENT:
      status==409?VR_ERROR_CONFLICT:status==500?VR_ERROR_INTERNAL:VR_ERROR_UNAVAILABLE,"%s",s);
    return status;
}
static bool uuid(yyjson_val *v,char out[37]){
    unsigned char b[16];
    if(!yyjson_is_str(v)||!vr_agent_uuid_parse(yyjson_get_str(v),yyjson_get_len(v),b))return false;
    return snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15])==36;
}
static bool qualified(yyjson_val *v,unsigned depth){
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;
        yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!qualified(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;
        yyjson_arr_foreach(v,i,n,item)if(!qualified(item,depth+1U))return false;
    }
    return true;
}
void vr_bili_direct_candidate_clear(vr_bili_direct_candidate *c){
    if(!c)return;
    free(c->archive_meta_json);free(c->media_plan_json);memset(c,0,sizeof(*c));
}
enum request_field { TASK, BATCH, ACCOUNT, FORCE, MODE, VIDEO, PARTS, COVER, META, FIELD_COUNT };
static int request_fields(yyjson_val *root,bool v1,vr_bili_direct_candidate *c,bool *force,
    text *mode,vr_bili_direct_media *media,yyjson_val **meta){
    static const char *const keys[FIELD_COUNT]={"task_id","batch_id","account_id","force_retry",
        "typeid_mode","video","video_parts","cover","meta"};
    yyjson_val *fields[FIELD_COUNT]={0};
    bool sequence=v1&&yyjson_is_arr(root);
    if(sequence){
        if(yyjson_arr_size(root)<FIELD_COUNT)return 422;
        for(size_t i=0;i<FIELD_COUNT;i++)fields[i]=yyjson_arr_get(root,i);
    }else if(yyjson_is_obj(root)){
        size_t i,n;yyjson_val *key,*value;
        yyjson_obj_foreach(root,i,n,key,value){
            text name=string(key);
            for(size_t k=0;k<FIELD_COUNT;k++)if(equals(name,keys[k])){
                if(fields[k])return 422;
                fields[k]=value;break;
            }
        }
    }else return 422;
    if(!uuid(fields[TASK],c->task_id)||!fields[META])return 422;
    yyjson_val *v=fields[BATCH];
    if(v&&!yyjson_is_null(v)){if(!uuid(v,c->batch_id))return 422;c->has_batch=true;}
    v=fields[ACCOUNT];
    if(v&&!yyjson_is_null(v)){if(!uuid(v,c->account_id))return 422;c->has_account=true;}
    v=fields[FORCE];
    if(v){if(!yyjson_is_bool(v))return 422;*force=yyjson_get_bool(v);}
    v=fields[MODE];
    if(v){if(!yyjson_is_str(v))return 422;*mode=string(v);}
    int status=vr_bili_direct_media_parse(fields[VIDEO],fields[PARTS],fields[COVER],v1,media);
    if(status!=200)return status;
    if(sequence&&yyjson_arr_size(root)>FIELD_COUNT)return 400;
    *meta=fields[META];
    return 200;
}
int vr_bili_direct_scope_identity_draft(const char *body,size_t length,char task[37],char account[37],
    bool *has_account,bool *plain_error,vr_error *e){
    if(!task||!account||task[0]||account[0]||!has_account||!plain_error)return fail(e,501,"Bilibili scope identity output must be empty");
    *plain_error=false;yyjson_doc *d=NULL;vr_bili_direct_candidate c={0};bool force=false;text mode={"bilibili_predict",sizeof("bilibili_predict")-1U};
    vr_bili_direct_media media;yyjson_val *meta=NULL;
    int status=500;
    if(!body||!length||length>VR_BILI_DIRECT_BODY_MAX||!(d=yyjson_read(body,length,YYJSON_READ_NUMBER_AS_RAW))){
        *plain_error=true;status=fail(e,400,"Failed to parse the request body as JSON");goto done;
    }
    yyjson_val *root=yyjson_doc_get_root(d);
    if(!qualified(root,0)){status=fail(e,501,"Bilibili request exceeds qualified Value bounds");goto done;}
    if(request_fields(root,false,&c,&force,&mode,&media,&meta)!=200){*plain_error=true;status=fail(e,422,"Failed to deserialize the JSON body into the target type");goto done;}
    memcpy(task,c.task_id,37);memcpy(account,c.account_id,37);*has_account=c.has_account;status=200;
done:yyjson_doc_free(d);return status;
}
static int enabled(vr_db_pool *db,const vr_config *cfg,char bound[65],vr_error *e){
    /* Rust short-circuit: native config first, then effective platform toggle.
     * Default Bili enabled, only a JSON Boolean overrides it. */
    if(!cfg->native_bilibili_allowed)return fail(e,409,"native Bilibili publisher not enabled");
    static const char sql[]="WITH raw AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='publish.platforms'),'{}'::jsonb) AS value,EXISTS(SELECT 1 FROM app_settings WHERE key='publish.platforms') AS present)"
      " SELECT CASE WHEN octet_length(value::text)<=2097152 AND NOT jsonb_path_exists(value,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
      " AND NOT jsonb_path_exists(value,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')"
      " THEN CASE WHEN jsonb_typeof(value->'bilibili')='boolean' THEN (value->>'bilibili')::boolean ELSE true END END, CASE WHEN NOT $1::boolean THEN NULL WHEN NOT present THEN 'absent' WHEN octet_length(value::text)<=2097152 THEN encode(sha256(convert_to(value::text,'UTF8')),'hex') END FROM raw";
    vr_db_result *r=NULL;int status=500;
    if(vr_db_query_params(db,sql,1,(const char *const[]){bound?"true":"false"},&r,e)){
        size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);
        if(!v)status=fail(e,501,"Bilibili settings exceed qualified bounds");
        else if(n==1&&v[0]=='t'){
            status=200;if(bound){const char *d=vr_db_result_value(r,0,1,NULL);if(!d||(!strcmp(d,"absent")?false:strlen(d)!=64))status=fail(e,501,"Bilibili platform digest not qualified");else memcpy(bound,d,strlen(d)+1U);}
        }
        else if(n==1&&v[0]=='f')status=fail(e,409,"native Bilibili publisher not enabled");
    }
    vr_db_result_free(r);return status;
}
static bool active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static int prepare_candidate_core(vr_db_pool *db,const vr_config *cfg,vr_publish_media_scope *scope,bool v1,
    const char *body,size_t length,const atomic_bool *cancel,
    vr_bili_direct_candidate *c,bool *plain_error,const char **phase,vr_error *e){
    if(phase)*phase="metadata";
    if(!c||!plain_error)return fail(e,500,"internal server error");
    memset(c,0,sizeof(*c));*plain_error=false;vr_error_clear(e);
#if !defined(VR_ENABLE_QUALIFIED_BILIBILI_PREPARE) || VR_ENABLE_QUALIFIED_BILIBILI_PREPARE != 1
    if(!v1)return fail(e,501,"Bilibili direct preparation is not enabled");
#endif
    if(!db||!cfg)return fail(e,500,"internal server error");
    yyjson_doc *d=NULL;char *meta=NULL;int status=500;bool force=false;
    text mode={"bilibili_predict",sizeof("bilibili_predict")-1U};
    vr_bili_direct_media media;yyjson_val *raw_meta=NULL;
    if(v1&&length>VR_BILI_DIRECT_BODY_MAX){
        *plain_error=true;return fail(e,413,"Failed to buffer the request body: length limit exceeded");
    }
    if(!body||!length||length>VR_BILI_DIRECT_BODY_MAX||!(d=yyjson_read(body,length,YYJSON_READ_NUMBER_AS_RAW))){
        *plain_error=true;status=fail(e,400,"Failed to parse the request body as JSON");goto done;
    }
    yyjson_val *root=yyjson_doc_get_root(d);
    if(!qualified(root,0)){
        if(v1){*plain_error=true;status=fail(e,400,"Failed to parse the request body as JSON");}
        else status=fail(e,501,"Bilibili request exceeds qualified Value bounds");
        goto done;
    }
    status=request_fields(root,v1,c,&force,&mode,&media,&raw_meta);
    if(status!=200){
        *plain_error=true;
        status=fail(e,status,status==400?"Failed to parse the request body as JSON":
            "Failed to deserialize the JSON body into the target type");
        goto done;
    }
    if(!active(cancel)){status=fail(e,503,"Bilibili preparation canceled");goto done;}
    if(phase)*phase="platform";
    status=enabled(db,cfg,scope?c->platform_row_digest:NULL,e);if(status!=200)goto done;
    if(force){status=fail(e,409,"force_retry risks duplicate external archives; reconcile before retry");goto done;}
    if(!equals(mode,"meta")&&!equals(mode,"bilibili_predict")&&!equals(mode,"ai_summary")){
        status=fail(e,409,"unsupported Bilibili typeid_mode");goto done;
    }
    /* ArchiveMeta is a serde Value; normalize aliases/defaults/last-wins
     * BEFORE the original media business checks. Full typed DTO was already
     * deserialized above, including all typed part fields. */
    if(phase)*phase="metadata";
    size_t meta_n=0;meta=yyjson_val_write(raw_meta,0,&meta_n);
    if(!meta){status=fail(e,500,"internal server error");goto done;}
    status=vr_bili_prepared_meta(meta,meta_n,&c->archive_meta_json,e);if(status!=200)goto done;
    if(phase)*phase="media";
    status=vr_bili_direct_media_plan_build(&media,mode,&c->media_plan_json,e);if(status!=200)goto done;
    if(!active(cancel)){status=fail(e,503,"Bilibili preparation canceled");goto done;}
    if(phase)*phase="credential";
    const char *account=c->has_account?c->account_id:NULL;
    if(scope)status=vr_bili_prepared_credential_fingerprint_bound_draft(db,cfg,scope,c->task_id,account,
        &c->has_fingerprint,c->cookie_fingerprint,c->credential_row_digest,cancel,e);
    else if(v1)status=vr_bili_prepared_credential_fingerprint_v1(db,cfg,account,&c->has_fingerprint,c->cookie_fingerprint,e);
    else status=vr_bili_prepared_credential_fingerprint(db,cfg,account,&c->has_fingerprint,c->cookie_fingerprint,e);
    if(status!=200)goto done;
    if(!active(cancel)){status=fail(e,503,"Bilibili preparation canceled");goto done;}
    /* Success means candidate only. Review and exact original admission
     * transaction are deliberately separate, and never callable here. */
done:
    free(meta);yyjson_doc_free(d);
    if(status!=200)vr_bili_direct_candidate_clear(c);
    return status;
}

int vr_bili_direct_prepare_candidate(vr_db_pool *db,const vr_config *cfg,const char *body,size_t length,const atomic_bool *cancel,
    vr_bili_direct_candidate *c,bool *plain_error,vr_error *e){
    return prepare_candidate_core(db,cfg,NULL,false,body,length,cancel,c,plain_error,NULL,e);
}
int vr_bili_direct_prepare_auto(vr_db_pool *db,const vr_config *cfg,const char *body,size_t length,
    const atomic_bool *cancel,vr_bili_direct_candidate *c,const char **phase,vr_error *e){
    bool plain=false;
    return prepare_candidate_core(db,cfg,NULL,true,body,length,cancel,c,&plain,phase,e);
}
int vr_bili_direct_prepare_v1(vr_db_pool *db,const vr_config *cfg,const char *body,size_t length,
    const atomic_bool *cancel,vr_bili_direct_candidate *c,bool *plain_error,vr_error *e){
    return prepare_candidate_core(db,cfg,NULL,true,body,length,cancel,c,plain_error,NULL,e);
}
int vr_bili_direct_prepare_bound_draft(vr_db_pool *db,const vr_config *cfg,vr_publish_media_scope *scope,
    const char *body,size_t length,const atomic_bool *cancel,vr_bili_direct_candidate *c,bool *plain_error,vr_error *e){
    if(!c||c->archive_meta_json||c->media_plan_json||c->task_id[0]||!plain_error)return fail(e,501,"Bilibili candidate output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_BILIBILI_PREPARE) || VR_ENABLE_QUALIFIED_BILIBILI_PREPARE != 1
    return fail(e,501,"Bilibili locked preparation not qualified");
#else
    char task[37]={0},account[37]={0};bool selected=false;
    int status=vr_bili_direct_scope_identity_draft(body,length,task,account,&selected,plain_error,e);if(status!=200)return status;
    status=vr_publish_media_direct_scope_verify_draft(scope,db,cfg,task,cancel,e);if(status!=200)return status;
    return prepare_candidate_core(db,cfg,scope,false,body,length,cancel,c,plain_error,NULL,e);
#endif
}
