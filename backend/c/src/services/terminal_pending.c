#define _POSIX_C_SOURCE 200809L
#include "videoroll/terminal_pending.h"
#include "videoroll/storage.h"
#include "videoroll/crypto.h"
#include "videoroll/workdir_cleanup_lock.h"
#include "videoroll/agent_verification.h"
#include "videoroll/task_publish_reconcile.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char prefix[]="storage.pending_delete.";
static const char *const legacy_prefixes[]={"raw","final","sub","work","log","meta","dub"};
static const char hex[]="0123456789abcdef";

bool vr_terminal_pending_identity(const char *setting,size_t setting_len,
                                  const char *key,size_t key_len,
                                  const char *bucket,size_t bucket_len,
                                  const char *requested,size_t requested_len,
                                  int64_t now_seconds,uint32_t now_nanoseconds,char task[37]){
    if(!task)return false;
    task[0]='\0';
    if(!setting||setting_len!=sizeof(prefix)-1U+64U||memcmp(setting,prefix,sizeof(prefix)-1U)||
       !vr_storage_key_valid(key,key_len)||!bucket||
       (bucket_len!=0U&&(bucket_len!=10U||memcmp(bucket,"filesystem",10U)))||
       !requested||requested_len>65536U||now_nanoseconds>=1000000000U)return false;
    unsigned char input[1035],digest[32];
    memcpy(input,bucket,bucket_len);input[bucket_len]=0U;
    memcpy(input+bucket_len+1U,key,key_len);
    if(!vr_crypto_sha256(input,bucket_len+1U+key_len,digest))return false;
    char expected[64];
    for(size_t i=0;i<32U;i++){expected[2U*i]=hex[digest[i]>>4U];expected[2U*i+1U]=hex[digest[i]&15U];}
    if(memcmp(setting+sizeof(prefix)-1U,expected,sizeof(expected)))return false;
    const char *slash=memchr(key,'/',key_len);
    if(!slash)return false;
    size_t kind_len=(size_t)(slash-key);bool legacy=false;
    for(size_t i=0;i<sizeof(legacy_prefixes)/sizeof(*legacy_prefixes);i++)
        if(strlen(legacy_prefixes[i])==kind_len&&!memcmp(key,legacy_prefixes[i],kind_len))legacy=true;
    if(!legacy)return false;
    const char *next=memchr(slash+1,'/',key_len-kind_len-1U);
    if(!next)return false;
    unsigned char uuid[16];
    if(!vr_agent_uuid_parse(slash+1,(size_t)(next-slash-1),uuid))return false;
    int64_t seconds;uint32_t nano;
    if(!vr_workdir_cleanup_parse_instant(requested,requested_len,&seconds,&nano)||
       seconds>now_seconds||(seconds==now_seconds&&nano>now_nanoseconds))return false;
    size_t j=0U;
    for(size_t i=0U;i<16U;i++){
        if(i==4U||i==6U||i==8U||i==10U)task[j++]='-';
        task[j++]=hex[uuid[i]>>4U];task[j++]=hex[uuid[i]&15U];
    }
    task[j]='\0';return true;
}

/* Original retry_pending_deletes selects due records before validating.
 * Project only bounded identity fields; never transfer opaque settings. */
static const char pending_sql[]=
    "SELECT key,"
    "CASE WHEN jsonb_typeof(value_json->'storage_key')='string' AND octet_length(value_json->>'storage_key')<=1024 THEN value_json->>'storage_key' END,"
    "CASE WHEN jsonb_typeof(value_json)='object' AND (value_json->'bucket' IS NULL OR value_json->'bucket'='null'::jsonb) THEN '' "
    " WHEN jsonb_typeof(value_json->'bucket')='string' AND octet_length(value_json->>'bucket')<=10 THEN value_json->>'bucket' END,"
    "CASE WHEN jsonb_typeof(value_json->'requested_at')='string' AND octet_length(value_json->>'requested_at')<=65536 THEN value_json->>'requested_at' END"
    " FROM app_settings WHERE starts_with(key,'storage.pending_delete.') AND updated_at<=now()-interval '5 minutes'"
    " ORDER BY updated_at,key LIMIT $1::bigint";
