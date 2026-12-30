#define _POSIX_C_SOURCE 200809L
#include "videoroll/publish_all_guard.h"
#include "publish_all_v1.h"
#include "videoroll/manual_publish_guard.h"
#include "videoroll/json.h"
#include "videoroll/crypto.h"
#include <yyjson.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define LIMIT (2U*1024U*1024U)
#define TARGET_LIMIT 64U
#define KEY_LIMIT 512U
typedef enum {ACCOUNT,PLATFORMS,ACCOUNTS,VIDEO,PARTS,COVER,MODE,META,METAS,OPTIONS,SKIP,FORCE,FRESH,FIELDS} field;
static const char *const names[FIELDS]={"account_id","platforms","account_ids","video_key","video_parts","cover_key","typeid_mode","meta","platform_meta","platform_options","skip_review","force_retry","fresh_batch"};
static const char *const platforms[]={"bilibili","douyin","xiaohongshu","kuaishou"};
static bool depth_ok(const char *s,size_t n){
    unsigned d=0;bool q=false,e=false;
    for(size_t i=0;i<n;i++){char c=s[i];if(q){if(e)e=false;else if(c=='\\')e=true;else if(c=='"')q=false;}
        else if(c=='"')q=true;else if(c=='{'||c=='['){if(++d>127)return false;}else if(c=='}'||c==']'){if(!d)return false;--d;}}
    return !q&&!d;
}
static int fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:
      status==409?VR_ERROR_CONFLICT:status==501?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);return status;
}
static bool present(yyjson_val *v){return v&&!yyjson_is_null(v);}
static int platform(yyjson_val *v){for(int i=0;i<4;i++)if(yyjson_equals_str(v,platforms[i]))return i;return -1;}
static bool env_true(const char *key){const char *v=getenv(key);return v&&!strcmp(v,"true");}
static bool mixed_enabled(void){return env_true("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY")&&env_true("VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH")&&env_true("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH");}
static bool q(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){return vr_db_transaction_query(tx,sql,n,p,r,e);}
static bool exec(vr_db_transaction *tx,const char *sql,vr_error *e){vr_db_result *r=NULL;bool ok=q(tx,sql,0,NULL,&r,e);vr_db_result_free(r);return ok;}
static bool col(vr_db_result *r,size_t row,size_t colnum,const char *s){
    size_t n=0;const char *v=vr_db_result_value(r,row,colnum,&n);return v&&n==strlen(s)&&!memcmp(v,s,n);}
static bool fields(yyjson_val *root,yyjson_val *out[FIELDS]){
    size_t i,max;yyjson_val *k,*v;
    if(yyjson_is_obj(root)){
        yyjson_obj_foreach(root,i,max,k,v){
            bool found=false;
            for(size_t j=0;j<FIELDS;j++)if(yyjson_equals_str(k,names[j])){
                if(out[j])return false;
                out[j]=v;found=true;break;}
            if(!found)return false;
        }
    }else if(yyjson_is_arr(root)){
        /* Serde derive requires the first eight positional entries
         * (even Options); the five trailing serde(default) fields may
         * be omitted. Extra entries are syntax errors after validation. */
        size_t n=yyjson_arr_size(root);
        if(n<METAS)return false;
        if(n>FIELDS)n=FIELDS;
        for(size_t j=0;j<n;j++)out[j]=yyjson_arr_get(root,j);
    }else return false;
    const field strings[]={ACCOUNT,VIDEO,COVER,MODE},maps[]={ACCOUNTS,METAS,OPTIONS};
    for(size_t j=0;j<sizeof(strings)/sizeof(strings[0]);j++)if(present(out[strings[j]])&&!yyjson_is_str(out[strings[j]]))return false;
    if(present(out[PARTS])&&!yyjson_is_arr(out[PARTS]))return false;
    if(present(out[PLATFORMS])){
        if(!yyjson_is_arr(out[PLATFORMS]))return false;
        yyjson_arr_foreach(out[PLATFORMS],i,max,v){if(!yyjson_is_str(v))return false;}
    }
    for(size_t j=0;j<sizeof(maps)/sizeof(maps[0]);j++)if(out[maps[j]]&&!yyjson_is_obj(out[maps[j]]))return false;
    yyjson_obj_foreach(out[ACCOUNTS],i,max,k,v){if(!yyjson_is_str(v))return false;}
    for(size_t j=SKIP;j<=FRESH;j++)if(out[j]&&!yyjson_is_bool(out[j]))return false;
    return true;
}
static char *canonical_request(yyjson_val *const vals[FIELDS],vr_error *err){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);char *raw=NULL,*out=NULL;size_t n=0,l=0;
    if(!d)return NULL;
    yyjson_mut_val *r=yyjson_mut_obj(d);if(!r)goto done;
    for(size_t i=0;i<FIELDS;i++){
        yyjson_mut_val *v=vals[i]?yyjson_val_mut_copy(d,vals[i]):
            (i==ACCOUNTS||i==METAS||i==OPTIONS)?yyjson_mut_obj(d):i>=SKIP?yyjson_mut_bool(d,false):yyjson_mut_null(d);
        if(!v||!yyjson_mut_obj_add_val(d,r,names[i],v))goto done;
    }
    yyjson_mut_doc_set_root(d,r);raw=yyjson_mut_write(d,0,&n);
    if(raw)vr_json_canonicalize_serde(raw,n,LIMIT,&out,&l,err);
