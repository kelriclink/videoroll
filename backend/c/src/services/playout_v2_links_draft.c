#define _GNU_SOURCE
#include "videoroll/playout_v2_links_draft.h"
#include "videoroll/agent_verification.h"
#include "videoroll/storage.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#define FRAME_MAX (4U*1024U*1024U)
#define ROW_MAX 16384U
struct vr_playout_links_owner {
    vr_db_pool *db;pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],marker[128],detach_id[37];
    bool authenticated,private_db,private_namespaces,exclusive_db,tainted,attempt_active,commit_ack,rollback_unconfirmed;
    char attempted_id[37],source_key[1025],expected_row[ROW_MAX+1U];
    uintmax_t expected_ref_count;
};
static vr_playout_links_owner *registered=NULL;
static bool authority(const vr_playout_links_owner *a,vr_db_pool *db){
#if defined(VR_ENABLE_QUALIFIED_PLAYOUT_V2_LINKS) && VR_ENABLE_QUALIFIED_PLAYOUT_V2_LINKS == 1
    struct stat m,n;
    return a&&a==registered&&!a->tainted&&a->db==db&&a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&
       a->authenticated&&a->private_db&&a->private_namespaces&&a->exclusive_db&&
       memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&memchr(a->marker,0,sizeof(a->marker))&&a->marker[0]&&
       memchr(a->detach_id,0,sizeof(a->detach_id))&&!stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&
       m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
#else
    (void)a;(void)db;(void)registered;return false;
#endif
}
static int fail(vr_error *e,int status,const char *why){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:status==409?VR_ERROR_CONFLICT:
        status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",why);return status;
}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char *s,char out[37]){
    if(!s||strnlen(s,64U)==64U)return false;
    unsigned char id[16];static const char hex[]="0123456789abcdef";
    if(!vr_agent_uuid_parse(s,strlen(s),id))return false;
    size_t at=0;for(size_t i=0;i<16U;++i){
        if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';
        out[at++]=hex[id[i]>>4U];out[at++]=hex[id[i]&15U];
    }out[at]=0;return true;
}
static bool i32text(const char *s,char out[16]){
    if(!s||!s[0]||strnlen(s,64U)==64U)return false;
    const char *p=s;if(*p=='+'||*p=='-')p++;if(!*p)return false;
    for(;*p;p++)if(*p<'0'||*p>'9')return false;
    char *end=NULL;errno=0;intmax_t n=strtoimax(s,&end,10);
    if(errno||*end||n<INT32_MIN||n>INT32_MAX)return false;
    int bytes=snprintf(out,16,"%" PRId32,(int32_t)n);return bytes>0&&bytes<16;
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);vr_db_result_free(r);return ok;
}
static bool truth(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_playout_links_owner *a,vr_error *e){
    const char *p[]={a->system_id,a->marker};
    return truth(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b214.synthetic.playout' AND value_json=to_jsonb($2::text))"
       " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
       " AND backend_type='client backend' AND pid<>pg_backend_pid())",2,p,e);
}
static bool begin(vr_db_pool *db,const vr_playout_links_owner *a,vr_db_transaction **tx,bool read_only,vr_error *e){
    return authority(a,db)&&vr_db_transaction_begin(db,tx,e)&&(!read_only||command(*tx,"SET TRANSACTION READ ONLY",0,NULL,e))&&
       command(*tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,e)&&command(*tx,"SET LOCAL lock_timeout='250ms'",0,NULL,e)&&identity(*tx,a,e);
}
#define TS(field) "(to_char((" field ") AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||"  "CASE WHEN extract(microseconds FROM (" field "))::bigint%1000000=0 THEN ''"  " WHEN extract(microseconds FROM (" field "))::bigint%1000=0 THEN '.'||to_char((" field ") AT TIME ZONE 'UTC','MS')"  " ELSE '.'||to_char((" field ") AT TIME ZONE 'UTC','US') END||'Z')"
#define VALID "id IS NOT NULL AND task_id IS NOT NULL AND source_asset_id IS NOT NULL AND channel_id IS NOT NULL AND status IS NOT NULL"  " AND relative_media_path IS NOT NULL AND playout_path IS NOT NULL AND source_checksum IS NOT NULL AND created_at IS NOT NULL AND updated_at IS NOT NULL"  " AND isfinite(created_at) AND isfinite(updated_at) AND extract(year FROM created_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999"  " AND extract(year FROM updated_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999"
#define PROJECTION "CASE WHEN " VALID " THEN jsonb_build_object('id',id,'task_id',task_id,'asset_id',asset_id,'source_asset_id',source_asset_id,"  "'channel_id',channel_id,'status',status,'relative_media_path',relative_media_path,'playout_path',playout_path,'transfer_mode',transfer_mode,"  "'source_checksum',source_checksum,'reason',reason,'created_at'," TS("created_at") ",'updated_at'," TS("updated_at") ") END"
static const char list_sql[]=
    "WITH links AS MATERIALIZED (SELECT * FROM vr2_playout_links WHERE ($1::uuid IS NULL OR task_id=$1) AND ($2::int IS NULL OR channel_id=$2) ORDER BY updated_at DESC LIMIT 200),"
    " projected AS MATERIALIZED (SELECT updated_at," PROJECTION " AS value FROM links)"
    " SELECT CASE WHEN COALESCE(bool_and(value IS NOT NULL AND octet_length(value::text)<=16384),true)"
    " AND COALESCE(sum(octet_length(value::text)),0)<=4194000 THEN COALESCE(jsonb_agg(value ORDER BY updated_at DESC),'[]'::jsonb)::text END FROM projected";
