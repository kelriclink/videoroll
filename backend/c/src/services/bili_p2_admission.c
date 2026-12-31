#define _POSIX_C_SOURCE 200809L
#include "videoroll/bili_p2_admission.h"
#include "bili_p2_owner.h"
#include "bili_p2_native_private.h"
#include "bili_p2_stale.h"
#include "videoroll/agent_verification.h"
#include "videoroll/management.h"
#include "videoroll/storage.h"
#include <yyjson.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <stdint.h>
#include <errno.h>

#define BODY_LIMIT (2U*1024U*1024U)
#define META_LIMIT (64U*1024U)
#define OWNER "native_bilibili_p2"
static bool depth_ok(const char *s,size_t n){
    unsigned depth=0;bool quote=false,escape=false;
    for(size_t i=0;i<n;i++){char c=s[i];
        if(quote){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++depth>127)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !quote&&!depth;
}
static int fail(vr_error *err,int status,const char *msg){
    vr_error_set(err,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:
        status==409?VR_ERROR_CONFLICT:status==501||status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);
    return status;
}
static bool uuid(const char *s,size_t n,char out[37]){
    unsigned char b[16];if(!s||!vr_agent_uuid_parse(s,n,b))return false;
    return snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15])==36;
}
static bool col(vr_db_result *r,size_t i,const char *s){
    size_t n=0;const char *v=vr_db_result_value(r,0,i,&n);return v&&n==strlen(s)&&!memcmp(v,s,n);
}
static bool integer(vr_db_result *r,size_t colnum,int64_t *out){
    size_t n=0;const char *text=vr_db_result_value(r,0,colnum,&n);char *end=NULL;
    if(!text||!n||n>21U)return false;
    errno=0;long long value=strtoll(text,&end,10);
    if(errno||end!=text+n)return false;
    *out=(int64_t)value;return true;
}
static bool query(vr_db_transaction *tx,const char *sql,int count,const char *const values[],vr_db_result **result,vr_error *err){
    return vr_db_transaction_query(tx,sql,count,values,result,err);
}
static bool command(vr_db_transaction *tx,const char *sql,int count,const char *const values[],bool require_row,vr_error *err){
    vr_db_result *r=NULL;unsigned long rows=0;
    bool ok=query(tx,sql,count,values,&r,err)&&(!require_row||(vr_db_result_affected_rows(r,&rows)&&rows==1));
    vr_db_result_free(r);return ok;
}
static bool predicate(vr_db_transaction *tx,const char *sql,int count,const char *const values[],bool *out,vr_error *err){
    vr_db_result *r=NULL;
    bool ok=query(tx,sql,count,values,&r,err)&&vr_db_result_rows(r)==1&&(col(r,0,"t")||col(r,0,"f"));
    if(ok)*out=col(r,0,"t");
    vr_db_result_free(r);return ok;
}
static bool request_fields(yyjson_val *root,char dub[37],yyjson_val **title){
    yyjson_val *d=NULL,*t=NULL;*title=NULL;
    if(yyjson_is_obj(root)){
        size_t i,max;yyjson_val *k,*v;
        yyjson_obj_foreach(root,i,max,k,v){
            if(yyjson_equals_str(k,"dubbing_job_id")){if(d)return false;d=v;}
            else if(yyjson_equals_str(k,"title")){if(t)return false;t=v;}
            else return false;
        }
    }else if(yyjson_is_arr(root)&&yyjson_arr_size(root)==2){d=yyjson_arr_get(root,0);t=yyjson_arr_get(root,1);}
    else return false;
    if(!yyjson_is_str(d)||!uuid(yyjson_get_str(d),yyjson_get_len(d),dub))return false;
    if(t&&!yyjson_is_null(t)&&!yyjson_is_str(t))return false;
    if(yyjson_is_str(t))*title=t;
    return true;
}
static bool env_mode(const char *key,bool one){
    const char *v=getenv(key);return v&&(!strcmp(v,"true")||(one&&!strcmp(v,"1")));
}
typedef enum{KEY_INVALID,KEY_NATIVE,KEY_ORIGINAL} key_scope;
static key_scope scope(const char *key,size_t n,const char *task){
    static const char *const native_dirs[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};
    static const char *const legacy_dirs[]={"raw","final","sub","work","log","meta","dub"};
    if(!vr_storage_key_valid(key,n))return KEY_INVALID;
    const bool native=n>=3U&&!memcmp(key,"v2/",3U);
    const char *prefix=native?key+3:key,*slash=strchr(prefix,'/');
    if(!slash)return native?KEY_NATIVE:KEY_INVALID;
    const char *const *dirs=native?native_dirs:legacy_dirs;
    const size_t count=native?sizeof(native_dirs)/sizeof(native_dirs[0]):sizeof(legacy_dirs)/sizeof(legacy_dirs[0]);
    bool known=false;
    for(size_t i=0;i<count;i++)if(strlen(dirs[i])==(size_t)(slash-prefix)&&!memcmp(prefix,dirs[i],(size_t)(slash-prefix))){known=true;break;}
    if(!known)return native?KEY_NATIVE:KEY_INVALID;
    const char *owner=slash+1,*tail=strchr(owner,'/');char id[37];
    if(!uuid(owner,tail?(size_t)(tail-owner):strlen(owner),id))return native?KEY_NATIVE:KEY_INVALID;
    if(strcmp(id,task))return KEY_INVALID;
    if(!tail)return native?KEY_NATIVE:KEY_INVALID;
    return native?KEY_NATIVE:KEY_ORIGINAL;
}
static int dubbing_key(vr_db_transaction *tx,const char *task,const char *dub,bool lock,char out[1025],vr_error *err){
    static const char select[]=
      "SELECT r.output_video_key FROM vr2_dubbing_runs r"
      " JOIN vr2_jobs j ON j.id=r.job_id AND j.stage='dubbing' AND j.state='succeeded'"
      " JOIN tasks m ON m.id=r.task_id AND m.runtime_owner='rust'"
      " JOIN assets a ON a.task_id=r.task_id AND a.kind='video_dubbed'::asset_kind AND a.storage_key=r.output_video_key"
      " JOIN storage_objects o ON o.storage_key=a.storage_key AND o.state='live'"
      " WHERE r.task_id=$1::uuid AND r.job_id=$2::uuid AND r.model_status='succeeded'"
      " AND r.source_video_key=(SELECT a0.storage_key FROM assets a0 WHERE a0.task_id=$1::uuid AND a0.kind='video_raw'::asset_kind ORDER BY a0.created_at DESC,a0.id DESC LIMIT 1)"
      " AND (r.source_srt_key=(SELECT a1.storage_key FROM assets a1 WHERE a1.task_id=$1::uuid AND a1.kind='subtitle_srt'::asset_kind ORDER BY a1.created_at DESC,a1.id DESC LIMIT 1)"
      " OR (r.source_srt_key='' AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=j.workflow_id AND w.configuration->'parallel_echo'='true'::jsonb))) LIMIT 1";
    char sql[sizeof(select)+64U];
    snprintf(sql,sizeof(sql),"%s%s",select,lock?" FOR SHARE OF a,o":"");
    const char *p[]={task,dub};vr_db_result *r=NULL;size_t n=0;
    if(!query(tx,sql,2,p,&r,err))return 500;
    const char *key=vr_db_result_rows(r)?vr_db_result_value(r,0,0,&n):NULL;
    int status;
    if(!key)status=fail(err,409,"conflict: P2 requires verified same-task YouDub, current original video and current SRT");
    else if(n>1024U||scope(key,n,task)==KEY_INVALID)status=fail(err,409,"conflict: P2 asset does not belong to task");
    else{memcpy(out,key,n);out[n]=0;status=200;}
    vr_db_result_free(r);return status;
}
bool vr_bili_p2_current_dubbing(vr_db_transaction *tx,const vr_bili_p2_claim_view *v,vr_error *e){
    char key[1025];
    return dubbing_key(tx,v->task,v->dubbing,false,key,e)==200&&!strcmp(key,v->key);
}
/* The legacy original-layout branch is the original verify_original_read
 * with pin=true. Native keys never read bytes here; their exact DB ownership
 * and current input/receipt proof was already established by dubbing_key. */
