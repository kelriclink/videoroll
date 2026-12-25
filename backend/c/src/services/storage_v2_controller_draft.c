#define _GNU_SOURCE
#include "videoroll/storage_v2_controller_draft.h"
#include "videoroll/storage.h"
#include "yyjson.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define FRAME_MAX (2U*1024U*1024U)
#define ROW_MAX 4096U
/* No issuer, no production dispatch. Authenticated exact route owner must
 * also be a private independent DB/supervisor. Hold can target only an
 * exact authorized storage key, never a request-selected database. */
struct vr_storage_v2_owner {
    vr_db_pool *db;pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],marker[128],hold_key[1025];
    bool private_db,private_namespaces,exclusive_db,authenticated,tainted,attempt_active,commit_ack;
    bool attempted_row_present,rollback_unconfirmed;
    uint64_t authorized_hold_seconds,attempted_seconds;
    char attempted_key[1025],expected_row[ROW_MAX+1U];
};
static vr_storage_v2_owner *registered=NULL;
static bool authority(const vr_storage_v2_owner *a,vr_db_pool *db){
#if defined(VR_ENABLE_QUALIFIED_STORAGE_V2) && VR_ENABLE_QUALIFIED_STORAGE_V2 == 1
    struct stat m,n;
    return a&&a==registered&&!a->tainted&&a->db==db&&a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&
       a->private_db&&a->private_namespaces&&a->exclusive_db&&a->authenticated&&
       memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&memchr(a->marker,0,sizeof(a->marker))&&a->marker[0]&&
       memchr(a->hold_key,0,sizeof(a->hold_key))&&a->authorized_hold_seconds<=31536000U&&!stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&
       m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
#else
    (void)a;(void)db;(void)registered;return false;
#endif
}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static int fail(vr_error *e,int status,const char *why){
    vr_error_set(e,status==400||status==422?VR_ERROR_INVALID_ARGUMENT:status==409?VR_ERROR_CONFLICT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",why);
    return status;
}
static bool keyeq(yyjson_val *v,const char *key){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(key)&&!memcmp(yyjson_get_str(v),key,strlen(key));
}
static bool bounded_tree(yyjson_val *v,unsigned depth,size_t *nodes){
    if(++*nodes>100000U)return false;
    if(!yyjson_is_obj(v)&&!yyjson_is_arr(v))return true;
    if(depth>=127U)return false;
    yyjson_val *k,*x;size_t i,n;
    if(yyjson_is_obj(v)){yyjson_obj_foreach(v,i,n,k,x){if(!bounded_tree(x,depth+1U,nodes))return false;}}
    else{yyjson_arr_foreach(v,i,n,x){if(!bounded_tree(x,depth+1U,nodes))return false;}}return true;
}
static bool u64(yyjson_val *v,uint64_t *out){
    if(!yyjson_is_raw(v)||!yyjson_get_len(v))return false;
    const char *s=yyjson_get_raw(v);uint64_t n=0;
    for(size_t i=0;i<yyjson_get_len(v);++i){
        if(s[i]<'0'||s[i]>'9')return false;unsigned d=(unsigned)(s[i]-'0');
        if(n>(UINT64_MAX-d)/10U)return false;n=n*10U+d;
    }*out=n;return true;
}
int vr_storage_v2_hold_decode_draft(const char *raw,size_t n,vr_storage_v2_hold_request *out,vr_error *e){
    if(!out||out->key[0]||out->seconds||!raw||n>FRAME_MAX)return fail(e,503,"storage hold request outside qualified bounds");
    yyjson_doc *d=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);if(!d)return fail(e,400,"storage hold JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(d),*key=NULL,*seconds=NULL,*k,*v;size_t nodes=0,i,count;int code=422;
    vr_storage_v2_hold_request candidate={0};
    if(!bounded_tree(root,0,&nodes)||yyjson_is_arr(root)){code=fail(e,503,"storage hold typed sequence/bounds not qualified");goto done;}
    if(!yyjson_is_obj(root))goto invalid;
    yyjson_obj_foreach(root,i,count,k,v){
        if(keyeq(k,"storage_key")){if(key)goto invalid;key=v;}
        else if(keyeq(k,"seconds")){if(seconds)goto invalid;seconds=v;}
        /* Rust HoldRequest does not deny unknown fields. */
    }
    if(!yyjson_is_str(key)||!u64(seconds,&candidate.seconds))goto invalid;
    size_t key_length=yyjson_get_len(key);
    if(key_length>sizeof(candidate.key)-1U||!vr_storage_key_valid(yyjson_get_str(key),key_length)){
        code=fail(e,400,"invalid storage key");goto done;}
    memcpy(candidate.key,yyjson_get_str(key),key_length);
    if(candidate.seconds>31536000U)candidate.seconds=31536000U;
    *out=candidate;code=200;goto done;
invalid:code=fail(e,422,"storage hold data invalid");
done:yyjson_doc_free(d);return code;
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);vr_db_result_free(r);return ok;
}
static bool truth(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_storage_v2_owner *a,vr_error *e){
    const char *p[]={a->system_id,a->marker};
    return truth(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b210.synthetic.storage' AND value_json=to_jsonb($2::text))"
       " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
       " AND backend_type='client backend' AND pid<>pg_backend_pid())",2,p,e);
}
static bool begin(vr_db_pool *db,const vr_storage_v2_owner *a,vr_db_transaction **tx,bool read_only,vr_error *e){
    return authority(a,db)&&vr_db_transaction_begin(db,tx,e)&&
       (!read_only||command(*tx,"SET TRANSACTION READ ONLY",0,NULL,e))&&command(*tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,e)&&
       command(*tx,"SET LOCAL lock_timeout='250ms'",0,NULL,e)&&identity(*tx,a,e);
}
static bool i64( vr_db_result *r,size_t col,int64_t *out){
    size_t n=0;const char *s=vr_db_result_value(r,0,col,&n);if(!s||!n||n>20U)return false;
    char *end=NULL;errno=0;intmax_t value=strtoimax(s,&end,10);
    if(errno||end!=s+n||value<0||value>INT64_MAX)return false;*out=(int64_t)value;return true;
}
int vr_storage_v2_stats_draft(vr_db_pool *db,const vr_storage_v2_owner *a,const atomic_bool *cancel,vr_storage_v2_outcome *out,char **response,vr_error *e){
    if(!out||*out!=VR_STORAGE_V2_HELD||!response||*response||!alive(cancel)||!authority(a,db)||a->attempt_active)return fail(e,503,"storage stats owner not qualified");
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;int code=503;char *prepared=NULL;int64_t objects,bytes,live,deleted;
    if(!begin(db,a,&tx,true,e)||!alive(cancel)||!vr_db_transaction_query(tx,"SELECT count(*) AS objects, COALESCE(sum(size_bytes),0)::bigint AS total_bytes,"
       " count(*) FILTER(WHERE state='live') AS live,count(*) FILTER(WHERE state='deleted') AS deleted FROM storage_objects",0,NULL,&r,e)||
       vr_db_result_rows(r)!=1U||!i64(r,0,&objects)||!i64(r,1,&bytes)||!i64(r,2,&live)||!i64(r,3,&deleted)||!alive(cancel)||!authority(a,db)||!identity(tx,a,e))goto done;
    char json[160];int n=snprintf(json,sizeof(json),"{\"objects\":%" PRId64 ",\"total_bytes\":%" PRId64 ",\"live\":%" PRId64 ",\"deleted\":%" PRId64 "}",objects,bytes,live,deleted);
    if(n<=0||(size_t)n>=sizeof(json)||!(prepared=strdup(json))){code=fail(e,500,"storage stats response unavailable");goto done;}
    code=200;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(code==200&&authority(a,db)&&alive(cancel)){*response=prepared;*out=VR_STORAGE_V2_STATS;}
    else{free(prepared);if(code==200)code=fail(e,503,"storage stats owner/cancel changed");}
    return code;
}
static const char expected_sql[]=
    "WITH projected AS (SELECT jsonb_build_object('storage_key',storage_key,'checksum_sha256',checksum_sha256,'size_bytes',size_bytes,"
    " 'state',state,'lease_until',lease_until,'created_at',created_at,'updated_at',now(),"
    " 'retain_until',GREATEST(retain_until,now()+($1::bigint*interval '1 second')),"
    " 'manual_hold_until',GREATEST(manual_hold_until,now()+($1::bigint*interval '1 second'))) AS value"
    " FROM storage_objects WHERE storage_key=$2 FOR UPDATE)"
    " SELECT CASE WHEN octet_length(value::text)<=4096 THEN value::text END FROM projected";
