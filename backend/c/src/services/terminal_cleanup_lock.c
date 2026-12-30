#define _POSIX_C_SOURCE 200809L
#include "videoroll/terminal_cleanup_lock.h"
#include "videoroll/workdir_cleanup_lock.h"
#include "videoroll/crypto.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char key[]="orchestrator.storage_resource_cleanup";
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const params[],
                  vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;
    return vr_db_transaction_query(tx,sql,n,params,r,e);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return vr_db_transaction_begin(db,tx,e)&&query(*tx,
        "SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','1s',true)",
        0,NULL,r,e);
}
static int64_t ttl_seconds(void){
    const char *s=getenv("STORAGE_RESOURCE_CLEANUP_LOCK_TTL_SECONDS");
    int64_t ttl=3600;
    if(s&&*s){
        size_t pos=(*s=='+'||*s=='-')?1U:0U;
        bool valid=s[pos]!=0;
        for(size_t i=pos;valid&&s[i];i++)if(s[i]<'0'||s[i]>'9')valid=false;
        if(valid){
            char *end=NULL;errno=0;
            intmax_t value=strtoimax(s,&end,10);
            if(!errno&&end&&!*end&&value>=INT64_MIN&&value<=INT64_MAX)ttl=(int64_t)value;
        }
    }
    return ttl<60?60:ttl>7200?7200:ttl;
}
static bool owner_id(char out[96]){
    static const char digits[]="0123456789abcdef";
    unsigned char bytes[16];char uuid[37];size_t pos=0;
    if(!vr_crypto_random_bytes(bytes,sizeof(bytes)))return false;
    bytes[6]=(unsigned char)((bytes[6]&15U)|64U);
    bytes[8]=(unsigned char)((bytes[8]&63U)|128U);
    for(size_t i=0;i<sizeof(bytes);i++){
        if(i==4||i==6||i==8||i==10)uuid[pos++]='-';
        uuid[pos++]=digits[bytes[i]>>4U];uuid[pos++]=digits[bytes[i]&15U];
    }
    uuid[pos]=0;
    int n=snprintf(out,96,"rust:%ld:%s",(long)getpid(),uuid);
    return n>0&&n<96;
}
static bool expiration(const struct timespec *now,int64_t ttl,char out[48]){
    if((int64_t)now->tv_sec>INT64_MAX-ttl)return false;
    time_t future=(time_t)((int64_t)now->tv_sec+ttl);struct tm tm;
    if(!gmtime_r(&future,&tm))return false;
    char date[32];
    if(strftime(date,sizeof(date),"%Y-%m-%dT%H:%M:%S",&tm)!=19U)return false;
    int n=snprintf(out,48,"%s.%09ld+00:00",date,now->tv_nsec);
    return n>0&&n<48;
}
static int acquire(vr_db_pool *db,vr_terminal_cleanup_lease *lease,bool refs_only,
                                const char **detail,vr_error *e){
    if(!db||!lease||!detail||!e)return 500;
    if(lease->held||lease->uncertain||lease->owner[0]){
        *detail="conflict: terminal cleanup lease already held";
        return 409;
    }
    memset(lease,0,sizeof(*lease));
    *detail="internal server error";
    const char *gate=getenv(refs_only ? "VIDEOROLL_V2_C_TERMINAL_RELEASE" : "VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP");
    if(!gate||(strcmp(gate,"true")&&(refs_only||strcmp(gate,"1")))){
        *detail="conflict: terminal storage cleanup disabled; enable explicitly";
        return 409;
    }
    lease->ttl_seconds=ttl_seconds();
    if(!owner_id(lease->owner))goto error;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    int status=500;struct timespec now;char until[48];
    if(!begin(db,&tx,&r,e)||
       !query(tx,"INSERT INTO app_settings(key,value_json) VALUES($1,'{}'::jsonb) ON CONFLICT(key) DO NOTHING",
              1,(const char *const[]){key},&r,e)||
       !query(tx,"SELECT jsonb_typeof(value_json)='object',"
          "COALESCE(jsonb_typeof(value_json->'lock_owner')='string' AND value_json->>'lock_owner'<>'',false),"
          "COALESCE(jsonb_typeof(value_json->'lock_until')='string' AND octet_length(value_json->>'lock_until')>65536,false),"
          "CASE WHEN jsonb_typeof(value_json->'lock_until')='string' AND octet_length(value_json->>'lock_until')<=65536 "
          "THEN value_json->>'lock_until' END FROM app_settings WHERE key=$1 FOR UPDATE",
          1,(const char *const[]){key},&r,e)||vr_db_result_rows(r)!=1)goto done;
    const char *object=vr_db_result_value(r,0,0,NULL),*owner=vr_db_result_value(r,0,1,NULL);
    const char *oversize=vr_db_result_value(r,0,2,NULL);
    size_t n=0;const char *until_old=vr_db_result_value(r,0,3,&n);
    if(!object||strcmp(object,"t")||!owner||!oversize||clock_gettime(CLOCK_REALTIME,&now))goto done;
    if(!strcmp(owner,"t")&&(!strcmp(oversize,"t")||
        (until_old&&vr_workdir_cleanup_lock_active(until_old,n,(int64_t)now.tv_sec,(uint32_t)now.tv_nsec)))){
        *detail="conflict: storage resource cleanup already running";
        status=409;goto done;
    }
    if(!expiration(&now,lease->ttl_seconds,until)||
       !query(tx,"UPDATE app_settings SET value_json=jsonb_set(jsonb_set(COALESCE(value_json,'{}'::jsonb),"
          "'{lock_owner}',to_jsonb($2::text)),'{lock_until}',to_jsonb($3::text)),updated_at=now() "
          "WHERE key=$1 RETURNING value_json->>'lock_owner'",
          3,(const char *const[]){key,lease->owner,until},&r,e))goto done;
    const char *stored=vr_db_result_value(r,0,0,NULL);
    if(!stored||strcmp(stored,lease->owner))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_commit(tx,e)){
        tx=NULL;lease->uncertain=true;goto done;
    }
    tx=NULL;lease->held=true;status=200;*detail=NULL;