static const char parent_sql[]=
    "SELECT status::text IN('published','failed') OR (status::text='canceled' AND stopped_status IS NULL)"
    " FROM tasks WHERE id=$1::uuid";
static const char busy_sql[]=
    "SELECT EXISTS(SELECT 1 FROM subtitle_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_executions WHERE task_id=$1::uuid AND runtime_engine='rust-v2' AND state IN ('running','uploading','canceled','paused') AND lease_until>now())"
    " OR EXISTS(SELECT 1 FROM dubbing_jobs WHERE task_id=$1::uuid AND status IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested','paused','preview_ready','needs_review'))"
    " OR EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid AND state IN ('submitted','submitting','running','cancel_requested'))"
    " OR EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid AND status IN ('pending','awaiting','running','processing','unknown'))"
    " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND (state::text IN ('draft','submitting','unknown')"
    " OR (state::text='submitted' AND response_json->>'runtime'='rust' AND response_json->>'receipt_verified'='false'"
    " AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL)))"
    " OR EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND state IN ('running','paused','unknown'))"
    " OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND state IN ('pending','running','awaiting','unknown'))"
    " OR EXISTS(SELECT 1 FROM playout_asset_links p JOIN assets a ON a.id=p.asset_id WHERE a.task_id=$1::uuid)"
    " OR EXISTS(SELECT 1 FROM render_executions e JOIN assets a ON e.uploaded_asset_id=a.id WHERE a.task_id=$1::uuid)";
static const char refs_sql[]=
    "SELECT EXISTS(SELECT 1 FROM assets WHERE storage_key=$1)"
    " OR EXISTS(SELECT 1 FROM subtitles WHERE storage_key=$1)"
    " OR EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$1)"
    " OR EXISTS(SELECT 1 FROM storage_object_refs WHERE storage_key=$1)";
static bool bool_result(vr_db_result *r,bool *value){
    const char *s=vr_db_result_value(r,0U,0U,NULL);
    if(!s||vr_db_result_rows(r)!=1U||(strcmp(s,"t")&&strcmp(s,"f")))return false;
    *value=s[0]=='t';return true;
}
static bool bool_query(vr_db_transaction *tx,const char *sql,const char *param,bool *value,vr_error *error){
    vr_db_result *r=NULL;
    bool okay=vr_db_transaction_query(tx,sql,1,(const char *const[]){param},&r,error)&&bool_result(r,value);
    vr_db_result_free(r);return okay;
}
bool vr_terminal_task_busy_snapshot(vr_db_transaction *tx,const char *task,bool *busy,vr_error *error){
    if(!tx||!task||!busy)return false;
    if(!vr_task_publication_cleanup_blocked(tx,task,busy,error))return false;
    return *busy||bool_query(tx,busy_sql,task,busy,error);
}
static bool active(const atomic_bool *cancelled,const struct timespec *until){
    struct timespec now;
    return (!cancelled||!atomic_load(cancelled))&&clock_gettime(CLOCK_MONOTONIC,&now)==0&&
        (now.tv_sec<until->tv_sec||(now.tv_sec==until->tv_sec&&now.tv_nsec<=until->tv_nsec));
}
bool vr_terminal_pending_inspect(vr_db_pool *database,int64_t limit,
                                 const atomic_bool *cancelled,
                                 vr_terminal_pending_report *report,vr_error *error){
    if(!report)return false;
    memset(report,0,sizeof(*report));
    if(!database)return false;
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP");
    if(!gate||(strcmp(gate,"1")&&strcmp(gate,"true")))return true;
    struct timespec until,now;
    vr_db_result *rows=NULL,*r=NULL;vr_db_transaction *tx=NULL;
    bool okay=false;
    char max[8];(void)snprintf(max,sizeof(max),"%d",(int)(limit<1?1:limit>200?200:limit));
    if(clock_gettime(CLOCK_MONOTONIC,&until)!=0)goto done;
    until.tv_sec+=15;
    if(!active(cancelled,&until)||!vr_db_transaction_begin(database,&tx,error)||
       !vr_db_transaction_query(tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY",0,NULL,&r,error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT set_config('statement_timeout','1s',true),set_config('lock_timeout','250ms',true)",0,NULL,&r,error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,pending_sql,1,(const char *const[]){max},&rows,error)||
       vr_db_result_rows(rows)>VR_TERMINAL_PENDING_LIMIT||clock_gettime(CLOCK_REALTIME,&now)!=0)goto done;
    for(size_t i=0;i<vr_db_result_rows(rows);i++){
        if(!active(cancelled,&until))goto done;
        size_t lengths[4]={0U};
        const char *v[4];
        for(size_t c=0;c<4;c++)v[c]=vr_db_result_value(rows,i,c,&lengths[c]);
        char task[37];
        vr_pending_class cls=VR_PENDING_INVALID_IDENTITY;
        if(vr_terminal_pending_identity(v[0],lengths[0],v[1],lengths[1],v[2],lengths[2],v[3],lengths[3],
                                       (int64_t)now.tv_sec,(uint32_t)now.tv_nsec,task)){
            bool flag=false;
            if(!vr_db_transaction_query(tx,parent_sql,1,(const char *const[]){task},&r,error))goto done;
            if(vr_db_result_rows(r)==0U)cls=VR_PENDING_TASK_MISSING;
            else {
                if(!bool_result(r,&flag))goto done;
                cls=flag?VR_PENDING_UNREFERENCED_SNAPSHOT:VR_PENDING_NOT_TERMINAL;
            }
            vr_db_result_free(r);r=NULL;
            if(cls==VR_PENDING_UNREFERENCED_SNAPSHOT){
                if(!vr_terminal_task_busy_snapshot(tx,task,&flag,error))goto done;
                if(flag)cls=VR_PENDING_BUSY;
                else {
                    if(!bool_query(tx,refs_sql,v[1],&flag,error))goto done;
                    if(flag)cls=VR_PENDING_REFERENCED;
                }
            }
        }
        report->rows[report->count++]=cls;
    }
    okay=active(cancelled,&until);
done:
    vr_db_result_free(r);vr_db_result_free(rows);
    if(tx)vr_db_transaction_rollback(tx);
    if(!okay){
        memset(report,0,sizeof(*report));
        if(error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_UNAVAILABLE,"terminal pending snapshot unavailable");
    }
    return okay;
}