done:free(raw);yyjson_mut_doc_free(d);return out;
}
/* Independent SAU delivery still uses integer-only canonicalization. Mixed
 * publication retains raw numbers through typed projection. Both paths must
 * reject serde_json's reserved RawValue map representation. */
static bool supported_values(yyjson_val *v,bool mixed){
    if(!mixed&&yyjson_is_real(v))return false;
    size_t i,max;yyjson_val *k,*item;
    yyjson_arr_foreach(v,i,max,item){if(!supported_values(item,mixed))return false;}
    yyjson_obj_foreach(v,i,max,k,item){if(yyjson_equals_str(k,"$serde_json::private::RawValue")||!supported_values(item,mixed))return false;}
    return true;
}
static bool negative_zero(const char *s,size_t n){
    bool quote=false,escape=false;
    for(size_t i=0;i<n;i++){char c=s[i];
        if(quote){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='-'&&i+1U<n&&s[i+1U]=='0')return true;
    }
    return false;
}
bool vr_publish_mixed_value_qualified(const char *s,size_t n){
    if(!s||!n||n>LIMIT||!depth_ok(s,n)||negative_zero(s,n))return false;
    yyjson_doc *doc=yyjson_read(s,n,0);
    if(!doc)return false;
    bool ok=supported_values(yyjson_doc_get_root(doc),false);yyjson_doc_free(doc);return ok;
}
static bool fingerprint(const char *s,char out[65]){
    unsigned char h[32];if(!vr_crypto_sha256((const unsigned char*)s,strlen(s),h))return false;
    for(size_t i=0;i<32;i++)snprintf(out+i*2,3,"%02x",h[i]);
    return true;
}
static int project_request(yyjson_doc *input,yyjson_val *const values[FIELDS],
                           char **canonical,char fp[65],vr_error *e){
    if(!supported_values(yyjson_doc_get_root(input),true))
        return fail(e,501,"publish_all contains an unsupported raw value");
    vr_error_clear(e);
    *canonical=canonical_request(values,e);
    if(!*canonical&&e&&e->code==VR_ERROR_INVALID_ARGUMENT)
        return fail(e,400,"Failed to parse the request body as JSON");
    if(!*canonical||!fingerprint(*canonical,fp))return fail(e,500,"internal server error");
    return 200;
}
static bool bypass(yyjson_val *const v[FIELDS]){return yyjson_get_bool(v[SKIP])||yyjson_get_bool(v[FORCE])||yyjson_get_bool(v[FRESH]);}
static int target_preflight(yyjson_val *const v[FIELDS],bool mixed,bool bili,bool automatic,vr_error *e){
    if(mixed&&!present(v[PLATFORMS]))return fail(e,400,"invalid input: explicit platforms required");
    if(!bili&&(bypass(v)||present(v[PARTS])||present(v[MODE])))return fail(e,400,"invalid input: multi-platform V2 SAU does not support review bypass, forced retry, fresh batch or video_parts");
    if(!present(v[PLATFORMS]))return fail(e,400,"invalid input: publish_all requires an explicit platform list; no hidden targets are selected");
    size_t n=yyjson_arr_size(v[PLATFORMS]);
    if(!bili&&(n<1||n>3))return fail(e,400,"invalid input: publish_all requires 1–3 SAU platforms");
    if(bili&&(n<(automatic?1U:2U)||n>4||bypass(v)))return fail(e,400,"invalid input: native publication requires explicit targets without bypass or forced retry");
    unsigned seen=0;size_t i,max;yyjson_val *p,*k,*value;
    yyjson_arr_foreach(v[PLATFORMS],i,max,p){
        int j=platform(p);
        if(j<0)return fail(e,400,"invalid input: unsupported SAU publish platform");
        if(seen&(1U<<j))return fail(e,400,bili?"invalid input: duplicate platform":"invalid input: duplicate publish_all target");
        seen|=1U<<j;
    }
    const field maps[]={ACCOUNTS,METAS,OPTIONS};
    for(size_t j=0;j<sizeof(maps)/sizeof(maps[0]);j++)yyjson_obj_foreach(v[maps[j]],i,max,k,value){
        int bit=platform(k);if(bit<0||!(seen&(1U<<bit)))return fail(e,400,bili?"invalid input: options for unrequested platform":"invalid input: publish_all has settings for an unrequested platform");
    }
    return 200;
}
static bool write_result(yyjson_mut_doc *d,yyjson_mut_val *batch,yyjson_mut_val *results,yyjson_mut_val *errors,
    size_t n,size_t ok,size_t published,char **response){
    yyjson_mut_val *r=yyjson_mut_obj(d);
    if(!r||!batch||!results||!errors||!yyjson_mut_obj_add_val(d,r,"batch_id",batch)||
       !yyjson_mut_obj_add_val(d,r,"results",results)||!yyjson_mut_obj_add_val(d,r,"errors",errors)||
       !yyjson_mut_obj_add_uint(d,r,"platform_count",n)||!yyjson_mut_obj_add_uint(d,r,"ok_count",ok)||
       !yyjson_mut_obj_add_uint(d,r,"error_count",yyjson_mut_obj_size(errors))||
       !yyjson_mut_obj_add_bool(d,r,"all_accepted",ok==n)||!yyjson_mut_obj_add_bool(d,r,"has_any_accepted",ok>0)||
       !yyjson_mut_obj_add_bool(d,r,"all_published",published==n)||!yyjson_mut_obj_add_bool(d,r,"all_succeeded",published==n))return false;
    yyjson_mut_doc_set_root(d,r);size_t len=0;*response=yyjson_mut_write(d,0,&len);
    if(!*response||len>LIMIT){free(*response);*response=NULL;return false;}return true;
}
static yyjson_val *value_for(yyjson_val *map,const char *name,yyjson_val *fallback){
    /* The Rust maps keep the last value for a repeated platform key. */
    yyjson_val *key,*value,*selected=fallback;
    size_t i,n;
    yyjson_obj_foreach(map,i,n,key,value){
        if(yyjson_equals_str(key,name))selected=value;
    }
    return selected;
}
static char *single_request(yyjson_val *const v[FIELDS],const char *p){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);char *out=NULL;
    if(!d)return NULL;
    yyjson_mut_val *r=yyjson_mut_obj(d);
    yyjson_val *a=value_for(v[ACCOUNTS],p,v[ACCOUNT]),*m=value_for(v[METAS],p,v[META]),*o=value_for(v[OPTIONS],p,NULL);
    if(!r||!yyjson_mut_obj_add_str(d,r,"platform",p))goto done;
    const char *const keys[]={"account_id","video_key","cover_key","meta","platform_options"};
    yyjson_val *const vals[]={a,v[VIDEO],v[COVER],m,o};
    for(size_t i=0;i<5;i++){
        yyjson_mut_val *copy=vals[i]?yyjson_val_mut_copy(d,vals[i]):i==4?yyjson_mut_obj(d):yyjson_mut_null(d);
        if(!copy||!yyjson_mut_obj_add_val(d,r,keys[i],copy))goto done;
    }
    yyjson_mut_doc_set_root(d,r);out=yyjson_mut_write(d,0,NULL);