static bool p2_hash_active(void *opaque,vr_error *error){
    const atomic_bool *cancel=opaque;
    if(cancel&&atomic_load(cancel)){vr_error_set(error,VR_ERROR_UNAVAILABLE,"P2 admission interrupted");return false;}
    return true;
}
static int pin_original_video(vr_db_transaction *tx,const vr_config *cfg,const char *task,const char *key,
                              const atomic_bool *cancel,vr_error *err){
    if(!strncmp(key,"v2/",3U))return 200;
    vr_db_result *r=NULL;int fd=-1,status=500;uint64_t initial_size=0,size=0;
    char sha[65],bytes[32];
    if(!query(tx,"SELECT a.sha256,a.size_bytes::text FROM assets a JOIN tasks t ON t.id=a.task_id"
       " WHERE a.task_id=$1::uuid AND a.kind::text='video_dubbed' AND a.storage_key=$2::text"
       " AND t.runtime_owner='rust' ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF a",
       2,(const char *const[]){task,key},&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,409,"conflict: original asset does not belong to Rust task");goto done;}
    if(!p2_hash_active((void *)cancel,err)){status=503;goto done;}
    fd=vr_storage_open_file(cfg->storage_root,key,&initial_size,err);
    if(fd<0){
        if(err->code==VR_ERROR_INVALID_ARGUMENT&&!strcmp(err->message,"symbolic link in storage path"))
            status=fail(err,400,"invalid input: symbolic link in storage path");
        else if(err->code==VR_ERROR_INTERNAL&&!err->system_errno&&!strcmp(err->message,"storage file is unavailable"))
            status=fail(err,409,"conflict: original asset is not a regular file");
        goto done;
    }
    if(!vr_storage_fd_sha256_controlled(fd,sha,&size,p2_hash_active,(void *)cancel,err)){
        if(cancel&&atomic_load(cancel))status=503;
        goto done;
    }
    snprintf(bytes,sizeof(bytes),"%llu",(unsigned long long)size);
    const char *expected=vr_db_result_value(r,0,0,NULL),*expected_size=vr_db_result_value(r,0,1,NULL);
    if(!size||size!=initial_size||(expected&&*expected&&strcasecmp(expected,sha))||
       (expected_size&&strcmp(expected_size,bytes))){
        status=fail(err,409,"conflict: original asset checksum or size mismatch");goto done;
    }
    vr_db_result_free(r);r=NULL;
    const char *obj[]={key,sha,bytes};
    if(!query(tx,"SELECT state='live' AND checksum_sha256=$2::text AND size_bytes=$3::bigint"
       " FROM storage_objects WHERE storage_key=$1::text FOR UPDATE",3,obj,&r,err))goto done;
    if(vr_db_result_rows(r)&&!col(r,0,"t")){status=fail(err,409,"conflict: original asset registry identity mismatch");goto done;}
    vr_db_result_free(r);r=NULL;
    if(!p2_hash_active((void *)cancel,err)){status=503;goto done;}
    if(!query(tx,"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
       " VALUES($1::text,$2::text,$3::bigint,'live',now()+interval '2 days')"
       " ON CONFLICT(storage_key) DO UPDATE SET retain_until=GREATEST(storage_objects.retain_until,EXCLUDED.retain_until)"
       " WHERE storage_objects.state='live' AND storage_objects.checksum_sha256=EXCLUDED.checksum_sha256 AND storage_objects.size_bytes=EXCLUDED.size_bytes",
       3,obj,&r,err))goto done;
    unsigned long changed=0;if(!vr_db_result_affected_rows(r,&changed))goto done;
    if(changed!=1){status=fail(err,409,"conflict: original asset registry identity mismatch");goto done;}
    if(!command(tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
       " VALUES($1::text,'task',$2::uuid,'video_dubbed') ON CONFLICT DO NOTHING",2,(const char *const[]){key,task},false,err))goto done;
    status=200;
done:
    if(fd>=0)(void)close(fd);
    vr_db_result_free(r);return status;
}
static int saved_title(vr_db_transaction *tx,const vr_config *cfg,const char *task,yyjson_doc **doc,vr_error *err){
    char key[64],*raw=NULL;size_t n=0;*doc=NULL;
    snprintf(key,sizeof(key),"meta/%s/publish_meta.json",task);
    if(vr_storage_read_file(cfg->storage_root,key,META_LIMIT,&raw,&n,err)){
        if(depth_ok(raw,n))*doc=yyjson_read(raw,n,0);
        free(raw);
        if(!*doc)return fail(err,400,"invalid input: original publish metadata corrupt");
        if(!yyjson_is_obj(yyjson_doc_get_root(*doc)))return fail(err,400,"invalid input: original publish metadata is not an object");
        return 200;
    }
    if(err->code!=VR_ERROR_NOT_FOUND){
        if(err->code==VR_ERROR_INVALID_ARGUMENT&&!strcmp(err->message,"storage file exceeds the read budget"))
            return fail(err,400,"invalid input: publish metadata exceeds read budget");
        return 500;
    }
    vr_db_result *r=NULL;
    if(!query(tx,"SELECT CASE WHEN octet_length(value_json::text)<=65536 THEN value_json::text ELSE NULL END FROM vr2_publish_meta WHERE task_id=$1::uuid",1,&task,&r,err))return 500;
    int status=200;
    if(vr_db_result_rows(r)){
        const char *s=vr_db_result_value(r,0,0,&n);
        if(!s||!depth_ok(s,n)||!(*doc=yyjson_read(s,n,0)))status=500;
    }
    vr_db_result_free(r);return status;
}
static yyjson_val *object_last(yyjson_val *obj,const char *field){
    size_t i,max;yyjson_val *k,*v,*last=NULL;
    yyjson_obj_foreach(obj,i,max,k,v){if(yyjson_equals_str(k,field))last=v;}
    return last;
}
static bool p2_title_text(yyjson_val *title,const char *fallback,size_t fallback_length,char out[321]){
    const char *text=NULL;size_t n=0,start=0,trimmed=0;
    if(title){text=yyjson_get_str(title);n=yyjson_get_len(title);
        if(!vr_management_trim_unicode_space(text,n,&start,&trimmed))return false;}
    size_t prefix=0;
    if(trimmed){text+=start;n=trimmed;}
    else{
        static const char old[]="【熟肉】";static const char dubbing[]="【中配】";
        text=fallback;n=fallback_length;
        if(!vr_management_trim_unicode_space(text,n,&start,&trimmed))return false;
        text+=start;n=trimmed;
        if(n>=sizeof(old)-1U&&!memcmp(text,old,sizeof(old)-1U)){text+=sizeof(old)-1U;n-=sizeof(old)-1U;}
        prefix=sizeof(dubbing)-1U;memcpy(out,dubbing,prefix);
    }
    if(prefix+n==0||prefix+n>320U)return false;
    memcpy(out+prefix,text,n);out[prefix+n]=0;
    int32_t i=0,total=(int32_t)(prefix+n);size_t count=0;
    while(i<total){UChar32 cp;U8_NEXT((const uint8_t*)out,i,total,cp);
        if(cp<0||u_charType(cp)==U_CONTROL_CHAR||++count>80U)return false;}
    return true;
}
static bool p2_title(yyjson_val *title,yyjson_doc *meta,char out[321]){
    yyjson_val *v=meta?object_last(yyjson_doc_get_root(meta),"title"):NULL;
    const char *fallback=yyjson_is_str(v)?yyjson_get_str(v):"已发布视频";
    size_t n=yyjson_is_str(v)?yyjson_get_len(v):strlen(fallback);
    return p2_title_text(title,fallback,n,out);
}
static bool json_i64(yyjson_val *v,int64_t *out){
    if(yyjson_is_uint(v)){uint64_t x=yyjson_get_uint(v);if(x>INT64_MAX)return false;*out=(int64_t)x;return true;}
    if(yyjson_is_sint(v)){*out=yyjson_get_sint(v);return true;}
    return false;
}
static int receipt(yyjson_doc *d,int64_t *aid,vr_error *err){
    yyjson_val *r=d?yyjson_doc_get_root(d):NULL,*bv=yyjson_obj_get(r,"bvid");
    int64_t parts=0;
    if(!yyjson_is_true(yyjson_obj_get(r,"native_bilibili"))||!yyjson_is_true(yyjson_obj_get(r,"confirmed"))||
       !json_i64(yyjson_obj_get(r,"parts"),&parts)||parts!=1||!yyjson_is_str(bv)||yyjson_get_len(bv)<2||
       yyjson_get_len(bv)>32||memcmp(yyjson_get_str(bv),"BV",2))
        return fail(err,409,"conflict: P2 append requires a confirmed native Bilibili single-part P1");
    if(!json_i64(yyjson_obj_get(r,"aid"),aid)||*aid<=0)return fail(err,409,"conflict: confirmed P1 has no Bilibili aid");
    return 200;
}
static bool reply(char **out,const char *pub,const char *dub,int64_t aid,const char *state,int64_t attempt){
    char buf[256];int n=snprintf(buf,sizeof(buf),"{\"publish_job_id\":\"%s\",\"aid\":%lld,\"dubbing_job_id\":\"%s\",\"state\":\"%s\",\"attempt\":%lld}",
        pub,(long long)aid,dub,state,(long long)attempt);
    if(n<=0||(size_t)n>=sizeof(buf))return false;
    *out=strdup(buf);return *out!=NULL;
}
/* Historical P1 -> P2 admission is database evidence only. It never opens
 * media or executes the future append operation. Caller owns one transaction. */