static const char detail_sql[]="WITH projected AS (SELECT " PROJECTION " AS value FROM vr2_playout_links WHERE id=$1::uuid)"
    " SELECT CASE WHEN octet_length(value::text)<=16384 THEN value::text END FROM projected";
static bool row_copy(vr_db_result *r,size_t row,size_t col,char **out,size_t max){
    if(!out||*out)return false;
    size_t n=0;const char *v=vr_db_result_value(r,row,col,&n);
    if(!v||n>max||memchr(v,0,n))return false;
    char *copy=malloc(n+1U);if(!copy)return false;memcpy(copy,v,n);copy[n]=0;*out=copy;return true;
}
static int read_request(vr_db_pool *db,const vr_playout_links_owner *a,const char *sql,int n,const char *const *params,bool detail,
    const atomic_bool *cancel,vr_playout_link_outcome *out,char **response,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *prepared=NULL;int code=503;
    if(!begin(db,a,&tx,true,e)||!alive(cancel)||!vr_db_transaction_query(tx,sql,n,params,&r,e)||vr_db_result_rows(r)>1U)goto done;
    if(detail&&!vr_db_result_rows(r)){code=fail(e,404,"ffplayout asset link not found");goto done;}
    if(vr_db_result_rows(r)!=1U||!row_copy(r,0,0,&prepared,detail?ROW_MAX:FRAME_MAX)||!identity(tx,a,e))goto done;code=200;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(code==200&&authority(a,db)&&alive(cancel)){*response=prepared;*out=VR_PLAYOUT_LINK_READ;}
    else{free(prepared);if(code==200)code=fail(e,503,"playout owner/cancel changed");}return code;
}
static bool admit(vr_db_pool *db,const vr_playout_links_owner *a,const atomic_bool *cancel,const vr_playout_link_outcome *out,char **response){
    return out&&*out==VR_PLAYOUT_LINK_HELD&&response&&!*response&&alive(cancel)&&authority(a,db)&&!a->attempt_active;
}
int vr_playout_v2_list_draft(vr_db_pool *db,const vr_playout_links_owner *a,const char *task,const char *channel,
    const atomic_bool *cancel,vr_playout_link_outcome *out,char **response,vr_error *e){
    if(!admit(db,a,cancel,out,response))return fail(e,503,"playout list owner not qualified");
    char t[37],ch[16];if((task&&!uuid(task,t))||(channel&&!i32text(channel,ch)))return fail(e,400,"playout link query invalid");
    return read_request(db,a,list_sql,2,(const char *const[]){task?t:NULL,channel?ch:NULL},false,cancel,out,response,e);
}
int vr_playout_v2_get_draft(vr_db_pool *db,const vr_playout_links_owner *a,const char *id,
    const atomic_bool *cancel,vr_playout_link_outcome *out,char **response,vr_error *e){
    if(!admit(db,a,cancel,out,response))return fail(e,503,"playout detail owner not qualified");
    char link[37];if(!uuid(id,link))return fail(e,400,"playout link identifier invalid");
    return read_request(db,a,detail_sql,1,(const char *const[]){link},true,cancel,out,response,e);
}
static bool exact_detached(vr_db_transaction *tx,const vr_playout_links_owner *o,vr_error *e){
    const char *p[]={o->attempted_id,o->expected_row,o->source_key};
    return truth(tx,"WITH projected AS (SELECT " PROJECTION " AS value FROM vr2_playout_links WHERE id=$1::uuid)"
       " SELECT EXISTS(SELECT 1 FROM projected WHERE value=$2::jsonb)"
       " AND NOT EXISTS(SELECT 1 FROM storage_object_refs WHERE storage_key=$3 AND owner_type='playout' AND owner_id=$1::uuid)",3,p,e);
}
int vr_playout_v2_detach_draft(vr_db_pool *db,const vr_playout_links_owner *a,const char *id,
    const atomic_bool *cancel,vr_playout_link_outcome *out,char **response,vr_error *e){
    if(!admit(db,a,cancel,out,response))return fail(e,503,"playout detach owner not qualified");
    char link[37];if(!uuid(id,link))return fail(e,400,"playout link identifier invalid");
    if(strcmp(link,a->detach_id))return fail(e,409,"playout link owner not qualified");
    vr_playout_links_owner *owner=registered;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *before=NULL,*prepared=NULL,*key=NULL;int code=503;
    unsigned long changed=0;const char *param=link;char asset[37];
    if(!begin(db,a,&tx,false,e)||!truth(tx,"SELECT count(*)=3 FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname='public'"
       " AND c.relkind IN ('r','p') AND c.relname IN ('assets','playout_asset_links','storage_object_refs')",0,NULL,e)||
       !command(tx,"LOCK TABLE public.assets,public.playout_asset_links,public.storage_object_refs IN SHARE ROW EXCLUSIVE MODE NOWAIT",0,NULL,e)||
       !identity(tx,a,e)||!vr_db_transaction_query(tx,"SELECT status,asset_id::text FROM vr2_playout_links WHERE id=$1::uuid FOR UPDATE",1,&param,&r,e))goto done;
    if(!vr_db_result_rows(r)){code=fail(e,404,"ffplayout asset link missing");goto done;}
    if(vr_db_result_rows(r)!=1U)goto done;
    const char *status=vr_db_result_value(r,0,0,NULL),*source=vr_db_result_value(r,0,1,NULL);
    bool detached=status&&!strcmp(status,"detached");
    if(!detached&&(!source||!uuid(source,asset))){code=fail(e,409,"playout link is missing a live source asset");goto done;}
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,detail_sql,1,&param,&r,e)||vr_db_result_rows(r)!=1U||!row_copy(r,0,0,&before,ROW_MAX))goto done;
    vr_db_result_free(r);r=NULL;
    if(detached){
        vr_db_transaction_rollback(tx);tx=NULL;
        if(!alive(cancel)||!authority(a,db))goto done;
        *response=before;before=NULL;*out=VR_PLAYOUT_LINK_DETACHED;code=200;goto done;
    }
    if(!vr_db_transaction_query(tx,"SELECT CASE WHEN id IS NOT NULL AND task_id IS NOT NULL AND kind::text IS NOT NULL AND storage_key IS NOT NULL"
       " AND created_at IS NOT NULL AND isfinite(created_at) AND extract(year FROM created_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999"
       " AND pg_typeof(id)='uuid'::regtype AND pg_typeof(task_id)='uuid'::regtype AND pg_typeof(storage_key)='text'::regtype"
       " AND pg_typeof(sha256) IN ('text'::regtype,'character varying'::regtype) AND pg_typeof(size_bytes)='bigint'::regtype AND pg_typeof(duration_ms)='bigint'::regtype"
       " AND pg_typeof(created_at)='timestamp with time zone'::regtype"
       " AND octet_length(storage_key)<=1024 THEN storage_key END FROM assets WHERE id=$1::uuid FOR SHARE",
       1,(const char *const[]){asset},&r,e))goto done;
    if(!vr_db_result_rows(r)){code=fail(e,404,"asset not found");goto done;}
    if(vr_db_result_rows(r)!=1U||!row_copy(r,0,0,&key,1024U)||!vr_storage_key_valid(key,strlen(key)))goto done;
    vr_db_result_free(r);r=NULL;
    /* Original projection COALESCE(source_asset_id,asset_id) must remain
     * a valid source id after detach; corrupt native records retained. */
    if(!truth(tx,"SELECT EXISTS(SELECT 1 FROM playout_asset_links WHERE id=$1::uuid AND runtime_engine='rust-v2' AND source_asset_id IS NOT NULL AND asset_id=$2::uuid)",
       2,(const char *const[]){link,asset},e)||!identity(tx,a,e)||!alive(cancel)||!authority(a,db))goto done;
    if(!vr_db_transaction_query(tx,"SELECT ( $1::jsonb || jsonb_build_object('status','detached'::text,'asset_id',NULL::uuid,'updated_at'," TS("now()") "))::text",
       1,(const char *const[]){before},&r,e)||vr_db_result_rows(r)!=1U||!row_copy(r,0,0,&prepared,ROW_MAX))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT count(*)::text FROM storage_object_refs WHERE storage_key=$1 AND owner_type='playout' AND owner_id=$2::uuid",
       2,(const char *const[]){key,link},&r,e)||vr_db_result_rows(r)!=1U)goto done;
    const char *count=vr_db_result_value(r,0,0,NULL);char *end=NULL;errno=0;
    if(!count||!*count||*count<'0'||*count>'9')goto done;
    uintmax_t refs=strtoumax(count,&end,10);
    if(errno||*end||refs>100000U||!identity(tx,a,e)||!alive(cancel)||!authority(a,db))goto done;
    strcpy(owner->attempted_id,link);strcpy(owner->source_key,key);strcpy(owner->expected_row,prepared);
    owner->expected_ref_count=refs;owner->attempt_active=true;owner->commit_ack=false;owner->rollback_unconfirmed=false;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"UPDATE vr2_playout_links SET status='detached',asset_id=NULL,updated_at=now() WHERE id=$1::uuid",1,&param,&r,e)||
       !vr_db_result_affected_rows(r,&changed)||changed!=1U)goto done;
    vr_db_result_free(r);r=NULL;
    if(!alive(cancel)||!authority(a,db)||!identity(tx,a,e)||!vr_db_transaction_query(tx,"DELETE FROM storage_object_refs WHERE storage_key=$1 AND owner_type='playout' AND owner_id=$2::uuid",
       2,(const char *const[]){key,link},&r,e)||!vr_db_result_affected_rows(r,&changed)||changed!=refs||!exact_detached(tx,owner,e)||!identity(tx,a,e)||!alive(cancel)||!authority(a,db))goto done;
    vr_db_result_free(r);r=NULL;
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;if(!committed)goto done;
    owner->commit_ack=true;*out=VR_PLAYOUT_LINK_COMMITTED_READBACK_HELD;
    if(!begin(db,a,&tx,true,e)||!exact_detached(tx,owner,e)||!identity(tx,a,e)||!alive(cancel)||!authority(a,db))goto done;
    vr_db_transaction_rollback(tx);tx=NULL;if(!alive(cancel)||!authority(a,db))goto done;
    *response=prepared;prepared=NULL;*out=VR_PLAYOUT_LINK_DETACHED;owner->attempt_active=false;code=200;
done:vr_db_result_free(r);free(before);free(prepared);free(key);
    if(owner->attempt_active&&!owner->commit_ack){owner->tainted=true;owner->rollback_unconfirmed=tx!=NULL;*out=VR_PLAYOUT_LINK_WRITE_UNKNOWN;code=fail(e,503,"playout detach write/rollback outcome unconfirmed");}
    if(*out==VR_PLAYOUT_LINK_COMMITTED_READBACK_HELD)owner->tainted=true;
    if(tx)vr_db_transaction_rollback(tx);return code;
}