done:yyjson_mut_doc_free(d);return out;
}
/* Each target commits independently. A later target can fail without hiding
 * an earlier receipt. A retry uses the single-target intent fingerprint. */
static int publish_social_targets(vr_db_pool *db,const vr_config *cfg,const char *task,
    yyjson_val *const v[FIELDS],const atomic_bool *cancel,char **response,vr_error *err){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    if(!d)return 500;
    int status=500;
    yyjson_mut_val *errors=yyjson_mut_obj(d),*results=yyjson_mut_obj(d);
    if(!errors||!results)goto done;
    size_t i,max,accepted=0,published=0;
    yyjson_val *p;
    yyjson_arr_foreach(v[PLATFORMS],i,max,p){
        if(cancel&&atomic_load(cancel)){
            vr_error_set(err,VR_ERROR_UNAVAILABLE,"publication canceled");
            status=503;
            goto done;
        }
        int index=platform(p);
        if(index<=0)goto done;
        const char *name=platforms[index];
        char *body=single_request(v,name),*receipt=NULL;
        if(!body)goto done;
        bool plain=false;
        vr_error inner={0};
        int sc=vr_manual_publish_action(db,cfg,task,body,strlen(body),cancel,&receipt,&plain,&inner);
        free(body);
        if(sc!=200){
            free(receipt);
            if(cancel&&atomic_load(cancel)){
                vr_error_set(err,VR_ERROR_UNAVAILABLE,"publication canceled");
                status=503;
                goto done;
            }
            const char *message=sc==500||!inner.message[0]?"internal server error":inner.message;
            if(!yyjson_mut_obj_add_strcpy(d,errors,name,message))goto done;
            continue;
        }
        yyjson_doc *result=receipt?yyjson_read(receipt,strlen(receipt),0):NULL;
        free(receipt);
        yyjson_val *root=yyjson_doc_get_root(result),*state=yyjson_obj_get(root,"state");
        bool stored=yyjson_is_str(state)&&yyjson_mut_obj_add_val(d,results,name,yyjson_val_mut_copy(d,root));
        if(stored){
            if(yyjson_equals_str(state,"failed")||yyjson_equals_str(state,"unknown"))
                stored=yyjson_mut_obj_add_str(d,errors,name,"existing delivery requires manual verification");
            else{
                ++accepted;
                if(yyjson_equals_str(state,"submitted")||yyjson_equals_str(state,"published"))++published;
            }
        }
        yyjson_doc_free(result);
        if(!stored)goto done;
    }
    if(write_result(d,yyjson_mut_null(d),results,errors,yyjson_arr_size(v[PLATFORMS]),accepted,published,response))status=200;
done:
    yyjson_mut_doc_free(d);
    return status;
}
typedef struct{char key[KEY_LIMIT];size_t n;int p;bool seen;} target;
static bool make_key(yyjson_val *p,yyjson_val *a,char out[KEY_LIMIT],size_t *length,int *index){
    int i=platform(p);if(i<0)return false;
    const char *s=yyjson_is_str(a)&&yyjson_get_len(a)?yyjson_get_str(a):"default";
    size_t n=yyjson_is_str(a)&&yyjson_get_len(a)?yyjson_get_len(a):7U;
    size_t pn=strlen(platforms[i]);if(n+pn+1U>=KEY_LIMIT||memchr(s,0,n))return false;
    memcpy(out,platforms[i],pn);out[pn]=':';memcpy(out+pn+1U,s,n);*length=pn+1U+n;out[*length]=0;*index=i;return true;
}
static int expected_keys(yyjson_val *root,target targets[TARGET_LIMIT],size_t *nn,vr_error *e){
    if(!yyjson_is_arr(root))return fail(e,409,"conflict: publish batch expected_targets must be a list");
    *nn=yyjson_arr_size(root);
    if(!*nn||*nn>TARGET_LIMIT)return fail(e,409,"conflict: publish batch target count outside 1..64");
    size_t i,max;yyjson_val *v;
    yyjson_arr_foreach(root,i,max,v){
        yyjson_val *p=yyjson_obj_get(v,"platform"),*account=yyjson_obj_get(v,"account_id"),*key=yyjson_obj_get(v,"key");
        if(platform(p)<0)return fail(e,409,"conflict: invalid original publish target platform");
        if(!make_key(p,account,targets[i].key,&targets[i].n,&targets[i].p))return fail(e,501,"mixed receipt target identity exceeds validation budget");
        if(yyjson_is_str(key)&&yyjson_get_len(key)&&
           (yyjson_get_len(key)!=targets[i].n||memcmp(yyjson_get_str(key),targets[i].key,targets[i].n)))
            return fail(e,409,"conflict: publish target key does not match its platform/account");
        for(size_t j=0;j<i;j++)if(!strcmp(targets[j].key,targets[i].key))return fail(e,409,"conflict: duplicate publish target in batch");
    }
    return 200;
}
int vr_publish_mixed_receipt_tx(vr_db_transaction *tx,const char *task,const char *fp,const atomic_bool *cancel,char **response,bool *missing,vr_error *e){
    if(missing)*missing=false;
    char *canonical_jobs=NULL;
    vr_db_result *r=NULL;yyjson_doc *expected=NULL,*jobs=NULL;yyjson_mut_doc *d=NULL;
    int status=500;size_t n=0,ok=0,published=0,bytes=0;char batch[37];target targets[TARGET_LIMIT]={0};
    /* SQLx JSON Value decoding is UTF-8; do not qualify output through
     * transcoded connection text. */
    if(!q(tx,"SELECT current_setting('server_encoding')='UTF8' AND current_setting('client_encoding')='UTF8'",0,NULL,&r,e))goto done;
    if(!col(r,0,0,"t")){status=fail(e,501,"mixed receipt encoding outside qualified UTF-8");goto done;}
    vr_db_result_free(r);r=NULL;
    if(!q(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",1,&task,&r,e)||!vr_db_result_rows(r))goto done;
    vr_db_result_free(r);r=NULL;
    /* Rust decodes the full request_json Value before testing fingerprint.
     * Keep opaque request data in PostgreSQL; only project validity and
     * the bounded fingerprint. Near-f64 and size holds are conservative. */
    if(!q(tx,"SELECT id::text,CASE WHEN jsonb_typeof(request_json->'fingerprint')='string' AND octet_length(request_json->>'fingerprint')=64 THEN request_json->>'fingerprint' END,CASE WHEN octet_length(expected_targets::text)<=65536"
        " AND NOT jsonb_path_exists(expected_targets,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " AND NOT jsonb_path_exists(expected_targets,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')"
        " AND NOT jsonb_path_exists(expected_targets,'lax $.**.\"$serde_json::private::RawValue\"') THEN expected_targets::text END,"
        " CASE WHEN octet_length(request_json::text)>2097152 THEN 'bounded'"
        " WHEN jsonb_path_exists(request_json,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " OR jsonb_path_exists(request_json,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 'invalid'"
        " WHEN jsonb_path_exists(request_json,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'bounded'"
        " WHEN jsonb_path_exists(request_json,'lax $.**.\"$serde_json::private::RawValue\"') THEN 'bounded'"
        " ELSE 'ok' END FROM publish_batches WHERE task_id=$1::uuid AND request_json->>'runtime'='rust-mixed-v1' LIMIT 2 FOR UPDATE",1,&task,&r,e))goto done;
    if(!vr_db_result_rows(r)){if(missing)*missing=true;status=fail(e,404,"resource not found: mixed publication receipt absent");goto done;}
    if(vr_db_result_rows(r)!=1){status=fail(e,409,"conflict: mixed batch receipt identity mismatch");goto done;}
    if(col(r,0,3,"invalid"))goto done;
    if(!col(r,0,3,"ok")){status=fail(e,501,"mixed receipt request exceeds safe decode proof");goto done;}
    if(!col(r,0,1,fp)){status=fail(e,409,"conflict: mixed batch request differs from durable admission; reconcile before changing targets");goto done;}
    const char *id=vr_db_result_value(r,0,0,&bytes),*s=NULL;
    if(!id||bytes!=36)goto done;
    memcpy(batch,id,36);batch[36]=0;
    s=vr_db_result_value(r,0,2,&bytes);
    if(!s||!depth_ok(s,bytes)||!(expected=yyjson_read(s,bytes,0))){status=fail(e,501,"mixed receipt expected targets exceed validation budget");goto done;}
    status=expected_keys(yyjson_doc_get_root(expected),targets,&n,e);if(status!=200)goto done;status=500;
    vr_db_result_free(r);r=NULL;
    const char *params[]={task,batch};
    /* Exact original nine-column DTO; aggregate size checked before transfer. */
    if(!q(tx,"WITH rows AS (SELECT jsonb_build_object('platform',platform::text,'job_id',id,'state',state::text,'account_id',account_id,'aid',aid,'bvid',bvid,'external_id',external_id,'external_url',external_url,'response',response_json) AS obj,"
        " (response_json IS NULL OR (NOT jsonb_path_exists(response_json,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " AND NOT jsonb_path_exists(response_json,'lax $.**.\"$serde_json::private::RawValue\"')))"
        " AS qualified FROM publish_jobs WHERE task_id=$1::uuid AND batch_id=$2::uuid LIMIT 65),"
        " total AS (SELECT count(*) AS n,sum(octet_length(obj::text)) AS bytes,bool_and(qualified) AS qualified FROM rows)"
        " SELECT CASE WHEN n<=64 AND COALESCE(bytes,0)<=2000000 AND COALESCE(qualified,true) THEN (SELECT COALESCE(jsonb_agg(obj),'[]'::jsonb)::text FROM rows) END FROM total",2,params,&r,e))goto done;
    s=vr_db_result_value(r,0,0,&bytes);
    if(!s||!depth_ok(s,bytes)){status=fail(e,501,"mixed receipt jobs exceed validation budget");goto done;}
    /* SQLx decodes response_json into a Value. Preserve the resulting
     * number tokens when wrapping the opaque response in the batch DTO. */
    size_t canonical_size=0;
    if(!vr_json_canonicalize_serde(s,bytes,LIMIT,&canonical_jobs,&canonical_size,e)||
       !(jobs=yyjson_read(canonical_jobs,canonical_size,YYJSON_READ_NUMBER_AS_RAW)))goto done;
    d=yyjson_mut_doc_new(NULL);if(!d)goto done;
    yyjson_mut_val *results=yyjson_mut_obj(d),*errors=yyjson_mut_obj(d);
    size_t j,max,seen=0;yyjson_val *v;
    yyjson_arr_foreach(yyjson_doc_get_root(jobs),j,max,v){
        char key[KEY_LIMIT];size_t len=0;int p=-1;
        if(cancel&&atomic_load(cancel))goto done;
        if(!make_key(yyjson_obj_get(v,"platform"),yyjson_obj_get(v,"account_id"),key,&len,&p)){status=fail(e,409,"conflict: mixed batch receipt identity mismatch");goto done;}
        size_t k=0;while(k<n&&strcmp(targets[k].key,key))k++;
        if(k==n||targets[k].seen){status=fail(e,409,"conflict: mixed batch receipt identity mismatch");goto done;}
        targets[k].seen=true;seen++;
        if(yyjson_mut_obj_get(results,platforms[p])){status=fail(e,409,"conflict: mixed batch receipt identity mismatch");goto done;}
        yyjson_val *state=yyjson_obj_get(v,"state"),*extid=yyjson_obj_get(v,"external_id"),*url=yyjson_obj_get(v,"external_url");
        bool terminal=yyjson_equals_str(state,"published")||yyjson_equals_str(state,"submitted");
        bool confirmed=terminal&&((yyjson_is_str(extid)&&yyjson_get_len(extid))||(yyjson_is_str(url)&&yyjson_get_len(url)));
        bool uncertain=yyjson_equals_str(state,"failed")||yyjson_equals_str(state,"unknown")||(terminal&&!confirmed);
        if(uncertain){if(!yyjson_mut_obj_add_str(d,errors,platforms[p],"publication failed or remains unverified; reconcile before retry"))goto done;}
        else ok++;
        if(confirmed)published++;
        if(!yyjson_mut_obj_add_val(d,results,platforms[p],yyjson_val_mut_copy(d,v)))goto done;
    }
    if(seen!=n){status=fail(e,409,"conflict: mixed batch has missing durable targets");goto done;}
    if(write_result(d,yyjson_mut_strcpy(d,batch),results,errors,n,ok,published,response))status=200;
done:
    vr_db_result_free(r);yyjson_doc_free(expected);yyjson_doc_free(jobs);yyjson_mut_doc_free(d);
    free(canonical_jobs);return status;
}
int vr_publish_all_guard(vr_db_pool *db,const vr_config *cfg,const char *task,const char *body,size_t length,
    const atomic_bool *cancel,char **response,bool *plain,vr_error *e){
    int status=500;*response=NULL;*plain=false;vr_error_clear(e);
    yyjson_doc *input=NULL;char *serialized=NULL;char fp[65];vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    yyjson_val *v[FIELDS]={0};
    bool mixed=mixed_enabled(),bili=false;
    if(!body||!length||length>LIMIT||!depth_ok(body,length)||
       !(input=yyjson_read(body,length,mixed?YYJSON_READ_NUMBER_AS_RAW:0))){
        *plain=true;status=fail(e,400,"Failed to parse the request body as JSON");goto done;}
    if(!fields(yyjson_doc_get_root(input),v)){
        *plain=true;status=fail(e,422,"Failed to deserialize the JSON body into the target type");goto done;}
    if(yyjson_is_arr(yyjson_doc_get_root(input))&&yyjson_arr_size(yyjson_doc_get_root(input))>FIELDS){
        *plain=true;status=fail(e,400,"Failed to parse the request body as JSON");goto done;}
    if(cancel&&atomic_load(cancel))goto done;
    if(mixed){
        /* Complete parsing before acquiring a pooled connection or task lock. */
        status=project_request(input,v,&serialized,fp,e);
        if(status!=200){*plain=status==400;goto done;}
        status=500;
    }
    if(!vr_db_transaction_begin(db,&tx,e)||!exec(tx,"SET LOCAL statement_timeout='5000ms'",e)||
       !q(tx,"SELECT id FROM tasks t WHERE id=$1::uuid AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",1,&task,&r,e))goto done;
    if(!vr_db_result_rows(r)){status=fail(e,404,"resource not found: V2 task not found");goto done;}
    vr_db_result_free(r);r=NULL;
    size_t i,max;yyjson_val *p;
    yyjson_arr_foreach(v[PLATFORMS],i,max,p)if(platform(p)==0)bili=true;
    if(bili&&!mixed){status=fail(e,409,"conflict: native mixed publication requires native-only outbox and explicit native SAU/mixed opt-in");goto done;}
    status=target_preflight(v,mixed,bili,false,e);if(status!=200)goto done;status=500;
    if(mixed){
        bool missing=false;
        status=vr_publish_mixed_receipt_tx(tx,task,fp,cancel,response,&missing,e);
        if(missing){
            bool released=vr_db_transaction_rollback_checked(tx);tx=NULL;
            if(!released){status=500;goto done;}
            vr_error_clear(e);
            status=vr_publish_all_mixed_v1(db,cfg,task,serialized,fp,cancel,response,e);
        }else if(status==200){
            if(cancel&&atomic_load(cancel)){status=500;goto done;}
            bool committed=vr_db_transaction_commit(tx,e);tx=NULL;
            if(!committed||(cancel&&atomic_load(cancel)))status=500;
        }
    }
    else{
        bool released=vr_db_transaction_rollback_checked(tx);tx=NULL;
        if(!released)goto done;
        if(negative_zero(body,length)){
            status=fail(e,501,"SAU request cannot be fingerprinted safely");goto done;
        }
        status=publish_social_targets(db,cfg,task,v,cancel,response,e);
    }
done:
    if(status!=200){free(*response);*response=NULL;}
    if(status==500)vr_error_set(e,VR_ERROR_INTERNAL,"internal server error");
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(input);free(serialized);return status;
}

int vr_publish_all_decode_draft(const char *body,size_t length,char **canonical,char fp[65],vr_error *e){
    if(!canonical||!fp)return fail(e,500,"internal server error");
    *canonical=NULL;fp[0]=0;
    yyjson_doc *input=NULL;yyjson_val *v[FIELDS]={0};int status=500;
    if(!body||!length||length>LIMIT||!depth_ok(body,length)||!(input=yyjson_read(body,length,YYJSON_READ_NUMBER_AS_RAW))){
        status=fail(e,400,"Failed to parse the request body as JSON");goto done;}
    if(!fields(yyjson_doc_get_root(input),v)){
        status=fail(e,422,"Failed to deserialize the JSON body into the target type");goto done;}
    if(yyjson_is_arr(yyjson_doc_get_root(input))&&yyjson_arr_size(yyjson_doc_get_root(input))>FIELDS){
        status=fail(e,400,"Failed to parse the request body as JSON");goto done;}
    status=project_request(input,v,canonical,fp,e);
done:
    yyjson_doc_free(input);
    if(status!=200){free(*canonical);*canonical=NULL;fp[0]=0;}
    return status;
}
int vr_publish_all_targets_draft(const char *canonical,bool native_mixed,bool *has_bili,vr_error *e){
    if(!canonical||!has_bili||strlen(canonical)>LIMIT)return fail(e,500,"internal server error");
    *has_bili=false;yyjson_doc *d=yyjson_read(canonical,strlen(canonical),0);yyjson_val *v[FIELDS]={0};
    if(!d||!fields(yyjson_doc_get_root(d),v)){yyjson_doc_free(d);return fail(e,501,"publish_all canonical projection not qualified");}
    size_t i,max;yyjson_val *p;
    yyjson_arr_foreach(v[PLATFORMS],i,max,p)if(platform(p)==0)*has_bili=true;
    int status=*has_bili&&!native_mixed?fail(e,409,"conflict: native mixed publication requires native-only outbox and explicit native SAU/mixed opt-in"):
        target_preflight(v,native_mixed,*has_bili,false,e);
    yyjson_doc_free(d);return status;
}

int vr_publish_all_targets_auto_draft(const char *canonical,bool native_mixed,vr_error *e){
    if(!canonical||strlen(canonical)>LIMIT)return fail(e,500,"internal server error");
    if(!native_mixed)return fail(e,409,"conflict: native mixed publication requires native-only outbox and explicit native SAU/mixed opt-in");
    yyjson_doc *d=yyjson_read(canonical,strlen(canonical),0);yyjson_val *v[FIELDS]={0};
    if(!d||!fields(yyjson_doc_get_root(d),v)){yyjson_doc_free(d);return fail(e,501,"publish_all canonical projection not qualified");}
    size_t i,max;yyjson_val *p;bool bili=false;
    yyjson_arr_foreach(v[PLATFORMS],i,max,p)if(platform(p)==0)bili=true;
    int status=target_preflight(v,true,bili,true,e);yyjson_doc_free(d);return status;
}