static yyjson_doc *historical_doc(vr_db_result *r,size_t field,bool optional){
    size_t n=0;const char *s=vr_db_result_value(r,0,field,&n);
    if(!s)return optional?yyjson_read("null",4,0):NULL;
    if(n>BODY_LIMIT||!depth_ok(s,n))return NULL;
    return yyjson_read(s,n,0);
}
static const char *historical_identity(yyjson_val *v){
    return yyjson_is_str(v)&&yyjson_get_len(v)?yyjson_get_str(v):NULL;
}
static bool positive_text(const char *s,int64_t *out){
    if(!s||!*s)return false;
    if(*s=='+')s++;
    if(!*s)return false;
    int64_t v=0;
    for(;*s;s++){
        if(*s<'0'||*s>'9')return false;
        int digit=*s-'0';if(v>(INT64_MAX-digit)/10)return false;
        v=v*10+digit;
    }
    if(v<=0)return false;
    *out=v;return true;
}
static bool historical_positive(yyjson_val *v,int64_t *out){
    return (json_i64(v,out)&&*out>0)||(yyjson_is_str(v)&&positive_text(yyjson_get_str(v),out));
}
static bool same_string(yyjson_val *v,const char *s){
    return s&&yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
static bool present_value(yyjson_val *v,const char *key){
    yyjson_val *p=yyjson_obj_get(v,key);return p&&!yyjson_is_null(p);
}
static bool historical_uuid(yyjson_val *v,char out[37]){
    return yyjson_is_str(v)&&uuid(yyjson_get_str(v),yyjson_get_len(v),out);
}
static bool historical_hash(const char *s){
    if(!s||strlen(s)!=64)return false;
    for(size_t i=0;i<64;i++)if(!strchr("0123456789abcdefABCDEF",s[i]))return false;
    return true;
}
static bool historical_proof(yyjson_val *v,const char *pub,const char *dub,const char *recovery,
                            int64_t aid,int64_t cid,const char *bvid,const char *key,const char *sha,int64_t size){
    int64_t n=0;
    return yyjson_is_obj(v)&&yyjson_obj_size(v)==9U&&
        same_string(yyjson_obj_get(v,"publish_job_id"),pub)&&same_string(yyjson_obj_get(v,"historical_dubbing_id"),dub)&&
        same_string(yyjson_obj_get(v,"recovery_id"),recovery)&&json_i64(yyjson_obj_get(v,"aid"),&n)&&n==aid&&
        json_i64(yyjson_obj_get(v,"p1_cid"),&n)&&n==cid&&same_string(yyjson_obj_get(v,"bvid"),bvid)&&
        same_string(yyjson_obj_get(v,"video_key"),key)&&same_string(yyjson_obj_get(v,"sha256"),sha)&&
        json_i64(yyjson_obj_get(v,"size_bytes"),&n)&&n==size;
}
static bool historical_reply(char **out,const char *pub,const char *dub,int64_t aid,const char *state,const char *attempt){
    char buf[256];int n=snprintf(buf,sizeof(buf),
      "{\"publish_job_id\":\"%s\",\"aid\":%lld,\"dubbing_job_id\":\"%s\",\"state\":\"%s\",\"attempt\":%s}",
      pub,(long long)aid,dub,state,attempt?attempt:"null");
    if(n<=0||(size_t)n>=sizeof(buf))return false;
    *out=strdup(buf);return *out!=NULL;
}
typedef struct {
    int64_t aid,cid,size;
    char bvid[33],key[1025],sha[65],recovery[37];
    yyjson_val *recorded_proof;
} historical_p2_source;
static bool historical_enabled(void){
    return env_mode("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY",false)&&
        env_mode("VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE",true)&&
        !env_mode("VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL",true);
}
bool vr_bili_p2_reconcile_historical_stale(vr_db_pool *db, const vr_config *cfg,
                                           unsigned long *changed, vr_error *err){
    if(!db||!cfg||!changed)return false;
    *changed=0;
    if(!cfg->native_bilibili_allowed||!historical_enabled()){
        vr_error_set(err,VR_ERROR_CONFLICT,"historical P2 recovery disabled");
        return false;
    }
    vr_db_transaction *tx=NULL;
    unsigned long count=0;
    if(!vr_db_transaction_begin(db,&tx,err))return false;
    if(!command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,err)||
       !vr_bili_p2_expire_claims(tx,true,&count,err)){
        vr_db_transaction_rollback(tx);
        return false;
    }
    if(!vr_db_transaction_commit(tx,err))return false;
    *changed=count;
    return true;
}
static int historical_admit(vr_db_transaction *tx,const char *task,const char *pub,const char *dub,
                            yyjson_val *request_title,const atomic_bool *cancel,char **response,
                            bool *commit,historical_p2_source *source,vr_error *err){
    vr_db_result *r=NULL;yyjson_doc *p_response=NULL,*p_meta=NULL,*d_output=NULL,*r_result=NULL,*prior=NULL;
    char bvid[33],aid_text[32],cid_text[32],size_text[32],render[37],recovery[37],asset[37],op[80],title[321],pref[128];
    const char *key=NULL,*sha=NULL;char *meta_copy=NULL;int64_t aid=0,cid=0,size=0,found_aid=0;bool yes=false;
    int status=500;*commit=false;
    const char *t[]={task},*p[]={pub,task},*d[]={dub,task};
    if(!query(tx,"SELECT runtime_owner='rust' AND status::text='published' FROM tasks WHERE id=$1::uuid FOR UPDATE",1,t,&r,err))goto done;
    if(vr_db_result_rows(r)!=1||!col(r,0,"t")){status=fail(err,409,"conflict: historical append requires Rust-owned published task");goto done;}
    vr_db_result_free(r);r=NULL;
    if(!query(tx,"SELECT platform::text,state::text,aid::text,bvid,CASE WHEN octet_length(response_json::text)<=2097152 THEN response_json::text WHEN response_json IS NULL THEN NULL ELSE '' END,CASE WHEN octet_length(meta_json::text)<=2097152 THEN meta_json::text ELSE '' END,account_id,bili_account_id,lease_owner,lease_until,"
        " CASE WHEN lease_until IS NULL THEN true WHEN NOT isfinite(lease_until) THEN false WHEN extract(year FROM lease_until AT TIME ZONE 'UTC')>262142 THEN false ELSE true END"
        " FROM publish_jobs WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE",2,p,&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,409,"conflict: historical P1 missing");goto done;}
    if(!col(r,0,"bilibili")||!col(r,1,"published")||!vr_db_result_is_null(r,0,6)||
       !vr_db_result_is_null(r,0,7)||!vr_db_result_is_null(r,0,8)){
        status=fail(err,409,"conflict: historical P1 requires confirmed default-account Bilibili archive without lease");goto done;
    }
    /* Invalid SQLx Chrono timestamps are conservatively refused before writes. */
    if(!col(r,10,"t"))goto done;
    if(!vr_db_result_is_null(r,0,9)){
        status=fail(err,409,"conflict: historical P1 requires confirmed default-account Bilibili archive without lease");goto done;
    }
    if(!positive_text(vr_db_result_value(r,0,2,NULL),&aid)){status=fail(err,409,"conflict: historical P1 aid missing");goto done;}
    size_t bn=0;const char *bv=vr_db_result_value(r,0,3,&bn);
    if(!bv||bn<2||bn>32||memcmp(bv,"BV",2)){status=fail(err,409,"conflict: historical P1 bvid missing");goto done;}
    memcpy(bvid,bv,bn);bvid[bn]=0;snprintf(aid_text,sizeof(aid_text),"%lld",(long long)aid);
    p_response=historical_doc(r,4,true);if(!p_response)goto done;
    /* Rust decodes meta_json only after all recovery proof checks; retain
     * its original bytes without decoding until that point. */
    size_t meta_length=0;const char *meta_raw=vr_db_result_value(r,0,5,&meta_length);
    meta_copy=meta_raw?strndup(meta_raw,meta_length):NULL;
    if(!meta_copy)goto done;
    yyjson_val *res=yyjson_doc_get_root(p_response),*result=yyjson_obj_get(res,"result");
    if(!same_string(yyjson_obj_get(res,"mode"),"web")||yyjson_obj_get(res,"reused_from_job_id")||
       !historical_positive(yyjson_obj_get(result,"aid"),&found_aid)||found_aid!=aid||
       !same_string(yyjson_obj_get(result,"bvid"),bvid)){
        status=fail(err,409,"conflict: historical P1 receipt identity mismatch");goto done;
    }
    yyjson_val *parts=yyjson_obj_get(res,"video_parts");
    if(!yyjson_is_arr(parts)||yyjson_arr_size(parts)!=1){status=fail(err,409,"conflict: historical P1 must have exactly one recorded part");goto done;}
    if(!historical_positive(yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(parts,0),"upload"),"biz_id"),&cid)){
        status=fail(err,409,"conflict: historical P1 CID missing");goto done;
    }
    yyjson_val *old=yyjson_obj_get(res,"auto_dub_p2");
    if(old&&(!same_string(yyjson_obj_get(old,"state"),"failed")||present_value(old,"upload")||
       present_value(old,"cid")||present_value(old,"upload_debug")||yyjson_is_true(yyjson_obj_get(old,"recovered")))){
        status=fail(err,409,"conflict: legacy P2 outcome requires manual reconciliation");goto done;
    }
    vr_db_result_free(r);r=NULL;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid AND state NOT IN ('succeeded','failed','canceled','completed','launch_failed'))"
      " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND (state::text IN ('draft','submitted','submitting','unknown') OR lease_owner IS NOT NULL OR lease_until IS NOT NULL))"
      " OR EXISTS(SELECT 1 FROM publish_jobs WHERE id<>$2::uuid AND platform::text='bilibili' AND aid::text=$3::text)"
      " OR EXISTS(SELECT 1 FROM outbox_events e WHERE e.aggregate_id=$2::uuid::text AND e.task_name='bilibili_publisher.auto_dub_p2' AND NOT(e.status IN ('dispatched','native_completed') AND EXISTS(SELECT 1 FROM operation_inbox i WHERE i.operation_key=e.operation_key AND i.status='completed')))",
       3,(const char *const[]){task,pub,aid_text},&yes,err)){goto done;}
    if(yes){status=fail(err,409,"conflict: historical archive has unsettled delivery or duplicate identity");goto done;}
    if(!query(tx,"SELECT CASE WHEN octet_length(output_json::text)<=2097152 THEN output_json::text ELSE '' END FROM dubbing_jobs WHERE id=$1::uuid AND task_id=$2::uuid AND status='succeeded' AND lease_owner IS NULL AND lease_until IS NULL FOR UPDATE",2,d,&r,err)){goto done;}
    if(!vr_db_result_rows(r)){status=fail(err,409,"conflict: historical dubbing not succeeded");goto done;}
    d_output=historical_doc(r,0,false);if(!d_output){goto done;}
    yyjson_val *out=yyjson_doc_get_root(d_output);
    if(!historical_uuid(yyjson_obj_get(out,"render_job_id"),render)){status=fail(err,409,"conflict: historical render identity missing");goto done;}
    snprintf(pref,sizeof(pref),"v2/dubbing/%s/historical-%s-",task,render);
    key=historical_identity(yyjson_obj_get(out,"video_key"));
    if(!key||strncmp(key,pref,strlen(pref))){status=fail(err,409,"conflict: historical recovered P2 key missing");goto done;}
    if(!same_string(yyjson_obj_get(yyjson_obj_get(out,"youdub"),"stage"),"done")){status=fail(err,409,"conflict: historical dubbing stage incomplete");goto done;}
    vr_db_result_free(r);r=NULL;snprintf(op,sizeof(op),"rust-historical-p2-render:%s",render);
    if(!query(tx,"SELECT i.id::text,CASE WHEN octet_length(i.result_json::text)<=2097152 THEN i.result_json::text ELSE '' END FROM operation_inbox i JOIN render_jobs r ON r.id=$1::uuid AND r.task_id=$2::uuid AND r.status::text='succeeded' AND r.lease_owner IS NULL AND r.lease_until IS NULL"
       " WHERE i.operation_key=$3::text AND i.runtime_engine='rust-historical-p2-render' AND i.task_id=$2::uuid AND i.status='completed'"
       " AND i.request_json->>'dubbing_id'=$4::text AND i.request_json->>'render_id'=$1::uuid::text AND i.result_json->>'historical_dubbing_id'=$4::text AND i.result_json->>'video_key'=$5::text FOR UPDATE OF i,r",
       5,(const char *const[]){render,task,op,dub,key},&r,err)){goto done;}
    if(!vr_db_result_rows(r)){status=fail(err,409,"conflict: exact historical recovery proof missing");goto done;}
    const char *rid=vr_db_result_value(r,0,0,NULL);if(!rid||strlen(rid)!=36){goto done;}memcpy(recovery,rid,37);
    r_result=historical_doc(r,1,false);if(!r_result){goto done;}
    yyjson_val *proof=yyjson_doc_get_root(r_result);
    if(!historical_uuid(yyjson_obj_get(proof,"asset_id"),asset)){status=fail(err,409,"conflict: recovery asset missing");goto done;}
    sha=historical_identity(yyjson_obj_get(proof,"sha256"));
    if(!historical_hash(sha)){status=fail(err,409,"conflict: recovery checksum missing");goto done;}
    if(!historical_positive(yyjson_obj_get(proof,"size_bytes"),&size)){status=fail(err,409,"conflict: recovery size missing");goto done;}
    snprintf(size_text,sizeof(size_text),"%lld",(long long)size);
    vr_db_result_free(r);r=NULL;
    if(!query(tx,"SELECT o.storage_key FROM storage_objects o JOIN assets a ON a.storage_key=o.storage_key WHERE a.id=$1::uuid AND a.task_id=$2::uuid AND a.kind::text='video_dubbed' AND o.storage_key=$3::text AND a.sha256=$4::text AND a.size_bytes=$5::bigint AND o.checksum_sha256=$4::text AND o.size_bytes=$5::bigint AND o.state='live' AND EXISTS(SELECT 1 FROM storage_object_refs ref WHERE ref.storage_key=o.storage_key AND ref.owner_type='task' AND ref.owner_id=$2::uuid AND ref.role='video_dubbed') FOR UPDATE OF o",
       5,(const char *const[]){asset,task,key,sha,size_text},&r,err)){goto done;}
    if(!vr_db_result_rows(r)){status=fail(err,409,"conflict: historical P2 asset ledger mismatch");goto done;}
    vr_db_result_free(r);r=NULL;
    if(depth_ok(meta_copy,meta_length))p_meta=yyjson_read(meta_copy,meta_length,0);
    if(!p_meta)goto done;
    if(source){
        if(strlen(key)>=sizeof(source->key)||!historical_proof(source->recorded_proof,pub,dub,recovery,aid,cid,bvid,key,sha,size)){
            status=fail(err,409,"conflict: historical P2 source evidence changed");goto done;
        }
        source->aid=aid;source->cid=cid;source->size=size;
        memcpy(source->bvid,bvid,strlen(bvid)+1U);
        memcpy(source->key,key,strlen(key)+1U);
        memcpy(source->sha,sha,sizeof(source->sha));
        memcpy(source->recovery,recovery,sizeof(source->recovery));
        status=200;goto done;
    }
    if(!command(tx,"SELECT pg_advisory_xact_lock($1::bigint)",1,(const char *const[]){aid_text},false,err))goto done;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE aid=$1::bigint AND publish_job_id<>$2::uuid)",2,(const char *const[]){aid_text,pub},&yes,err))goto done;
    if(yes){status=fail(err,409,"conflict: another P2 intent owns the archive");goto done;}
    yyjson_val *m=yyjson_doc_get_root(p_meta);
    const char *p1=historical_identity(yyjson_obj_get(yyjson_obj_get(m,"meta"),"title"));
    if(!p1)p1=historical_identity(yyjson_obj_get(m,"title"));
    if(!p1)p1="已发布视频";
    if(!p2_title_text(request_title,p1,strlen(p1),title)){status=fail(err,400,"invalid input: P2 title must contain 1–80 printable characters");goto done;}
    if(!query(tx,"SELECT runtime_engine,task_id::text,CASE WHEN octet_length(request_json::text)<=2097152 THEN request_json::text ELSE '' END,p2_state,p2_title,p2_attempt::text FROM operation_inbox WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){pub},&r,err))goto done;
    if(vr_db_result_rows(r)){
        if(!col(r,0,"rust-historical-p2-append")||!col(r,1,task)){
            status=fail(err,409,"conflict: historical P2 intent identity collision");goto done;
        }
        prior=historical_doc(r,2,false);if(!prior)goto done;
        if(!historical_proof(yyjson_doc_get_root(prior),pub,dub,recovery,aid,cid,bvid,key,sha,size)||!col(r,4,title)){
            status=fail(err,409,"conflict: historical P2 intent identity collision");goto done;
        }
        const char *state=col(r,3,"queued")?"queued":col(r,3,"uploading")?"uploading":col(r,3,"uploaded")?"uploaded":col(r,3,"submitting")?"submitting":NULL;
        if(state){status=historical_reply(response,pub,dub,aid,state,vr_db_result_value(r,0,5,NULL))?200:500;goto done;}
        status=fail(err,409,"conflict: historical P2 intent already settled; explicit reconciliation required");goto done;
    }
    vr_db_result_free(r);r=NULL;
    if(cancel&&atomic_load(cancel)){status=fail(err,503,"P2 admission interrupted");goto done;}
    snprintf(cid_text,sizeof(cid_text),"%lld",(long long)cid);
    if(!command(tx,"INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status,request_json,completed_at,p2_dubbing_job_id,p2_aid,p2_output_video_key,p2_title,p2_state,p2_attempt,p2_created_at)"
       " VALUES($1::uuid,'rust-historical-p2-append:'||$1::uuid::text,'rust-historical-p2-append',$2::uuid,'completed',"
       " jsonb_build_object('publish_job_id',$1::uuid,'historical_dubbing_id',$3::uuid,'recovery_id',$4::uuid,'aid',$5::bigint,'p1_cid',$6::bigint,'bvid',$7::text,'video_key',$8::text,'sha256',$9::text,'size_bytes',$10::bigint),"
       " now(),$4::uuid,$5::bigint,$8::text,$11::text,'queued',1,now())",
       11,(const char *const[]){pub,task,dub,recovery,aid_text,cid_text,bvid,key,sha,size_text,title},true,err))goto done;
    if(!command(tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES($1::text,'native_bilibili_p2',$2::uuid,'p2_video') ON CONFLICT DO NOTHING",2,(const char *const[]){key,pub},false,err))goto done;
    if(cancel&&atomic_load(cancel)){status=fail(err,503,"P2 admission interrupted");goto done;}
    if(!reply(response,pub,dub,aid,"queued",1))goto done;
    *commit=true;status=200;
done:
    free(meta_copy);vr_db_result_free(r);yyjson_doc_free(p_response);yyjson_doc_free(p_meta);yyjson_doc_free(d_output);yyjson_doc_free(r_result);yyjson_doc_free(prior);return status;
}
int vr_bili_p2_admit(vr_db_pool *db,const vr_config *cfg,const char *task,const char *pub,
    const char *raw,size_t length,const atomic_bool *cancel,char **response,bool *plain_error,vr_error *err){
    *response=NULL;*plain_error=false;vr_error_clear(err);
    yyjson_doc *body=NULL,*meta=NULL,*archive=NULL;yyjson_val *title_value=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    char dub[37],key[1025],checked[1025],title[321],aid_text[32];int64_t aid=0,attempt=1;
    int status=500;bool found=false;
    if(!raw||!length||length>BODY_LIMIT||!depth_ok(raw,length)||!(body=yyjson_read(raw,length,0))){
        *plain_error=true;status=fail(err,400,"Failed to parse the request body as JSON");goto done;
    }
    if(!request_fields(yyjson_doc_get_root(body),dub,&title_value)){
        *plain_error=true;status=fail(err,422,"Failed to deserialize the JSON body into the target type");goto done;
    }
    if(cancel&&atomic_load(cancel))goto done;
    if(!vr_db_transaction_begin(db,&tx,err)||!command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,err))goto done;
    const char *t[]={task},*p[]={pub,task};
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM tasks t WHERE t.id=$1::uuid AND (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id)))",1,t,&found,err))goto done;
    if(!found){status=fail(err,404,"resource not found: V2 task not found");goto done;}
    if(!cfg->native_bilibili_allowed){status=fail(err,409,"conflict: native Bilibili publishing disabled");goto done;}
    if(!predicate(tx,"SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'bilibili')='boolean' THEN (value_json->>'bilibili')::boolean ELSE true END FROM app_settings WHERE key='publish.platforms'),true)",0,NULL,&found,err))goto done;
    if(!found){status=fail(err,409,"conflict: native Bilibili publishing disabled");goto done;}
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE id=$1::uuid AND task_id=$2::uuid) AND NOT EXISTS(SELECT 1 FROM vr2_jobs WHERE id=$1::uuid AND task_id=$2::uuid AND stage='publish')",2,p,&found,err))goto done;
    if(found){
        if(!historical_enabled()){status=fail(err,409,"conflict: historical append requires native-only mode after legacy drain");goto done;}
        bool commit=false;
        status=historical_admit(tx,task,pub,dub,title_value,cancel,response,&commit,NULL,err);
        if(status==200&&commit){
            if(!vr_db_transaction_commit(tx,err)){tx=NULL;status=500;goto done;}
            tx=NULL;
        }
        goto done;
    }
    status=dubbing_key(tx,task,dub,false,key,err);if(status!=200)goto done;status=500;
    if(!query(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",1,t,&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,409,"conflict: P2 task ownership changed");goto done;}
    vr_db_result_free(r);r=NULL;
    /* Recheck committed/current proof and retain shared asset/object locks
     * until ref insert/commit; stale or deleting media cannot be admitted. */
    status=dubbing_key(tx,task,dub,true,checked,err);if(status!=200)goto done;status=500;
    if(strcmp(key,checked)){status=fail(err,409,"conflict: P2 requires verified same-task YouDub, current original video and current SRT");goto done;}
    status=pin_original_video(tx,cfg,task,key,cancel,err);if(status!=200)goto done;status=500;
    if(!query(tx,"SELECT CASE WHEN octet_length(j.result::text)<=2097152 THEN j.result::text ELSE NULL END,j.state,"
        "COALESCE(octet_length(j.result::text)>2097152,false) FROM vr2_jobs j JOIN tasks m ON m.id=j.task_id AND m.runtime_owner='rust'"
        " WHERE j.id=$1::uuid AND j.task_id=$2::uuid AND j.stage='publish' FOR UPDATE OF j",2,p,&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,404,"resource not found: native publish job not found");goto done;}
    if(!col(r,1,"succeeded")){status=fail(err,409,"conflict: original archive must be confirmed published");goto done;}
    if(col(r,2,"t")){status=fail(err,501,"P2 publication receipt exceeds validation budget");goto done;}
    size_t n=0;const char *result=vr_db_result_value(r,0,0,&n);
    if(result){if(!depth_ok(result,n)||(archive=yyjson_read(result,n,0))==NULL)goto done;}
    status=receipt(archive,&aid,err);if(status!=200)goto done;status=500;
    vr_db_result_free(r);r=NULL;snprintf(aid_text,sizeof(aid_text),"%lld",(long long)aid);
    const char *aid_params[]={aid_text},*other[]={aid_text,pub};
    if(!command(tx,"SELECT pg_advisory_xact_lock($1::bigint)",1,aid_params,false,err))goto done;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE aid=$1::bigint AND publish_job_id<>$2::uuid)",2,other,&found,err))goto done;
    if(found){status=fail(err,409,"conflict: another P2 intent owns the archive");goto done;}
    status=saved_title(tx,cfg,task,&meta,err);if(status!=200)goto done;status=500;
    if(!p2_title(title_value,meta,title)){status=fail(err,400,"invalid input: P2 title must contain 1–80 printable characters");goto done;}
    if(!query(tx,"SELECT task_id::text,dubbing_job_id::text,title,state,attempt,aid FROM vr2_bilibili_p2_appends WHERE publish_job_id=$1::uuid FOR UPDATE",1,p,&r,err))goto done;
    bool prior=vr_db_result_rows(r)!=0;
    if(prior){
        if(!col(r,0,task)){status=fail(err,409,"conflict: P2 append task mismatch");goto done;}
        if(!integer(r,4,&attempt))goto done;
        int64_t prior_aid=0;
        if(!integer(r,5,&prior_aid)||prior_aid!=aid){status=fail(err,409,"conflict: P2 append archive identity changed");goto done;}
        if(!col(r,3,"failed")){
            const char *state=col(r,3,"queued")?"queued":col(r,3,"uploaded")?"uploaded":
                col(r,3,"uploading")?"uploading":col(r,3,"submitting")?"submitting":NULL;
            if(state&&col(r,1,dub)&&col(r,2,title)){status=reply(response,pub,dub,aid,state,attempt)?200:500;goto done;}
            status=fail(err,409,"conflict: P2 append already exists; unknown/published edits must not be repeated");goto done;
        }
        if(attempt>=32){status=fail(err,409,"conflict: P2 attempt limit exceeded");goto done;}
        attempt++;
    }
    vr_db_result_free(r);r=NULL;
    if(cancel&&atomic_load(cancel)){status=fail(err,503,"P2 admission interrupted");goto done;}
    if(prior){
        const char *args[]={pub,dub,key,title};
        if(!command(tx,"UPDATE vr2_bilibili_p2_appends SET dubbing_job_id=$2::uuid,output_video_key=$3,title=$4,state='queued',attempt=attempt+1,"
            " uploaded_filename=NULL,uploaded_cid=NULL,last_error=NULL,operator_evidence=NULL,claimed_at=NULL,finished_at=NULL,updated_at=now() WHERE publish_job_id=$1::uuid",4,args,true,err))goto done;
        const char *refs[]={OWNER,pub};
        if(!command(tx,"DELETE FROM storage_object_refs WHERE owner_type=$1 AND owner_id=$2::uuid",2,refs,false,err))goto done;
    }else{
        const char *args[]={pub,task,dub,aid_text,key,title};unsigned long rows=0;
        if(!query(tx,"UPDATE operation_inbox SET p2_dubbing_job_id=$3::uuid,p2_aid=$4::bigint,p2_output_video_key=$5,p2_title=$6,p2_state='queued',p2_attempt=1,"
            " p2_created_at=now(),updated_at=now() WHERE id=$1::uuid AND task_id=$2::uuid AND stage='publish' AND runtime_engine='rust-v2' AND p2_state IS NULL",6,args,&r,err))goto done;
        if(!vr_db_result_affected_rows(r,&rows))goto done;
        vr_db_result_free(r);r=NULL;
        if(rows!=1){status=fail(err,409,"conflict: original publish stage no longer owns the Bilibili P2 append");goto done;}
    }
    const char *refs[]={key,OWNER,pub};
    if(!command(tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES($1,$2,$3::uuid,'p2_video') ON CONFLICT DO NOTHING",3,refs,false,err))goto done;
    if(cancel&&atomic_load(cancel)){status=fail(err,503,"P2 admission interrupted");goto done;}
    if(!reply(response,pub,dub,aid,"queued",attempt))goto done;
    if(!vr_db_transaction_commit(tx,err)){tx=NULL;goto done;}
    tx=NULL;status=200;
done:
    if(status!=200){free(*response);*response=NULL;}
    if(status==500)vr_error_set(err,VR_ERROR_INTERNAL,"internal server error");
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(body);yyjson_doc_free(meta);yyjson_doc_free(archive);
    return status;
}

/* Match only the four typed Chrono UTC timestamps. This single snapshot
 * returns no operation request or result JSON other than the historical
 * public dubbing UUID explicitly projected by the original get handler. */
#define P2_US(expr) "to_char((" expr ") AT TIME ZONE 'UTC','US')"
#define P2_UTC(expr) "(to_char((" expr ") AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS') ||" \
    " CASE WHEN " P2_US(expr) "='000000' THEN '' WHEN right(" P2_US(expr) ",3)='000' THEN '.'||left(" P2_US(expr) ",3)" \
    " ELSE '.'||" P2_US(expr) " END ||'Z')"
static int append_record(vr_db_transaction *tx,const char *task,const char *pub,
    char **response,vr_error *err){
    vr_db_result *r=NULL;int status=500;const char *p[]={pub,task};
    if(!query(tx,
      "WITH record AS (SELECT jsonb_build_object('publish_job_id',a.publish_job_id,'task_id',a.task_id,"
      " 'dubbing_job_id',CASE WHEN o.runtime_engine='rust-historical-p2-append'"
      " THEN (o.request_json->>'historical_dubbing_id')::uuid ELSE a.dubbing_job_id END,"
      " 'aid',a.aid,'output_video_key',a.output_video_key,'title',a.title,'state',a.state,'attempt',a.attempt,"
      " 'uploaded_filename',a.uploaded_filename,'uploaded_cid',a.uploaded_cid,'last_error',a.last_error,"
      " 'operator_evidence',a.operator_evidence,'claimed_at'," P2_UTC("a.claimed_at") ",'finished_at'," P2_UTC("a.finished_at")
      ",'created_at'," P2_UTC("a.created_at") ",'updated_at'," P2_UTC("a.updated_at") ")::text AS body,"
      " (o.runtime_engine='rust-historical-p2-append' AND o.request_json->>'historical_dubbing_id' IS NULL) AS invalid"
      " FROM vr2_bilibili_p2_appends a JOIN operation_inbox o ON o.id=a.publish_job_id"
      " WHERE a.publish_job_id=$1::uuid AND a.task_id=$2::uuid)"
      " SELECT CASE WHEN octet_length(body)<=2097152 THEN body END,invalid FROM record",2,p,&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,404,"resource not found: P2 append not found");goto done;}
    if(col(r,1,"t"))goto done;
    size_t n=0;const char *body=vr_db_result_value(r,0,0,&n);
    if(!body||n>2U*1024U*1024U||!(*response=malloc(n+1U)))goto done;
    memcpy(*response,body,n);(*response)[n]=0;
    status=200;
done:
    vr_db_result_free(r);
    return status;
}
int vr_bili_p2_read(vr_db_pool *db,const char *task,const char *pub,
    const atomic_bool *cancel,char **response,vr_error *err){
    vr_db_transaction *tx=NULL;bool visible=false;
    *response=NULL;vr_error_clear(err);int status=500;
    if(cancel&&atomic_load(cancel))goto done;
    if(!vr_db_transaction_begin(db,&tx,err)||
       !command(tx,"SET TRANSACTION READ ONLY",0,NULL,false,err)||
       !command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,err))goto done;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)",1,&task,&visible,err))goto done;
    if(!visible){status=fail(err,404,"resource not found: task not found");goto done;}
    status=append_record(tx,task,pub,response,err);
    if(cancel&&atomic_load(cancel))status=500;
done:
    if(status!=200){free(*response);*response=NULL;}
    if(status==500)vr_error_set(err,VR_ERROR_INTERNAL,"internal server error");
    if(tx)vr_db_transaction_rollback(tx);
    return status;
}
static bool resolve_fields(yyjson_val *root,bool *published,yyjson_val **evidence){
    yyjson_val *decision=NULL;*evidence=NULL;
    if(yyjson_is_obj(root)){
        size_t i,n;yyjson_val *k,*v;
        yyjson_obj_foreach(root,i,n,k,v){
            if(yyjson_equals_str(k,"published")){if(decision)return false;decision=v;}
            else if(yyjson_equals_str(k,"evidence")){if(*evidence)return false;*evidence=v;}
            else return false;
        }
    }else if(yyjson_is_arr(root)&&yyjson_arr_size(root)==2U){
        decision=yyjson_arr_get(root,0);*evidence=yyjson_arr_get(root,1);
    }
    if(!yyjson_is_bool(decision)||!yyjson_is_str(*evidence))return false;
    *published=yyjson_get_bool(decision);return true;
}
static bool resolve_evidence(yyjson_val *field){
    const char *s=yyjson_get_str(field);size_t n=yyjson_get_len(field),start,trimmed;
    if(!s||n>4096U*4U||memchr(s,0,n)||!vr_management_trim_unicode_space(s,n,&start,&trimmed))return false;
    size_t total=0,active=0;
    for(size_t i=0;i<n;i++){
        if(((unsigned char)s[i]&0xc0U)==0x80U)continue;
        if(++total>4096U)return false;
        if(i>=start&&i-start<trimmed)active++;
    }
    return active>=20U;
}
static int historical_resolution_source(vr_db_transaction *tx,const vr_config *cfg,const char *task,const char *pub,
    vr_db_result *row,const atomic_bool *cancel,historical_p2_source *source,vr_error *err){
    if(!historical_enabled())
        return fail(err,409,"conflict: historical append disabled");
    yyjson_doc *proof=historical_doc(row,6,false);
    char dub[37];bool unused_commit=false;
    source->recorded_proof=proof?yyjson_doc_get_root(proof):NULL;
    int status=409;
    if(!historical_uuid(yyjson_obj_get(source->recorded_proof,"historical_dubbing_id"),dub))
        status=fail(err,409,"conflict: historical dubbing proof invalid");
    else
        status=historical_admit(tx,task,pub,dub,NULL,cancel,NULL,&unused_commit,source,err);
    yyjson_doc_free(proof);source->recorded_proof=NULL;
    if(status!=200)return status;
    int64_t aid=0;
    if(!integer(row,3,&aid)||source->aid!=aid||!col(row,4,source->recovery)||!col(row,5,source->key))
        return fail(err,409,"conflict: historical P2 source evidence changed");
    uint64_t size=0,initial=0;char sha[65];
    int fd=vr_storage_open_file(cfg->storage_root,source->key,&initial,err);
    if(fd<0)return fail(err,409,"conflict: historical P2 bytes unavailable");
    bool ok=initial==(uint64_t)source->size&&
        vr_storage_fd_sha256_controlled(fd,sha,&size,p2_hash_active,(void *)cancel,err)&&
        size==initial&&!strcmp(sha,source->sha);
    (void)close(fd);
    if(cancel&&atomic_load(cancel))return fail(err,503,"P2 resolution interrupted");
    return ok?200:fail(err,409,"conflict: historical P2 bytes changed");
}
static int native_resolution_owner(vr_db_pool *db,vr_db_transaction *tx,const vr_config *cfg,
    const char *task,const char *pub,int64_t aid,int64_t cid,const atomic_bool *cancel,vr_error *err){
    vr_db_result *r=NULL,*legacy=NULL;yyjson_doc *receipt_doc=NULL,*direct_doc=NULL;int status=500;
    char account[37],original[37];const char *account_id=NULL,*fingerprint=NULL,*binding=NULL;
    if(!query(tx,"SELECT CASE WHEN octet_length(j.result::text)<=2097152 THEN j.result::text END,"
       " CASE WHEN octet_length(w.configuration::text)<=2097152 THEN COALESCE(w.configuration->'bilibili_direct_v1','null'::jsonb)::text END"
       " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id"
       " WHERE j.id=$1::uuid AND j.task_id=$2::uuid AND j.stage='publish' AND j.state='succeeded'",
       2,(const char *const[]){pub,task},&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,409,"conflict: confirmed native archive receipt missing");goto done;}
    receipt_doc=historical_doc(r,0,false);direct_doc=historical_doc(r,1,false);
    int64_t receipt_aid=0;
    status=receipt(receipt_doc,&receipt_aid,err);if(status!=200)goto done;
    if(receipt_aid!=aid){status=fail(err,409,"conflict: confirmed native archive identity changed");goto done;}
    status=500;
    if(!direct_doc)goto done;
    yyjson_val *direct=yyjson_doc_get_root(direct_doc),*confirmed=yyjson_doc_get_root(receipt_doc);
    if(!yyjson_is_null(direct)){
        yyjson_val *id=yyjson_obj_get(direct,"account_id");
        if(id&&!yyjson_is_null(id)){
            if(!historical_uuid(id,account)){status=fail(err,409,"conflict: invalid original account identity");goto done;}
            account_id=account;yyjson_val *fp=yyjson_obj_get(direct,"cookie_fingerprint");
            fingerprint=historical_identity(fp);
            if(!fingerprint||yyjson_get_len(fp)!=64U||!historical_hash(fingerprint)){
                status=fail(err,409,"conflict: original account credential fingerprint missing");goto done;
            }
        }
        if(!historical_uuid(yyjson_obj_get(direct,"publish_job_id"),original)){
            status=fail(err,409,"conflict: original publish job identity missing");goto done;
        }
        const char *bvid=historical_identity(yyjson_obj_get(confirmed,"bvid"));
        if(!bvid||strlen(bvid)!=yyjson_get_len(yyjson_obj_get(confirmed,"bvid")))goto done;
        if(!query(tx,"SELECT account_id IS NOT DISTINCT FROM $4::uuid FROM publish_jobs"
            " WHERE id=$1::uuid AND task_id=$2::uuid AND state::text='published' AND bvid=$3::text FOR SHARE",
            4,(const char *const[]){original,task,bvid,account_id},&legacy,err))goto done;
        if(vr_db_result_rows(legacy)!=1U||!col(legacy,0,"t")){
            status=fail(err,409,"conflict: original publish account or archive identity changed");goto done;
        }
    }
    yyjson_val *bound=yyjson_obj_get(confirmed,"publication_binding");
    if(bound){
        yyjson_val *id=yyjson_obj_get(bound,"account_id"),*sha=yyjson_obj_get(bound,"credential_sha256");
        binding=historical_identity(sha);
        if(!yyjson_is_obj(bound)||yyjson_obj_size(bound)!=2U||
           !(account_id?same_string(id,account_id):yyjson_is_null(id))||
           !binding||yyjson_get_len(sha)!=64U||!historical_hash(binding)){
            status=fail(err,409,"conflict: confirmed archive credential binding is invalid");goto done;
        }
    }
    status=vr_bili_p2_owner_matches(db,tx,cfg,aid,cid,0,NULL,account_id,fingerprint,binding,cancel,err);
done:
    vr_db_result_free(r);vr_db_result_free(legacy);
    yyjson_doc_free(receipt_doc);yyjson_doc_free(direct_doc);return status;
}
int vr_bili_p2_resolve(vr_db_pool *db,const vr_config *cfg,const char *task,const char *pub,
    const char *raw,size_t length,const atomic_bool *cancel,char **response,bool *plain_error,vr_error *err){
    *response=NULL;*plain_error=false;vr_error_clear(err);
    int status=500;bool published=false,visible=false;
    yyjson_doc *body=NULL;yyjson_val *evidence=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL,*locked=NULL;
    const char *p[]={pub,task};
    if(!raw||!length||length>BODY_LIMIT||!depth_ok(raw,length)||!(body=yyjson_read(raw,length,0))){
        *plain_error=true;status=fail(err,400,"Failed to parse the request body as JSON");goto done;
    }
    if(!resolve_fields(yyjson_doc_get_root(body),&published,&evidence)){
        *plain_error=true;status=fail(err,422,"Failed to deserialize the JSON body into the target type");goto done;
    }
    if(cancel&&atomic_load(cancel)){status=fail(err,503,"P2 resolution interrupted");goto done;}
    if(!vr_db_transaction_begin(db,&tx,err)||
       !command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,err))goto done;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM tasks t WHERE t.id=$1::uuid AND (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id)))",1,&task,&visible,err))goto done;
    if(!visible){status=fail(err,404,"resource not found: V2 task not found");goto done;}
    if(!resolve_evidence(evidence)){status=fail(err,400,"invalid input: P2 resolution requires 20–4096 characters of evidence");goto done;}
    if(!query(tx,"SELECT p2_state,runtime_engine,p2_uploaded_cid,p2_aid,p2_dubbing_job_id::text,p2_output_video_key,"
       " CASE WHEN runtime_engine='rust-historical-p2-append' AND octet_length(request_json::text)<=2097152 THEN request_json::text END,"
       " xmin::text,workflow_id::text"
       " FROM operation_inbox"
       " WHERE id=$1::uuid AND task_id=$2::uuid AND p2_state IS NOT NULL AND"
       " ((runtime_engine='rust-v2' AND stage='publish') OR runtime_engine='rust-historical-p2-append')",2,p,&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,404,"resource not found: P2 append not found");goto done;}
    if(!col(r,0,"unknown")){status=fail(err,409,"conflict: only unknown P2 outcome can be manually resolved");goto done;}
    bool historical=col(r,1,"rust-historical-p2-append");historical_p2_source source={0};
    if(historical&&!published){
        status=fail(err,409,"conflict: historical unknown P2 requires verified owner-side publication; failed replay remains disabled");goto done;
    }
    int64_t cid=0,aid=0;
    if(published&&(!integer(r,2,&cid)||cid<=0||!integer(r,3,&aid)||aid<=0)){
        status=fail(err,409,"conflict: P2 CID or archive identity unavailable; cannot prove publication");goto done;
    }
    if(historical){
        /* Keep the historical admission lock order: task and source proof,
         * then intent. Reject an intent that changed during source validation. */
        status=historical_resolution_source(tx,cfg,task,pub,r,cancel,&source,err);
        if(status!=200)goto done;
        if(cid==source.cid){status=fail(err,409,"conflict: historical P2 CID duplicates P1");goto done;}
        status=500;
    }else if(published){
        /* The native scheduler locks workflow before its operation row. */
        const char *workflow=vr_db_result_value(r,0,8,NULL);
        if(!workflow){status=fail(err,409,"conflict: confirmed native archive receipt missing");goto done;}
        if(!query(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid FOR SHARE",2,
           (const char *const[]){workflow,task},&locked,err))goto done;
        if(vr_db_result_rows(locked)!=1U){status=fail(err,409,"conflict: confirmed native archive receipt missing");goto done;}
        vr_db_result_free(locked);locked=NULL;
    }
    const char *version=vr_db_result_value(r,0,7,NULL);
    if(!version||!query(tx,"SELECT id FROM operation_inbox WHERE id=$1::uuid AND task_id=$2::uuid"
       " AND p2_state='unknown' AND xmin::text=$3::text FOR UPDATE",3,(const char *const[]){pub,task,version},&locked,err))goto done;
    if(vr_db_result_rows(locked)!=1U){status=fail(err,409,"conflict: P2 resolution was concurrently modified");goto done;}
    if(published){
        status=historical?vr_bili_p2_owner_matches(db,tx,cfg,aid,cid,source.cid,source.bvid,NULL,NULL,NULL,cancel,err):
            native_resolution_owner(db,tx,cfg,task,pub,aid,cid,cancel,err);
        if(status!=200)goto done;
        status=500;
    }
    if(cancel&&atomic_load(cancel)){status=fail(err,503,"P2 resolution interrupted");goto done;}
    const char *change[]={pub,task,yyjson_get_str(evidence),published?"published":"failed"};
    if(!command(tx,"UPDATE operation_inbox SET p2_state=$4::text,p2_operator_evidence=$3::text,"
       " p2_finished_at=now(),p2_last_error=NULL,updated_at=now()"
       " WHERE id=$1::uuid AND task_id=$2::uuid AND p2_state='unknown'",4,change,true,err))goto done;
    /* Hold the intent lock through ref deletion. A fresh admission cannot
     * install its ref until it can see this outcome and take the row lock. */
    if(!command(tx,"DELETE FROM storage_object_refs WHERE owner_type=$1::text AND owner_id=$2::uuid",
       2,(const char *const[]){OWNER,pub},false,err))goto done;
    status=append_record(tx,task,pub,response,err);
    if(status!=200)goto done;
    bool committed=vr_db_transaction_commit(tx,err);tx=NULL;
    if(!committed)status=500;
done:
    if(status!=200){free(*response);*response=NULL;}
    if(status==500)vr_error_set(err,VR_ERROR_INTERNAL,"internal server error");
    vr_db_result_free(locked);vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(body);return status;
}
