#define _XOPEN_SOURCE 700
#include "videoroll/publish_all_prepare_draft.h"
#include "videoroll/publish_all_guard.h"
#include "videoroll/publish_media_locked_bridge_draft.h"
#include "videoroll/publish_prepared_admission.h"
#include "videoroll/bilibili_direct_prepare.h"
#include "videoroll/sau_direct_admission.h"
#include "videoroll/publish_meta.h"
#include "videoroll/task_read.h"
#include "videoroll/storage.h"
#include "videoroll/agent_verification.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "subtitle_request.h"
#include <yyjson.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define MAX (2U*1024U*1024U)
#define KMAX 1024U
static int fail(vr_error *e,int status,const char *s){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:status==409?VR_ERROR_CONFLICT:
      status==501||status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",s);return status;
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool env_true(const char *key){const char *v=getenv(key);return v&&!strcmp(v,"true");}
static bool mixed_enabled(void){return env_true("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY")&&env_true("VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH")&&env_true("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH");}
static const char *str(yyjson_val *v){return yyjson_is_str(v)&&strlen(yyjson_get_str(v))==yyjson_get_len(v)?yyjson_get_str(v):NULL;}
static yyjson_val *pick(yyjson_val *root,const char *map,const char *p,const char *fallback){
    yyjson_val *v=yyjson_obj_get(yyjson_obj_get(root,map),p);
    if(v)return v;v=yyjson_obj_get(root,fallback);return yyjson_is_null(v)?NULL:v;
}
static char *serialize(yyjson_val *v,size_t limit){
    size_t n=0;char *s=v?yyjson_val_write(v,0,&n):NULL;
    if(s&&n>limit){free(s);s=NULL;}return s;
}
static char *canonical(const char *s,vr_error *e){
    vr_json_document *d=NULL;char *result=NULL;size_t n=0;
    if(!s||strlen(s)>MAX||!vr_json_parse(s,strlen(s),MAX,&d,e)||!vr_json_write_canonical(d,MAX,&result,&n,e)){free(result);result=NULL;}
    vr_json_document_free(d);return result;
}
static bool digest(const char *s,char out[65]){
    unsigned char hash[32];if(!vr_crypto_sha256((const unsigned char*)s,strlen(s),hash))return false;
    for(size_t i=0;i<32U;i++)(void)snprintf(out+i*2U,3U,"%02x",hash[i]);return true;
}
static int visible(vr_db_pool *db,const char *task,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_query_params(db,"SELECT id FROM tasks t WHERE id=$1::uuid AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",1,&task,&r,e);
    int status=ok?(vr_db_result_rows(r)==1U?200:fail(e,404,"resource not found: V2 task not found")):500;
    vr_db_result_free(r);return status;
}
static int fast_replay(vr_db_pool *db,const char *task,const char *fp,const atomic_bool *cancel,
    bool *missing,char **response,vr_error *e){
    *missing=false;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;int status=500;
    if(!active(cancel))return fail(e,503,"publication preparation canceled");
    if(!vr_db_transaction_begin(db,&tx,e)||!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='5s'",0,NULL,&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",1,&task,&r,e)||
       vr_db_result_rows(r)!=1U)goto done;
    status=vr_publish_mixed_receipt_tx(tx,task,fp,cancel,response,missing,e);
    if(status==200){
        bool committed=vr_db_transaction_commit(tx,e);tx=NULL;if(!committed){free(*response);*response=NULL;status=500;}
    }
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return status;
}
static int shared_root(const vr_config *cfg,vr_error *e){
    if(!cfg->social_publish_allowed)return fail(e,503,"service unavailable: SAU publishing has not been explicitly enabled");
    if(!cfg->social_storage_root||!cfg->storage_root)return fail(e,503,"service unavailable: SAU shared media root not configured");
    char *a=realpath(cfg->storage_root,NULL),*b=realpath(cfg->social_storage_root,NULL);
    int status=!a||!b?fail(e,503,"service unavailable: SAU media root unavailable"):
       strcmp(a,b)?fail(e,409,"conflict: SAU and V2 media roots are not identical"):200;
    free(a);free(b);if(status!=200)return status;
    if(!cfg->social_publisher_url||!cfg->legacy_internal_secret||strlen(cfg->legacy_internal_secret)<16U)
       return fail(e,503,"service unavailable: SAU sidecar or HMAC secret not configured");
    return 200;
}
bool vr_publish_all_task_key_draft(const char *task,const char *key){
    /* Original storage::task_asset_key; B89 repeats exact key/row/media
     * proof inside the final transaction. */
    static const char *const native[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};
    static const char *const legacy[]={"raw","final","sub","work","log","meta","dub"};
    if(!key||strlen(key)>KMAX||!vr_storage_key_valid(key,strlen(key)))return false;
    bool v2=!strncmp(key,"v2/",3U);const char *s=key+(v2?3U:0U),*slash=strchr(s,'/');
    if(!slash)return v2;
    const char *const *dirs=v2?native:legacy;size_t n=v2?sizeof(native)/sizeof(*native):sizeof(legacy)/sizeof(*legacy);
    bool found=false;for(size_t i=0;i<n;i++)if(strlen(dirs[i])==(size_t)(slash-s)&&!memcmp(dirs[i],s,(size_t)(slash-s))){found=true;break;}
    if(!found)return v2;
    const char *owner=slash+1,*tail=strchr(owner,'/');unsigned char a[16],b[16];
    size_t len=tail?(size_t)(tail-owner):strlen(owner);
    if(!vr_agent_uuid_parse(owner,len,a))return v2;
    return vr_agent_uuid_parse(task,36,b)&&!memcmp(a,b,16)&&(v2||tail);
}
static int asset(vr_db_pool *db,const char *task,const char *kind,const char *chosen,char **key,vr_error *e){
    *key=NULL;if(chosen&&(!vr_storage_key_valid(chosen,strlen(chosen))||strlen(chosen)>KMAX))
        return fail(e,400,"invalid input: invalid storage key");
    const char *p[]={task,kind,chosen};vr_db_result *r=NULL;int status=500;
    if(!vr_db_query_params(db,"SELECT CASE WHEN octet_length(a.storage_key)<=1024 THEN a.storage_key END FROM assets a "
       "WHERE a.task_id=$1::uuid AND a.kind::text=$2 AND ($3::text IS NULL OR a.storage_key=$3) AND "
       "(a.storage_key NOT LIKE 'v2/%' OR EXISTS(SELECT 1 FROM storage_objects o WHERE o.storage_key=a.storage_key AND o.state='live')) "
       "ORDER BY a.created_at DESC,a.id DESC LIMIT 1",3,p,&r,e))goto done;
    if(!vr_db_result_rows(r)){char msg[128];(void)snprintf(msg,sizeof(msg),"resource not found: task %s asset missing for SAU publication",kind);status=fail(e,404,msg);goto done;}
    size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);
    if(!v||!n||n>KMAX||memchr(v,0,n)){status=fail(e,501,"publication asset key outside qualified bounds");goto done;}
    if(!vr_publish_all_task_key_draft(task,v)){status=fail(e,409,"conflict: SAU asset key does not match task");goto done;}
    *key=strndup(v,n);if(*key)status=200;