done:
    vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    if(status!=200&&!lease->uncertain)memset(lease,0,sizeof(*lease));
    return status;
error:
    memset(lease,0,sizeof(*lease));
    vr_error_set(e,VR_ERROR_INTERNAL,"terminal cleanup lease owner unavailable");
    return 500;
}
int vr_terminal_cleanup_acquire(vr_db_pool *db,vr_terminal_cleanup_lease *lease,
                                const char **detail,vr_error *e){
    return acquire(db,lease,false,detail,e);
}
int vr_terminal_release_acquire(vr_db_pool *db,vr_terminal_cleanup_lease *lease,
                                const char **detail,vr_error *e){
    return acquire(db,lease,true,detail,e);
}
bool vr_terminal_cleanup_renew(vr_db_pool *db,vr_terminal_cleanup_lease *lease,vr_error *e){
    if(!db||!lease||!e)return false;
    if(!lease->held||!lease->owner[0]||lease->ttl_seconds<60||lease->ttl_seconds>7200){
        lease->held=false;
        vr_error_set(e,VR_ERROR_CONFLICT,"terminal cleanup lease lost");
        return false;
    }
    lease->held=false;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    struct timespec now;char until[48];bool ok=false;
    if(!begin(db,&tx,&r,e)||
       !query(tx,"SELECT value_json->>'lock_until' FROM app_settings "
          "WHERE key=$1 AND value_json->>'lock_owner'=$2 FOR UPDATE",
          2,(const char *const[]){key,lease->owner},&r,e)||
       vr_db_result_rows(r)!=1U||clock_gettime(CLOCK_REALTIME,&now))goto done;
    size_t n=0;const char *old=vr_db_result_value(r,0,0,&n);
    if(!old||n>65536U||!vr_workdir_cleanup_lock_active(old,n,(int64_t)now.tv_sec,(uint32_t)now.tv_nsec)||
       !expiration(&now,lease->ttl_seconds,until)){
        vr_error_set(e,VR_ERROR_CONFLICT,"terminal cleanup lease lost");
        goto done;
    }
    if(!query(tx,"UPDATE app_settings SET value_json=jsonb_set(value_json,'{lock_until}',to_jsonb($3::text)),"
       "updated_at=now() WHERE key=$1 AND value_json->>'lock_owner'=$2 RETURNING value_json->>'lock_owner'",
       3,(const char *const[]){key,lease->owner,until},&r,e)||vr_db_result_rows(r)!=1U)goto done;
    vr_db_result_free(r);r=NULL;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    lease->held=ok;
    if(!ok)lease->uncertain=true;
done:
    vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    return ok;
}
bool vr_terminal_cleanup_release(vr_db_pool *db,vr_terminal_cleanup_lease *lease,vr_error *e){
    if(!db||!lease||!e)return false;
    if(!lease->owner[0])return true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!begin(db,&tx,&r,e)||
       !query(tx,"UPDATE app_settings SET value_json=value_json-'lock_owner'-'lock_until',updated_at=now() "
          "WHERE key=$1 AND value_json->>'lock_owner'=$2",
          2,(const char *const[]){key,lease->owner},&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(ok)memset(lease,0,sizeof(*lease));
done:
    vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    return ok;
}
