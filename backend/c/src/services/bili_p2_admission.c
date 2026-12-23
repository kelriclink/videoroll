#define _POSIX_C_SOURCE 200809L
#include "videoroll/bili_p2_admission.h"
#include "videoroll/agent_verification.h"
#include "videoroll/management.h"
#include "videoroll/storage.h"
#include <yyjson.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
typedef enum{KEY_INVALID,KEY_NATIVE,KEY_HELD} key_scope;
static key_scope scope(const char *key,size_t n,const char *task){
    static const char *const native_dirs[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};
    static const char *const legacy_dirs[]={"raw","final","sub","work","log","meta","dub"};
    if(!vr_storage_key_valid(key,n))return KEY_INVALID;
    const bool native=n>=3U&&!memcmp(key,"v2/",3U);
    const char *prefix=native?key+3:key,*slash=strchr(prefix,'/');
    if(!slash)return native?KEY_HELD:KEY_INVALID;
    const char *const *dirs=native?native_dirs:legacy_dirs;
    const size_t count=native?sizeof(native_dirs)/sizeof(native_dirs[0]):sizeof(legacy_dirs)/sizeof(legacy_dirs[0]);
    bool known=false;
    for(size_t i=0;i<count;i++)if(strlen(dirs[i])==(size_t)(slash-prefix)&&!memcmp(prefix,dirs[i],(size_t)(slash-prefix))){known=true;break;}
    if(!known)return native?KEY_HELD:KEY_INVALID;
    const char *owner=slash+1,*tail=strchr(owner,'/');char id[37];
    if(!uuid(owner,tail?(size_t)(tail-owner):strlen(owner),id))return native?KEY_HELD:KEY_INVALID;
    if(strcmp(id,task))return KEY_INVALID;
    if(!tail)return native?KEY_HELD:KEY_INVALID;
    return native?KEY_NATIVE:KEY_HELD;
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
    else if(scope(key,n,task)==KEY_HELD)status=fail(err,501,"P2 original-layout or ambiguous native asset proof is not migrated");
    else{memcpy(out,key,n);out[n]=0;status=200;}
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
static bool p2_title(yyjson_val *title,yyjson_doc *meta,char out[321]){
    const char *text=NULL;size_t n=0,start=0,trimmed=0;
    if(title){text=yyjson_get_str(title);n=yyjson_get_len(title);
        if(!vr_management_trim_unicode_space(text,n,&start,&trimmed))return false;}
    size_t prefix=0;
    if(trimmed){text+=start;n=trimmed;}
    else{
        static const char old[]="【熟肉】";static const char dubbing[]="【中配】";
        yyjson_val *v=meta?object_last(yyjson_doc_get_root(meta),"title"):NULL;
        if(yyjson_is_str(v)){text=yyjson_get_str(v);n=yyjson_get_len(v);}
        else{text="已发布视频";n=strlen(text);}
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
        bool enabled=env_mode("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY",false)&&env_mode("VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE",true)&&!env_mode("VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL",true);
        status=enabled?fail(err,501,"historical P2 append admission is not migrated"):
            fail(err,409,"conflict: historical append requires native-only mode after legacy drain");goto done;
    }
    status=dubbing_key(tx,task,dub,false,key,err);if(status!=200)goto done;status=500;
    if(!query(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",1,t,&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,409,"conflict: P2 task ownership changed");goto done;}
    vr_db_result_free(r);r=NULL;
    /* Recheck committed/current proof and retain shared asset/object locks
     * until ref insert/commit; stale or deleting media cannot be admitted. */
    status=dubbing_key(tx,task,dub,true,checked,err);if(status!=200)goto done;status=500;
    if(strcmp(key,checked)){status=fail(err,409,"conflict: P2 requires verified same-task YouDub, current original video and current SRT");goto done;}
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
int vr_bili_p2_read(vr_db_pool *db,const char *task,const char *pub,
    const atomic_bool *cancel,char **response,vr_error *err){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    *response=NULL;vr_error_clear(err);int status=500;
    bool visible=false;const char *t[]={task},*p[]={pub,task};
    if(cancel&&atomic_load(cancel))goto done;
    if(!vr_db_transaction_begin(db,&tx,err)||
       !command(tx,"SET TRANSACTION READ ONLY",0,NULL,false,err)||
       !command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,err))goto done;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)",1,t,&visible,err))goto done;
    if(!visible){status=fail(err,404,"resource not found: task not found");goto done;}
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
    if(cancel&&atomic_load(cancel))goto done;
    status=200;
done:
    if(status!=200){free(*response);*response=NULL;}
    if(status==500)vr_error_set(err,VR_ERROR_INTERNAL,"internal server error");
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return status;
}
