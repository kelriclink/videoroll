#include "videoroll/bilibili_direct_prepare.h"
#include "videoroll/bilibili_direct.h"
#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/agent_verification.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define INPUT_LIMIT (2U*1024U*1024U)
typedef struct {const char *s;size_t n;} text;
typedef struct {text kind,key;} media;
typedef struct {media video;text title;} part;
static bool equals(text t,const char *str){return t.n==strlen(str)&&!memcmp(t.s,str,t.n);}
static text string(yyjson_val *v){return (text){yyjson_get_str(v),yyjson_get_len(v)};}
static bool unique(yyjson_val *obj,const char *const *keys,size_t count){
    if(!yyjson_is_obj(obj)||count>64U)return false;
    uint64_t seen=0U;size_t i,max;yyjson_val *key,*value;
    yyjson_obj_foreach(obj,i,max,key,value){
        (void)value;
        text name=string(key);
        for(size_t k=0;k<count;k++)if(equals(name,keys[k])){
            uint64_t bit=UINT64_C(1)<<k;
            if(seen&bit)return false;
            seen|=bit;
        }
    }
    return true;
}
static bool ref_parse(yyjson_val *v,media *out){
    static const char *const keys[]={"type","key"};
    if(!unique(v,keys,2U))return false;
    yyjson_val *kind=yyjson_obj_get(v,"type"),*key=yyjson_obj_get(v,"key");
    if((kind&&!yyjson_is_str(kind))||!yyjson_is_str(key))return false;
    out->kind=kind?string(kind):(text){"storage",7U};out->key=string(key);return true;
}
static bool part_parse(yyjson_val *v,part *out){
    static const char *const keys[]={"video","title"};
    if(!unique(v,keys,2U)||!ref_parse(yyjson_obj_get(v,"video"),&out->video))return false;
    yyjson_val *title=yyjson_obj_get(v,"title");
    if(!yyjson_is_str(title))return false;
    out->title=string(title);return true;
}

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
static bool request_fields(yyjson_val *root,vr_bili_direct_candidate *c,bool *force,text *mode){
    static const char *const keys[]={"task_id","batch_id","account_id","force_retry","typeid_mode","video","video_parts","cover","meta"};
    if(!unique(root,keys,9U)||!uuid(yyjson_obj_get(root,"task_id"),c->task_id)||!yyjson_obj_get(root,"meta"))return false;
    yyjson_val *v=yyjson_obj_get(root,"batch_id");
    if(v&&!yyjson_is_null(v)){if(!uuid(v,c->batch_id))return false;c->has_batch=true;}
    v=yyjson_obj_get(root,"account_id");
    if(v&&!yyjson_is_null(v)){if(!uuid(v,c->account_id))return false;c->has_account=true;}
    v=yyjson_obj_get(root,"force_retry");
    if(v){if(!yyjson_is_bool(v))return false;*force=yyjson_get_bool(v);}
    v=yyjson_obj_get(root,"typeid_mode");
    if(v){if(!yyjson_is_str(v))return false;*mode=string(v);}
    media input;
    if(!ref_parse(yyjson_obj_get(root,"video"),&input))return false;
    v=yyjson_obj_get(root,"video_parts");
    if(v){
        if(!yyjson_is_arr(v))return false;
        yyjson_val *item;size_t i,n;
        yyjson_arr_foreach(v,i,n,item){part p;if(!part_parse(item,&p))return false;}
    }
    v=yyjson_obj_get(root,"cover");
    if(v&&!yyjson_is_null(v)&&!ref_parse(v,&input))return false;
    return true;
}
int vr_bili_direct_scope_identity_draft(const char *body,size_t length,char task[37],char account[37],
    bool *has_account,bool *plain_error,vr_error *e){
    if(!task||!account||task[0]||account[0]||!has_account||!plain_error)return fail(e,501,"Bilibili scope identity output must be empty");
    *plain_error=false;yyjson_doc *d=NULL;vr_bili_direct_candidate c={0};bool force=false;text mode={"bilibili_predict",16U};
    int status=500;
    if(!body||!length||length>INPUT_LIMIT||!(d=yyjson_read(body,length,YYJSON_READ_NUMBER_AS_RAW))){
        *plain_error=true;status=fail(e,400,"Failed to parse the request body as JSON");goto done;
    }
    yyjson_val *root=yyjson_doc_get_root(d);
    if(!qualified(root,0)){status=fail(e,501,"Bilibili request exceeds qualified Value bounds");goto done;}
    if(!request_fields(root,&c,&force,&mode)){*plain_error=true;status=fail(e,422,"Failed to deserialize the JSON body into the target type");goto done;}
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
static int prepare_candidate_core(vr_db_pool *db,const vr_config *cfg,vr_publish_media_scope *scope,
    const char *body,size_t length,const atomic_bool *cancel,
    vr_bili_direct_candidate *c,bool *plain_error,vr_error *e){
    if(!c||!plain_error)return fail(e,500,"internal server error");
    memset(c,0,sizeof(*c));*plain_error=false;vr_error_clear(e);
#if !defined(VR_ENABLE_QUALIFIED_BILIBILI_PREPARE) || VR_ENABLE_QUALIFIED_BILIBILI_PREPARE != 1
    return fail(e,501,"Bilibili direct preparation is not enabled");
#endif
    if(!db||!cfg)return fail(e,500,"internal server error");
    yyjson_doc *d=NULL;char *meta=NULL;int status=500;bool force=false;text mode={"bilibili_predict",16U};
    if(!body||!length||length>INPUT_LIMIT||!(d=yyjson_read(body,length,YYJSON_READ_NUMBER_AS_RAW))){
        *plain_error=true;status=fail(e,400,"Failed to parse the request body as JSON");goto done;
    }
    yyjson_val *root=yyjson_doc_get_root(d);
    if(!qualified(root,0)){status=fail(e,501,"Bilibili request exceeds qualified Value bounds");goto done;}
    if(!request_fields(root,c,&force,&mode)){
        *plain_error=true;status=fail(e,422,"Failed to deserialize the JSON body into the target type");goto done;
    }
    if(!active(cancel)){status=fail(e,503,"Bilibili preparation canceled");goto done;}
    status=enabled(db,cfg,scope?c->platform_row_digest:NULL,e);if(status!=200)goto done;
    if(force){status=fail(e,409,"force_retry risks duplicate external archives; reconcile before retry");goto done;}
    if(!equals(mode,"meta")&&!equals(mode,"bilibili_predict")&&!equals(mode,"ai_summary")){
        status=fail(e,409,"unsupported Bilibili typeid_mode");goto done;
    }
    /* ArchiveMeta is a serde Value; normalize aliases/defaults/last-wins
     * BEFORE the original media business checks. Full typed DTO was already
     * deserialized above, including all typed part fields. */
    size_t meta_n=0;meta=yyjson_val_write(yyjson_obj_get(root,"meta"),0,&meta_n);
    if(!meta){status=fail(e,500,"internal server error");goto done;}
    status=vr_bili_prepared_meta(meta,meta_n,&c->archive_meta_json,e);if(status!=200)goto done;
    status=vr_bilibili_direct_media_plan(body,length,&c->media_plan_json,e);if(status!=200)goto done;
    if(!active(cancel)){status=fail(e,503,"Bilibili preparation canceled");goto done;}
    status=scope?vr_bili_prepared_credential_fingerprint_bound_draft(db,cfg,scope,c->task_id,c->has_account?c->account_id:NULL,&c->has_fingerprint,c->cookie_fingerprint,c->credential_row_digest,cancel,e):vr_bili_prepared_credential_fingerprint(db,cfg,c->has_account?c->account_id:NULL,&c->has_fingerprint,c->cookie_fingerprint,e);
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
    return prepare_candidate_core(db,cfg,NULL,body,length,cancel,c,plain_error,e);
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
    return prepare_candidate_core(db,cfg,scope,body,length,cancel,c,plain_error,e);
#endif
}