done:vr_db_result_free(r);return status;
}
static int social_enabled(vr_db_pool *db,const vr_config *cfg,const char *p,vr_error *e){
    if(!cfg->social_publish_allowed||!cfg->social_publisher_url||!cfg->social_storage_root||
       !cfg->legacy_internal_secret||strlen(cfg->legacy_internal_secret)<16U)return fail(e,409,"conflict: SAU target disabled");
    vr_db_result *r=NULL;int status=500;
    if(vr_db_query_params(db,"SELECT COALESCE((SELECT value_json->($1::text)='true'::jsonb FROM app_settings WHERE key='publish.platforms'),false)",1,&p,&r,e)){
        const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
        if(v)status=!strcmp(v,"t")?200:fail(e,409,"conflict: SAU target disabled");
    }
    vr_db_result_free(r);return status;
}
typedef struct {
    char account[37];const char *platform;char *meta,*options,*video,*cover;
    char fingerprint[65];
    vr_bili_direct_candidate c;yyjson_doc *media;char *parts;
    vr_bili_prepared_publish bili;vr_social_prepared_publish social;
} prep;
static void clear(prep *t){
    free(t->meta);free(t->options);free(t->video);free(t->cover);free(t->parts);yyjson_doc_free(t->media);vr_bili_direct_candidate_clear(&t->c);memset(t,0,sizeof(*t));
}
static int choose_target(yyjson_val *root,const char *p,bool mixed,prep *t,vr_error *e){
    t->platform=p;
    yyjson_val *account=pick(root,"account_ids",p,"account_id"),*meta=pick(root,"platform_meta",p,"meta");
    if(account&&!yyjson_is_null(account)){
        const char *s=str(account);
        if(!s||!vr_subtitle_uuid(s,strlen(s),t->account))
            return fail(e,400,mixed?"invalid input: invalid account UUID":"invalid input: SAU account_id must be a UUID");
    }else if(account)return fail(e,501,"account projection not qualified");
    yyjson_val *options=yyjson_obj_get(yyjson_obj_get(root,"platform_options"),p);
    if(!options||(!mixed&&yyjson_is_null(options)))t->options=strdup("{}");
    else if(yyjson_is_obj(options))t->options=serialize(options,16384U);
    if(!t->options)return fail(e,400,mixed?"invalid input: invalid platform options":"invalid input: SAU platform options must be JSON object <=16 KiB");
    if(meta)t->meta=serialize(meta,MAX);
    if(meta&&!t->meta)return fail(e,501,"publication metadata projection outside budget");
    if(strcmp(p,"bilibili")){
        if(!mixed&&!*t->account)return fail(e,400,"invalid input: invalid SAU manual publish fields");
        if(!mixed&&(!meta||yyjson_is_null(meta)))return fail(e,400,"invalid input: SAU publication requires explicit platform metadata");
        if(!mixed&&(!yyjson_is_obj(meta)||!yyjson_obj_size(meta)||strlen(t->meta)>65536U))
            return fail(e,400,"invalid input: SAU metadata must be a nonempty JSON object <=64 KiB");
    }
    return 200;
}
static bool add_ref(yyjson_mut_doc *d,yyjson_mut_val *root,const char *name,const char *key){
    if(!key)return yyjson_mut_obj_add_null(d,root,name);
    yyjson_mut_val *v=yyjson_mut_obj(d);return v&&yyjson_mut_obj_add_str(d,v,"type","storage")&&
       yyjson_mut_obj_add_strcpy(d,v,"key",key)&&yyjson_mut_obj_add_val(d,root,name,v);
}
static char *bili_request(const char *task,const prep *t,const char *video,const char *cover,
    const char *meta,const char *mode,yyjson_val *parts){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_doc *m=meta?yyjson_read(meta,strlen(meta),0):NULL;char *out=NULL;
    yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL;
    if(!root||!m||!yyjson_mut_obj_add_strcpy(d,root,"task_id",task)||
       !(*t->account?yyjson_mut_obj_add_strcpy(d,root,"account_id",t->account):yyjson_mut_obj_add_null(d,root,"account_id"))||
       !add_ref(d,root,"video",video)||!add_ref(d,root,"cover",cover)||
       !yyjson_mut_obj_add_val(d,root,"video_parts",parts&&!yyjson_is_null(parts)?yyjson_val_mut_copy(d,parts):yyjson_mut_arr(d))||
       !yyjson_mut_obj_add_val(d,root,"meta",yyjson_val_mut_copy(d,yyjson_doc_get_root(m)))||
       !yyjson_mut_obj_add_strcpy(d,root,"typeid_mode",mode))goto done;
    yyjson_mut_doc_set_root(d,root);out=yyjson_mut_write(d,0,NULL);
done:yyjson_doc_free(m);yyjson_mut_doc_free(d);return out;
}
static bool field_is(yyjson_val *o,const char *name,const char *expected){
    const char *s=str(yyjson_obj_get(o,name));return s&&!strcmp(s,expected);
}
static bool bili_projection(prep *t,const vr_config *cfg,const char *task,const char *video,const char *cover){
    const vr_bili_direct_candidate *c=&t->c;vr_bili_prepared_publish *out=&t->bili;
    if(strcmp(c->task_id,task)||c->has_batch||c->has_account!=(*t->account!=0)||c->has_fingerprint!=c->has_account||
       (c->has_account&&strcmp(c->account_id,t->account))||!c->archive_meta_json||!c->media_plan_json||strlen(c->media_plan_json)>MAX)return false;
    t->media=yyjson_read(c->media_plan_json,strlen(c->media_plan_json),0);
    yyjson_val *root=t->media?yyjson_doc_get_root(t->media):NULL,*v=yyjson_obj_get(root,"video"),*parts=yyjson_obj_get(root,"parts"),*original=yyjson_obj_get(root,"video_parts"),*cv=yyjson_obj_get(root,"cover_key");
    if(!yyjson_is_obj(root)||!field_is(v,"type","storage")||!field_is(v,"key",video)||
       !yyjson_is_arr(parts)||!yyjson_is_arr(original)||!cv)return false;
    if(cover?!yyjson_equals_str(cv,cover):!yyjson_is_null(cv))return false;
    size_t count=yyjson_arr_size(parts);if((count!=1U&&count!=2U)||yyjson_arr_size(original)!=(count==1U?0U:2U))return false;
    out->task_id=task;out->account_id=*t->account?t->account:NULL;out->storage_root=cfg->storage_root;
    out->video_key=video;out->cover_key=cover;out->typeid_mode=str(yyjson_obj_get(root,"typeid_mode"));
    out->archive_meta_json=c->archive_meta_json;out->cookie_fingerprint=c->has_fingerprint?c->cookie_fingerprint:NULL;
    if(!out->typeid_mode)return false;
    out->part_count=count;
    for(size_t i=0;i<count;++i){
        yyjson_val *part=yyjson_arr_get(parts,i);
        if(!field_is(part,"kind",i?"video_dubbed":"video_final"))return false;
        out->parts[i].key=str(yyjson_obj_get(part,"key"));out->parts[i].title=str(yyjson_obj_get(part,"title"));
        if(!out->parts[i].key||!out->parts[i].title)return false;
        if(count==2U){yyjson_val *o=yyjson_arr_get(original,i),*r=yyjson_obj_get(o,"video");
            if(!field_is(r,"type","storage")||!field_is(r,"key",out->parts[i].key)||!field_is(o,"title",out->parts[i].title))return false;}
    }
    if(strcmp(out->parts[0].key,video)||(count==1U&&*out->parts[0].title)||
       (count==2U&&(!*out->parts[0].title||!*out->parts[1].title||!strcmp(out->parts[0].key,out->parts[1].key))))return false;
    t->parts=serialize(original,MAX);out->video_parts_json=t->parts;return t->parts!=NULL;
}
static int prepare_bili(vr_db_pool *db,const vr_config *cfg,const char *task,yyjson_val *root,prep *t,
    const char *video,const char *cover,bool automatic,const vr_publish_all_proof_adapters *ops,const atomic_bool *cancel,vr_error *e){
    vr_json_payload saved={0};char *normalized=NULL,*a=NULL,*b=NULL,*request=NULL;int status=500;bool plain=false;
    yyjson_doc *opts=NULL;
    vr_task_read_status read=vr_task_publish_meta_json(db,cfg->storage_root,task,&saved,e);
    if(read!=VR_TASK_READ_OK&&read!=VR_TASK_READ_ITEM_NOT_FOUND){status=fail(e,501,"Bilibili saved metadata proof unavailable");goto done;}
    if(t->meta&&!vr_publish_meta_normalize_json(t->meta,strlen(t->meta),&normalized,e)){status=400;goto done;}
    if(!automatic&&saved.data&&normalized){
        a=canonical(saved.data,e);b=canonical(normalized,e);
        if(!a||!b){status=501;goto done;}
        if(strcmp(a,b)){status=fail(e,409,"conflict: save changed Bilibili draft first");goto done;}
    }
    const char *meta=automatic?(normalized?normalized:saved.data):(saved.data?saved.data:normalized);
    if(!meta){status=fail(e,400,"invalid input: Bilibili metadata missing");goto done;}
    opts=yyjson_read(t->options,strlen(t->options),0);if(!opts)goto done;
    yyjson_val *o=yyjson_doc_get_root(opts),*mode=yyjson_obj_get(o,"typeid_mode");
    if(yyjson_obj_size(o)>(mode?1U:0U)){status=fail(e,400,"invalid input: unsupported Bilibili option");goto done;}
    yyjson_val *outer_mode=yyjson_obj_get(root,"typeid_mode");
    const char *mode_text=mode?str(mode):str(outer_mode);
    if(!mode&&!mode_text&&!yyjson_is_null(outer_mode)){status=fail(e,501,"Bilibili typeid mode projection not qualified");goto done;}
    if(mode&&!mode_text){status=fail(e,400,"invalid input: typeid_mode must be a string");goto done;}
    if(!mode_text)mode_text="meta";
    request=bili_request(task,t,video,cover,meta,mode_text,yyjson_obj_get(root,"video_parts"));if(!request)goto done;
    status=vr_bili_direct_prepare_candidate(db,cfg,request,strlen(request),cancel,&t->c,&plain,e);if(status!=200)goto done;
    if(!bili_projection(t,cfg,task,video,cover)){status=fail(e,501,"Bilibili mixed candidate projection not qualified");goto done;}
    status=vr_publish_review_ensure_approved(db,cfg->storage_root,task,t->c.archive_meta_json,cancel,ops->bili_review_transport,ops->context,e);
done:free(saved.data);free(normalized);free(a);free(b);free(request);yyjson_doc_free(opts);return status;
}