static bool readback(vr_db_transaction *tx,const vr_storage_v2_owner *owner,vr_error *e){
    if(!owner->attempted_row_present)return truth(tx,"SELECT NOT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$1)",1,
       (const char *const[]){owner->attempted_key},e);
    const char *p[]={owner->attempted_key,owner->expected_row};
    return truth(tx,"SELECT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$1 AND"
       " jsonb_build_object('storage_key',storage_key,'checksum_sha256',checksum_sha256,'size_bytes',size_bytes,'state',state,"
       " 'lease_until',lease_until,'created_at',created_at,'updated_at',updated_at,'retain_until',retain_until,'manual_hold_until',manual_hold_until)=$2::jsonb)",2,p,e);
}
int vr_storage_v2_hold_draft(vr_db_pool *db,const vr_storage_v2_owner *a,const char *raw,size_t n,const atomic_bool *cancel,
    vr_storage_v2_outcome *out,char **response,vr_error *e){
    if(!out||*out!=VR_STORAGE_V2_HELD||!response||*response||!alive(cancel)||!authority(a,db)||a->attempt_active)return fail(e,503,"storage hold owner not qualified");
    vr_storage_v2_owner *owner=registered;vr_storage_v2_hold_request request={0};
    int code=vr_storage_v2_hold_decode_draft(raw,n,&request,e);if(code!=200)return code;
    if(strcmp(a->hold_key,request.key)||a->authorized_hold_seconds!=request.seconds)return fail(e,409,"storage hold key/duration not owned");
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;unsigned long changed=0;char secs[24];snprintf(secs,sizeof(secs),"%" PRIu64,request.seconds);
    const char *params[]={secs,request.key};code=503;
    if(!begin(db,a,&tx,false,e)||!truth(tx,"SELECT EXISTS(SELECT 1 FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace"
       " WHERE n.nspname='public' AND c.relname='storage_objects' AND c.relkind IN ('r','p'))",0,NULL,e)||
       !command(tx,"LOCK TABLE public.storage_objects IN SHARE ROW EXCLUSIVE MODE NOWAIT",0,NULL,e)||!identity(tx,a,e)||
       !vr_db_transaction_query(tx,expected_sql,2,params,&r,e)||vr_db_result_rows(r)>1U||!alive(cancel)||!authority(a,db))goto done;
    bool present=vr_db_result_rows(r)==1U;size_t expected_len=0;const char *expected=present?vr_db_result_value(r,0,0,&expected_len):NULL;
    if(present&&(!expected||!expected_len||expected_len>ROW_MAX))goto done;
    /* Retain exact precomputed expected row, same fixed target and clamped
     * seconds before dispatch. Zero row is original success only if both
     * owned absence and acknowledged commit/readback actually prove it. */
    owner->attempted_row_present=present;owner->attempted_seconds=request.seconds;strcpy(owner->attempted_key,request.key);
    owner->expected_row[0]=0;if(present){memcpy(owner->expected_row,expected,expected_len);owner->expected_row[expected_len]=0;}
    owner->attempt_active=true;owner->commit_ack=false;owner->rollback_unconfirmed=false;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"UPDATE storage_objects SET retain_until=GREATEST(retain_until,now()+($1::bigint*interval '1 second')),"
       "manual_hold_until=GREATEST(manual_hold_until,now()+($1::bigint*interval '1 second')),updated_at=now() WHERE storage_key=$2",2,params,&r,e)||
       !vr_db_result_affected_rows(r,&changed)||changed!=(present?1U:0U)||!readback(tx,owner,e)||!alive(cancel)||!authority(a,db)||!identity(tx,a,e))goto done;
    vr_db_result_free(r);r=NULL;bool committed=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!committed)goto done;
    owner->commit_ack=true;*out=VR_STORAGE_V2_COMMITTED_READBACK_HELD;
    if(!begin(db,a,&tx,true,e)||!readback(tx,owner,e)||!alive(cancel)||!authority(a,db)||!identity(tx,a,e))goto done;
    char *prepared=strdup("{\"status\":\"held\"}");if(!prepared){code=500;goto done;}
    vr_db_transaction_rollback(tx);tx=NULL;
    if(!authority(a,db)||!alive(cancel)){free(prepared);goto done;}
    *response=prepared;*out=VR_STORAGE_V2_HOLD_COMMITTED;owner->attempt_active=false;code=200;
done:vr_db_result_free(r);
    if(owner->attempt_active&&!owner->commit_ack){owner->tainted=true;owner->rollback_unconfirmed=tx!=NULL;*out=VR_STORAGE_V2_WRITE_UNKNOWN;code=fail(e,503,"storage hold write/rollback outcome unconfirmed");}
    if(*out==VR_STORAGE_V2_COMMITTED_READBACK_HELD)owner->tainted=true;
    if(tx)vr_db_transaction_rollback(tx);return code;
}