bool vr_terminal_pending_record(vr_db_transaction *tx,const char *key,vr_error *e){
    if(!tx||!key||!e)return false;
    size_t n=strlen(key);
    if(!vr_storage_key_valid(key,n)){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid terminal pending storage key");
        return false;
    }
    /* Same digest input as the original Rust pending() function. */
    unsigned char bytes[1035],digest[32];
    memcpy(bytes,"filesystem",10U);
    bytes[10]=0;
    memcpy(bytes+11,key,n);
    if(!vr_crypto_sha256(bytes,n+11U,digest)){
        vr_error_set(e,VR_ERROR_INTERNAL,"terminal pending digest failed");return false;
    }
    char setting[88]="storage.pending_delete.";
    size_t at=strlen(setting);
    for(size_t i=0;i<sizeof(digest);i++){
        setting[at++]=hex[digest[i]>>4U];setting[at++]=hex[digest[i]&15U];
    }
    setting[at]=0;
    struct timespec now;struct tm utc;
    if(clock_gettime(CLOCK_REALTIME,&now)||!gmtime_r(&now.tv_sec,&utc)){
        vr_error_set(e,VR_ERROR_INTERNAL,"terminal pending clock failed");return false;
    }
    char date[32],timestamp[48];
    int written=0;
    if(strftime(date,sizeof(date),"%Y-%m-%dT%H:%M:%S",&utc)!=19U||
       (written=snprintf(timestamp,sizeof(timestamp),"%s.%09ld+00:00",date,now.tv_nsec))<0||
       (size_t)written>=sizeof(timestamp)){
        vr_error_set(e,VR_ERROR_INTERNAL,"terminal pending clock failed");return false;
    }
    const char *params[]={setting,key,timestamp};
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,
        "INSERT INTO app_settings(key,value_json) VALUES($1,jsonb_build_object("
        "'storage_key',$2::text,'bucket','filesystem','reason','terminal_task_resource_cleanup','requested_at',$3::text)) "
        "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,updated_at=now()",
        3,params,&r,e);
    unsigned long changed=0;
    if(ok)ok=vr_db_result_affected_rows(r,&changed)&&changed==1U;
    vr_db_result_free(r);
    return ok;
}