static int parent_social(vr_db_pool *db,const char *task,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_query_params(db,"SELECT source_license::text<>'unknown' AND status::text<>'canceled' FROM tasks WHERE id=$1::uuid",1,&task,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    int status=!v?500:strcmp(v,"t")?fail(e,409,"conflict: SAU publication requires authorized and active source"):200;
    vr_db_result_free(r);return status;
}
static bool social_digest(const char *task_unused,const prep *t,vr_error *e,char fp[65]){
    (void)task_unused;
    yyjson_doc *meta=yyjson_read(t->meta,strlen(t->meta),0),*opts=yyjson_read(t->options,strlen(t->options),0);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;bool ok=false;
    char *raw=NULL,*sorted=NULL;
    if(!meta||!opts||!o||!yyjson_mut_obj_add_strcpy(d,o,"account",t->account)||!yyjson_mut_obj_add_strcpy(d,o,"platform",t->platform)||
       !yyjson_mut_obj_add_strcpy(d,o,"video",t->video)||
       !(t->cover?yyjson_mut_obj_add_strcpy(d,o,"cover",t->cover):yyjson_mut_obj_add_null(d,o,"cover"))||
       !yyjson_mut_obj_add_val(d,o,"meta",yyjson_val_mut_copy(d,yyjson_doc_get_root(meta)))||
       !yyjson_mut_obj_add_val(d,o,"options",yyjson_val_mut_copy(d,yyjson_doc_get_root(opts))))goto done;
    yyjson_mut_doc_set_root(d,o);raw=yyjson_mut_write(d,0,NULL);sorted=canonical(raw,e);
    ok=sorted&&digest(sorted,fp);
done:free(raw);free(sorted);yyjson_doc_free(meta);yyjson_doc_free(opts);yyjson_mut_doc_free(d);return ok;
}
static int prepare_social(vr_db_pool *db,const vr_config *cfg,const char *task,yyjson_val *root,prep *t,
    bool mixed,bool locked,const vr_publish_all_proof_adapters *ops,const atomic_bool *cancel,vr_error *e){
    int status;
    if(!mixed){status=parent_social(db,task,e);if(status!=200)return status;}
    status=social_enabled(db,cfg,t->platform,e);if(status!=200)return status;
    if(mixed){
        if(!*t->account)return fail(e,400,"invalid input: explicit SAU account required");
        if(!t->meta)return fail(e,400,"invalid input: explicit SAU metadata required");
        char *normalized=NULL;
        status=vr_sau_normalize_meta_prepared(t->platform,t->meta,strlen(t->meta),&normalized,e);
        if(status!=200)return status;
        free(t->meta);t->meta=normalized;
        /* Original mixed path reviews per-platform normalized metadata,
         * then B89 checks native accounts/media/parent under final locks. */
        return ops->social_review(ops->context,db,cfg,task,t->meta,cancel,e);
    }
    status=shared_root(cfg,e);if(status!=200)return status;
    status=ops->social_account(ops->context,cfg,t->platform,t->account,cancel,e);if(status!=200)return status;
    status=ops->social_review(ops->context,db,cfg,task,t->meta,cancel,e);if(status!=200)return status;
    yyjson_val *vv=yyjson_obj_get(root,"video_key"),*cv=yyjson_obj_get(root,"cover_key");
    const char *video=str(vv),*cover=str(cv);
    if((!video&&!yyjson_is_null(vv))||(!cover&&!yyjson_is_null(cv)))return fail(e,501,"publication key projection not qualified");
    status=asset(db,task,"video_final",video,&t->video,e);if(status!=200)return status;
    if(cover){status=asset(db,task,"cover_image",cover,&t->cover,e);if(status!=200)return status;}
    status=ops->media_probe(locked?ops->media_context:ops->context,cfg,task,t->video,t->cover,false,cancel,e);if(status!=200)return status;
    if(!social_digest(task,t,e,t->fingerprint))return fail(e,501,"SAU canonical fingerprint not qualified");
    t->social=(vr_social_prepared_publish){task,t->platform,t->account,t->video,t->cover,t->meta,t->options,cfg->storage_root,t->fingerprint};
    return 200;
}
typedef struct {
    const vr_publish_all_proof_adapters *ops;vr_db_pool *db;const vr_config *cfg;
    vr_publish_auto_locked_recheck upstream;
    void *upstream_context;
} locked_bridge;
static int locked_bridge_check(void *opaque,vr_db_transaction *tx,const vr_mixed_prepared_publish *mixed,
    const vr_social_prepared_publish *social,const vr_publish_auto_parent *parent,const atomic_bool *cancel,vr_error *e){
    const locked_bridge *b=opaque;
    if(!b||!b->ops||!b->ops->media_locked||!b->ops->media_context||!tx||!active(cancel))
        return fail(e,501,"publication locked media proof not qualified");
    if(parent){
        if(!mixed||social||!b->upstream)return fail(e,501,"automatic locked upstream proof not qualified");
        int status=b->upstream(b->upstream_context,tx,parent,cancel,e);if(status!=200)return status;
    }
    return b->ops->media_locked(b->ops->media_context,tx,mixed,social,parent,cancel,e);
}
int vr_publish_locked_context_valid_draft(vr_publish_locked_check check,void *opaque,const char *task,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1
    return fail(e,501,"publication locked preparation context not qualified");
#endif
    const locked_bridge *b=opaque;
    if(check!=locked_bridge_check||!b||!b->ops||!task)return fail(e,501,"publication locked preparation context not qualified");
    return vr_publish_media_locked_runtime_verify_draft(b->ops,b->db,b->cfg,task,cancel,e);
}
static int independent(vr_db_pool *db,const vr_config *cfg,const char *task,yyjson_val *root,
    const vr_publish_all_proof_adapters *ops,locked_bridge *locked,const atomic_bool *cancel,char **response,vr_error *e){
    yyjson_val *platforms=yyjson_obj_get(root,"platforms");size_t n=yyjson_arr_size(platforms),accepted=0,published=0;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL,*result=d?yyjson_mut_obj(d):NULL,*errors=d?yyjson_mut_obj(d):NULL;
    int status=500;
    if(!o||!result||!errors)goto done;
    for(size_t i=0;i<n;++i){
        prep t={0};vr_error inner={0};char *one=NULL;yyjson_doc *receipt=NULL;const char *p=str(yyjson_arr_get(platforms,i));bool ok=false;
        if(!p||!active(cancel)){status=503;goto item_done;}
        int sc=choose_target(root,p,false,&t,&inner);if(sc==200)sc=prepare_social(db,cfg,task,root,&t,false,locked!=NULL,ops,cancel,&inner);
        /* Ordinary business refusals belong to this target; local or
         * unqualified proof failures stop without fabricating a result.
         * Prior committed targets remain durable, never roll them back. */
        if(sc!=200&&sc!=400&&sc!=404&&sc!=409){status=sc;*e=inner;goto item_done;}
        vr_social_prepared_outcome target={p,sc==200?&t.social:NULL,sc==200?NULL:inner.message};
        sc=locked?vr_social_publish_all_prepared_locked_draft(db,&target,1U,locked_bridge_check,locked,cancel,&one,&inner):vr_social_publish_all_prepared(db,&target,1U,cancel,&one,&inner);
        if(sc!=200){status=sc;*e=inner;goto item_done;}
        receipt=one?yyjson_read(one,strlen(one),0):NULL;
        yyjson_val *r=receipt?yyjson_doc_get_root(receipt):NULL,*rv=yyjson_obj_get(yyjson_obj_get(r,"results"),p),*err=yyjson_obj_get(yyjson_obj_get(r,"errors"),p);
        if(!yyjson_is_obj(r)||(!rv&&!err)||!yyjson_is_uint(yyjson_obj_get(r,"ok_count")))goto item_done;
        uint64_t count=yyjson_get_uint(yyjson_obj_get(r,"ok_count"));if(count>1U)goto item_done;
        if(rv&&!yyjson_mut_obj_add_val(d,result,p,yyjson_val_mut_copy(d,rv)))goto item_done;
        if(err&&!yyjson_mut_obj_add_val(d,errors,p,yyjson_val_mut_copy(d,err)))goto item_done;
        accepted+=(size_t)count;if(yyjson_is_true(yyjson_obj_get(r,"all_published")))++published;
        ok=true;
item_done:
        yyjson_doc_free(receipt);free(one);clear(&t);if(!ok)goto done;
    }
    size_t err=yyjson_mut_obj_size(errors);
    if(!yyjson_mut_obj_add_null(d,o,"batch_id")||!yyjson_mut_obj_add_val(d,o,"results",result)||!yyjson_mut_obj_add_val(d,o,"errors",errors)||
       !yyjson_mut_obj_add_uint(d,o,"platform_count",n)||!yyjson_mut_obj_add_uint(d,o,"ok_count",accepted)||!yyjson_mut_obj_add_uint(d,o,"error_count",err)||
       !yyjson_mut_obj_add_bool(d,o,"all_accepted",accepted==n&&err==0)||!yyjson_mut_obj_add_bool(d,o,"has_any_accepted",accepted>0)||
       !yyjson_mut_obj_add_bool(d,o,"all_published",published==n&&err==0)||!yyjson_mut_obj_add_bool(d,o,"all_succeeded",published==n&&err==0))goto done;
    yyjson_mut_doc_set_root(d,o);size_t length=0;*response=yyjson_mut_write(d,0,&length);
    if(*response&&length<=MAX)status=200;
done:yyjson_mut_doc_free(d);if(status!=200){free(*response);*response=NULL;}return status;
}
static int prepare_core(vr_db_pool *db,const vr_config *cfg,const char *task,const char *body,size_t length,
    const vr_publish_auto_parent *parent,const vr_publish_all_proof_adapters *ops,vr_publish_auto_recheck recheck,void *recheck_context,
    locked_bridge *locked,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response)return fail(e,500,"internal server error");*response=NULL;
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_ALL_PREPARATION) || VR_ENABLE_QUALIFIED_PUBLISH_ALL_PREPARATION != 1
    return fail(e,501,"publish_all preparation bridge is not qualified");
#endif
    if(!db||!cfg||!task)return fail(e,500,"internal server error");
    if(parent&&(!parent->task_id||strcmp(parent->task_id,task)||!recheck))return fail(e,501,"automatic publication upstream proof not qualified");
    char uuid[37];if(!vr_subtitle_uuid(task,strlen(task),uuid)||strcmp(uuid,task))return fail(e,400,"invalid input: invalid task UUID");
    if(!active(cancel))return fail(e,503,"publication preparation canceled");
    char *normalized=NULL,fp[65],*video=NULL,*cover=NULL;yyjson_doc *doc=NULL;prep targets[4]={0};
    bool mixed=mixed_enabled(),has_bili=false,missing=false;int status;
    status=vr_publish_all_decode_draft(body,length,&normalized,fp,e);if(status!=200)goto done;
    status=visible(db,task,e);if(status!=200)goto done;
    status=parent?vr_publish_all_targets_auto_draft(normalized,mixed,e):vr_publish_all_targets_draft(normalized,mixed,&has_bili,e);if(status!=200)goto done;
    doc=yyjson_read(normalized,strlen(normalized),0);if(!doc){status=500;goto done;}
    yyjson_val *root=yyjson_doc_get_root(doc);
    if(!mixed){
        if(!ops||!ops->media_probe||!ops->social_account||!ops->social_review){status=fail(e,501,"publication proof adapters not qualified");goto done;}
        status=independent(db,cfg,task,root,ops,locked,cancel,response,e);goto done;
    }
    /* Original replay comes before shared root, media, metadata/review
     * or account lookup and works after retention/credential rotation. */
    if(!parent){
        status=fast_replay(db,task,fp,cancel,&missing,response,e);
        if(status==200||!missing)goto done;
    }
    if(!ops||!ops->media_probe||!ops->social_review){status=fail(e,501,"publication proof adapters not qualified");goto done;}
    status=shared_root(cfg,e);if(status!=200)goto done;
    const char *chosen_video=str(yyjson_obj_get(root,"video_key")),*chosen_cover=str(yyjson_obj_get(root,"cover_key"));
    if((!chosen_video&&!yyjson_is_null(yyjson_obj_get(root,"video_key")))||(!chosen_cover&&!yyjson_is_null(yyjson_obj_get(root,"cover_key")))){
        status=fail(e,501,"publication key projection not qualified");goto done;
    }
    status=asset(db,task,"video_final",chosen_video,&video,e);if(status!=200)goto done;
    if(chosen_cover){status=asset(db,task,"cover_image",chosen_cover,&cover,e);if(status!=200)goto done;}
    status=ops->media_probe(locked?ops->media_context:ops->context,cfg,task,video,cover,true,cancel,e);if(status!=200)goto done;
    yyjson_val *platforms=yyjson_obj_get(root,"platforms");size_t n=yyjson_arr_size(platforms);
    vr_mixed_prepared_publish prepared={.task_id=task,.storage_root=cfg->storage_root,.video_key=video,.cover_key=cover,.fingerprint=fp,.target_count=n};
    for(size_t i=0;i<n;++i){
        if(!active(cancel)){status=fail(e,503,"publication preparation canceled");goto done;}
        const char *p=str(yyjson_arr_get(platforms,i));if(!p){status=501;goto done;}
        prep *t=&targets[i];status=choose_target(root,p,true,t,e);if(status!=200)goto done;
        if(!strcmp(p,"bilibili"))status=prepare_bili(db,cfg,task,root,t,video,cover,parent!=NULL,ops,cancel,e);
        else status=prepare_social(db,cfg,task,root,t,true,locked!=NULL,ops,cancel,e);
        if(status!=200)goto done;
        if(locked&&!strcmp(p,"bilibili")){
            /* Final key was already probed; P2 is original nonempty part
             * proof, never execute ffprobe for a second unsupported path. */
            for(size_t j=0;j<t->bili.part_count;j++){
                const char *key=t->bili.parts[j].key;
                status=ops->media_stage(ops->media_context,task,j?VR_PUBLISH_MEDIA_DUB:VR_PUBLISH_MEDIA_FINAL,key,NULL,0,cancel,e);
                if(status!=200)goto done;
            }
            if(t->bili.cover_key){
                status=ops->media_stage(ops->media_context,task,VR_PUBLISH_MEDIA_COVER,t->bili.cover_key,NULL,0,cancel,e);
                if(status!=200)goto done;
            }
        }
        prepared.targets[i]=(vr_mixed_prepared_target){p,*t->account?t->account:NULL,t->meta,t->options,!strcmp(p,"bilibili")?&t->bili:NULL};
    }
    if(!active(cancel)){status=fail(e,503,"publication preparation canceled");goto done;}
    /* B89 repeats replay under lock, then all target/account/asset and
     * original file/ledger proof before atomic mixed intent commit. */
    if(parent){
        status=recheck(recheck_context,parent,cancel,e);if(status!=200)goto done;
        status=locked?vr_mixed_publish_prepared_locked_draft(db,&prepared,parent,locked_bridge_check,locked,cancel,response,e):vr_mixed_publish_prepared_auto(db,&prepared,parent,cancel,response,e);
    }else status=locked?vr_mixed_publish_prepared_locked_draft(db,&prepared,NULL,locked_bridge_check,locked,cancel,response,e):vr_mixed_publish_prepared(db,&prepared,cancel,response,e);
done:
    for(size_t i=0;i<4U;++i)clear(&targets[i]);free(normalized);free(video);free(cover);yyjson_doc_free(doc);
    if(status!=200){free(*response);*response=NULL;}return status;
}

int vr_publish_all_prepare_draft(vr_db_pool *db,const vr_config *cfg,const char *task,const char *body,size_t length,
    const vr_publish_all_proof_adapters *ops,const atomic_bool *cancel,char **response,vr_error *e){
    return prepare_core(db,cfg,task,body,length,NULL,ops,NULL,NULL,NULL,cancel,response,e);
}
int vr_publish_all_prepare_auto_draft(vr_db_pool *db,const vr_config *cfg,const vr_publish_auto_parent *parent,
    const char *body,size_t length,const vr_publish_all_proof_adapters *ops,vr_publish_auto_recheck recheck,void *context,
    const atomic_bool *cancel,char **response,vr_error *e){
    if(!response)return fail(e,500,"internal server error");*response=NULL;
#if ((!defined(VR_ENABLE_QUALIFIED_EXPLICIT_AFTER_RENDER_PUBLICATION) || VR_ENABLE_QUALIFIED_EXPLICIT_AFTER_RENDER_PUBLICATION != 1) && (!defined(VR_ENABLE_QUALIFIED_DYNAMIC_PROFILE_PUBLICATION) || VR_ENABLE_QUALIFIED_DYNAMIC_PROFILE_PUBLICATION != 1)) || !defined(VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION) || VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION != 1
    return fail(e,501,"automatic after_render upstream admission is not enabled");
#endif
    if(!parent||!recheck)return fail(e,501,"automatic publication upstream proof not qualified");
    return prepare_core(db,cfg,parent->task_id,body,length,parent,ops,recheck,context,NULL,cancel,response,e);
}

int vr_publish_all_prepare_locked_draft(vr_db_pool *db,const vr_config *cfg,const char *task,
    const char *body,size_t length,const vr_publish_all_proof_adapters *ops,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||*response)return fail(e,501,"publication locked output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1
    return fail(e,501,"publication locked preparation not qualified");
#endif
    int authority=vr_publish_media_locked_runtime_verify_draft(ops,db,cfg,task,cancel,e);if(authority!=200)return authority;
    locked_bridge b={ops,db,cfg,NULL,NULL};
    return prepare_core(db,cfg,task,body,length,NULL,ops,NULL,NULL,&b,cancel,response,e);
}
int vr_publish_all_prepare_auto_locked_draft(vr_db_pool *db,const vr_config *cfg,const vr_publish_auto_parent *parent,
    const char *body,size_t length,const vr_publish_all_proof_adapters *ops,vr_publish_auto_recheck recheck,
    vr_publish_auto_locked_recheck upstream,void *context,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response||*response)return fail(e,501,"publication locked output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1 || !defined(VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION) || VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION != 1
    return fail(e,501,"automatic locked preparation not qualified");
#endif
    if(!parent||!recheck||!upstream)return fail(e,501,"automatic locked upstream proof not qualified");
    int authority=vr_publish_media_locked_runtime_verify_draft(ops,db,cfg,parent->task_id,cancel,e);if(authority!=200)return authority;
    locked_bridge b={ops,db,cfg,upstream,context};
    return prepare_core(db,cfg,parent->task_id,body,length,parent,ops,recheck,context,&b,cancel,response,e);
}
