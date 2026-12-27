#define _GNU_SOURCE
#include "videoroll/workdir_cleanup_lock.h"
#include "videoroll/maintenance_cleanup_fixture.h"
#include "videoroll/crypto.h"
#include <time.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <inttypes.h>

static const char lock_key[]="orchestrator.workdir_maintenance";
#define MAX_UNTIL_BYTES 65536U
static bool fail(vr_error *e,vr_error_code code,const char *message){vr_error_set(e,code,"%s",message);return false;}
static bool digits(const char *s,size_t n,int *value){
    int v=0;
    for(size_t i=0;i<n;i++){if(s[i]<'0'||s[i]>'9')return false;v=v*10+(s[i]-'0');}
    *value=v;return true;
}
bool vr_workdir_cleanup_parse_instant(const char *s,size_t n,int64_t *seconds,uint32_t *nano){
    /* Match chrono 0.4 parse_rfc3339: exact calendar, T/t/space, Z/z or
     * ±HH:MM (U+2212 minus accepted), arbitrary fractional digits truncated
     * to nanoseconds and leap-second ordering within the prior second. */
    if(!s||!seconds||!nano||n<20U||s[4]!='-'||s[7]!='-'||(s[10]!='T'&&s[10]!='t'&&s[10]!=' ')||
       s[13]!=':'||s[16]!=':')return false;
    int year,month,day,hour,minute,second;
    if(!digits(s,4,&year)||!digits(s+5,2,&month)||!digits(s+8,2,&day)||
       !digits(s+11,2,&hour)||!digits(s+14,2,&minute)||!digits(s+17,2,&second)||
       month<1||month>12||day<1||day>31||hour>23||minute>59||second>60)return false;
    size_t pos=19U,count=0;uint32_t fraction=0;
    if(pos<n&&s[pos]=='.'){
        pos++;
        while(pos<n&&s[pos]>='0'&&s[pos]<='9'){
            if(count<9U)fraction=fraction*10U+(uint32_t)(s[pos]-'0');
            count++;pos++;
        }
        if(!count)return false;
        while(count<9U){fraction*=10U;count++;}
    }
    int offset=0,hh=0,mm=0;
    if(pos<n&&(s[pos]=='Z'||s[pos]=='z'))pos++;
    else{
        int sign=0;
        if(pos<n&&(s[pos]=='+'||s[pos]=='-')){sign=s[pos]=='+'?1:-1;pos++;}
        else if(n-pos>=3U&&!memcmp(s+pos,"\xe2\x88\x92",3U)){sign=-1;pos+=3U;}
        if(!sign||n-pos!=5U||s[pos+2]!=':'||!digits(s+pos,2,&hh)||!digits(s+pos+3,2,&mm)||hh>23||mm>59)return false;
        offset=sign*(hh*3600+mm*60);pos+=5U;
    }
    if(pos!=n)return false;
    struct tm input={0},checked;
    input.tm_year=year-1900;input.tm_mon=month-1;input.tm_mday=day;input.tm_hour=hour;input.tm_min=minute;
    input.tm_sec=second==60?59:second;input.tm_isdst=0;
    time_t raw=timegm(&input);
    if(!gmtime_r(&raw,&checked)||checked.tm_year!=year-1900||checked.tm_mon!=month-1||checked.tm_mday!=day||
       checked.tm_hour!=hour||checked.tm_min!=minute||checked.tm_sec!=(second==60?59:second))return false;
    *seconds=(int64_t)raw-(int64_t)offset;
    *nano=fraction+(second==60?UINT32_C(1000000000):0U);
    return true;
}
bool vr_workdir_cleanup_lock_active(const char *until,size_t length,int64_t now_seconds,uint32_t now_nanoseconds){
    int64_t epoch;uint32_t nano;
    return vr_workdir_cleanup_parse_instant(until,length,&epoch,&nano)&&
        (epoch>now_seconds||(epoch==now_seconds&&nano>now_nanoseconds));
}
static int64_t ttl_seconds(void){
    const char *s=getenv("WORKDIR_MAINTENANCE_LOCK_TTL_SECONDS");
    int64_t ttl=900;
    if(s&&*s){
        size_t pos=(*s=='+'||*s=='-')?1U:0U;
        bool valid=s[pos]!=0;
        for(size_t i=pos;valid&&s[i];i++)if(s[i]<'0'||s[i]>'9')valid=false;
        if(valid){char *end=NULL;errno=0;intmax_t v=strtoimax(s,&end,10);if(!errno&&end&&!*end&&v>=INT64_MIN&&v<=INT64_MAX)ttl=(int64_t)v;}
    }
    return ttl<30?30:ttl>3600?3600:ttl;
}
static bool new_owner(char out[96]){
    static const char hex[]="0123456789abcdef";unsigned char bytes[16];char id[37];size_t at=0;
    if(!vr_crypto_random_bytes(bytes,sizeof(bytes)))return false;
    bytes[6]=(unsigned char)((bytes[6]&15U)|64U);bytes[8]=(unsigned char)((bytes[8]&63U)|128U);
    for(size_t i=0;i<16U;i++){
        if(i==4||i==6||i==8||i==10)id[at++]='-';
        id[at++]=hex[bytes[i]>>4U];id[at++]=hex[bytes[i]&15U];
    }
    id[at]=0;int count=snprintf(out,96,"rust:%ld:%s",(long)getpid(),id);
    return count>0&&count<96;
}
static bool clock_now(struct timespec *now,vr_error *e){
    if(clock_gettime(CLOCK_REALTIME,now)!=0||now->tv_nsec<0||now->tv_nsec>=1000000000)
        return fail(e,VR_ERROR_INTERNAL,"workdir lease clock unavailable");
    return true;
}
static bool expiration(const struct timespec *now,int64_t ttl,char out[48],vr_error *e){
    if((int64_t)now->tv_sec>INT64_MAX-ttl)return fail(e,VR_ERROR_INTERNAL,"workdir lease time overflow");
    time_t future=(time_t)((int64_t)now->tv_sec+ttl);struct tm tm;
    if(!gmtime_r(&future,&tm))return fail(e,VR_ERROR_INTERNAL,"workdir lease clock unavailable");
    char date[32];size_t n=strftime(date,sizeof(date),"%Y-%m-%dT%H:%M:%S",&tm);
    if(n!=19U)return fail(e,VR_ERROR_INTERNAL,"workdir lease date unavailable");
    int count=snprintf(out,48,"%s.%09ld+00:00",date,now->tv_nsec);
    return count>0&&count<48;
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const params[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,params,r,e);
}
static bool bool_col(vr_db_result *r,size_t col){
    size_t n;const char *s=vr_db_result_value(r,0,col,&n);return s&&n==1U&&s[0]=='t';
}
static bool select_row(vr_db_transaction *tx,const char *owner,vr_db_result **r,vr_error *e){
    /* Only project owner presence/equality and expiry; no arbitrary
     * settings content. Oversized expiry is never treated as expired. */
    return query(tx,
        "SELECT jsonb_typeof(value_json)='object',"
        "COALESCE(jsonb_typeof(value_json->'lock_owner')='string' AND value_json->>'lock_owner'<>'',false),"
        "COALESCE(jsonb_typeof(value_json->'lock_owner')='string' AND value_json->>'lock_owner'=$2,false),"
        "COALESCE(jsonb_typeof(value_json->'lock_until')='string' AND octet_length(value_json->>'lock_until')>65536,false),"
        "CASE WHEN jsonb_typeof(value_json->'lock_until')='string' AND octet_length(value_json->>'lock_until')<=65536"
        " THEN value_json->>'lock_until' END FROM app_settings WHERE key=$1 FOR UPDATE",
        2,(const char *const[]){lock_key,owner},r,e);
}
static bool row_active(vr_db_result *r,const struct timespec *now){
    if(bool_col(r,3))return true;
    size_t n;const char *s=vr_db_result_value(r,0,4,&n);
    return s&&n<=MAX_UNTIL_BYTES&&vr_workdir_cleanup_lock_active(s,n,(int64_t)now->tv_sec,(uint32_t)now->tv_nsec);
}
static bool tx_setup(vr_db_pool *db,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return vr_db_transaction_begin(db,tx,e)&&query(*tx,
        "SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','1s',true)",0,NULL,r,e);
}
static int acquire_core(vr_db_pool *db,vr_workdir_cleanup_lease *lease,const char **detail,bool *uncertain,vr_error *e){
    *detail="internal server error";
    if(!lease){fail(e,VR_ERROR_INVALID_ARGUMENT,"missing workdir lease");return 500;}
    memset(lease,0,sizeof(*lease));
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_WORKDIR_CLEANUP");
    if(!gate||(strcmp(gate,"1")&&strcmp(gate,"true"))){*detail="conflict: V1 workdir cleanup disabled; enable explicitly";return 409;}
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;int code=500;struct timespec now;char until[48];
    lease->ttl_seconds=ttl_seconds();
    if(!new_owner(lease->owner)){fail(e,VR_ERROR_INTERNAL,"unable to allocate workdir lease owner");goto done;}
    if(!tx_setup(db,&tx,&r,e)||!query(tx,"INSERT INTO app_settings(key,value_json) VALUES($1,'{}'::jsonb) ON CONFLICT(key) DO NOTHING",1,(const char *const[]){lock_key},&r,e)||
       !select_row(tx,lease->owner,&r,e))goto done;
    if(vr_db_result_rows(r)!=1U||!bool_col(r,0)){fail(e,VR_ERROR_INTERNAL,"invalid workdir lease row");goto done;}
    if(!clock_now(&now,e))goto done;
    if(bool_col(r,1)&&row_active(r,&now)){code=409;*detail="conflict: workdir cleanup already running";goto done;}
    if(!expiration(&now,lease->ttl_seconds,until,e)||!query(tx,
       "UPDATE app_settings SET value_json=jsonb_set(jsonb_set(COALESCE(value_json,'{}'::jsonb),'{lock_owner}',to_jsonb($2::text)),"
       "'{lock_until}',to_jsonb($3::text)),updated_at=now() WHERE key=$1 RETURNING value_json->>'lock_owner'",
       3,(const char *const[]){lock_key,lease->owner,until},&r,e))goto done;
    size_t n;const char *stored=vr_db_result_value(r,0,0,&n);
    if(!stored||n!=strlen(lease->owner)||memcmp(stored,lease->owner,n)){fail(e,VR_ERROR_INTERNAL,"workdir lease was not stored");goto done;}
    vr_db_result_free(r);r=NULL;
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;
    if(committed){lease->held=true;code=200;*detail=NULL;}else if(uncertain)*uncertain=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(code!=200&&!(uncertain&&*uncertain))memset(lease,0,sizeof(*lease));
    return code;
}
int vr_workdir_cleanup_acquire(vr_db_pool *db,vr_workdir_cleanup_lease *lease,const char **detail,vr_error *e){
    return acquire_core(db,lease,detail,NULL,e);
}
int vr_workdir_cleanup_acquire_owned_draft(vr_db_pool *db,vr_cleanup_fixture_fs *fs,vr_workdir_cleanup_lease *lease,const char **detail,bool *uncertain,vr_error *e){
    if(!lease||lease->owner[0]||lease->held||!detail||!uncertain||*uncertain)return 409;
#if !defined(VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR) || VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR != 1
    fail(e,VR_ERROR_CONFLICT,"workdir cleanup owner not qualified");return 409;
#else
    if(!vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_WORKDIR,e)||!vr_cleanup_fixture_db_marker(db,fs,e))return 409;
    int code=acquire_core(db,lease,detail,uncertain,e);
    if(code==200&&!vr_cleanup_fixture_scope_note_lease_draft(fs,lease->owner,e)){*uncertain=true;code=500;}
    if(*uncertain)vr_cleanup_fixture_scope_hold_lease_draft(fs,lease->owner);
    return code;
#endif
}
bool vr_workdir_cleanup_renew(vr_db_pool *db,vr_workdir_cleanup_lease *lease,vr_error *e){
    if(!lease)return fail(e,VR_ERROR_CONFLICT,"workdir cleanup lease lost");
    if(!lease->held||!lease->owner[0]||lease->ttl_seconds<30||lease->ttl_seconds>3600){
        lease->held=false;return fail(e,VR_ERROR_CONFLICT,"workdir cleanup lease lost");
    }
    /* Failed refresh fences this process, even if the row has not yet
     * expired. Release remains owner-conditional using the retained token. */
    lease->held=false;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;struct timespec now;char until[48];bool ok=false;
    if(!tx_setup(db,&tx,&r,e)||!select_row(tx,lease->owner,&r,e))goto done;
    if(!clock_now(&now,e))goto done;
    if(vr_db_result_rows(r)!=1U||!bool_col(r,0)||!bool_col(r,2)||bool_col(r,3)||!row_active(r,&now)){
        fail(e,VR_ERROR_CONFLICT,"workdir cleanup lease lost");goto done;
    }
    if(!expiration(&now,lease->ttl_seconds,until,e)||!query(tx,
       "UPDATE app_settings SET value_json=jsonb_set(value_json,'{lock_until}',to_jsonb($3::text)),updated_at=now()"
       " WHERE key=$1 AND value_json->>'lock_owner'=$2 RETURNING value_json->>'lock_owner'",
       3,(const char *const[]){lock_key,lease->owner,until},&r,e))goto done;
    if(vr_db_result_rows(r)!=1U){fail(e,VR_ERROR_CONFLICT,"workdir cleanup lease lost");goto done;}
    vr_db_result_free(r);r=NULL;ok=vr_db_transaction_commit(tx,e);tx=NULL;lease->held=ok;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool release_core(vr_db_pool *db,vr_workdir_cleanup_lease *lease,bool exact,vr_error *e){
    if(!lease)return true;
    lease->held=false;
    if(!lease->owner[0])return true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!tx_setup(db,&tx,&r,e)||!query(tx,"UPDATE app_settings SET value_json=value_json-'lock_owner'-'lock_until',updated_at=now() WHERE key=$1 AND value_json->>'lock_owner'=$2",
       2,(const char *const[]){lock_key,lease->owner},&r,e))goto done;
    if(exact){unsigned long changed=0;if(!vr_db_result_affected_rows(r,&changed)||changed!=1U)goto done;}
    vr_db_result_free(r);r=NULL;ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(ok)memset(lease,0,sizeof(*lease));
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}

bool vr_workdir_cleanup_release(vr_db_pool *db,vr_workdir_cleanup_lease *lease,vr_error *e){return release_core(db,lease,false,e);}
bool vr_workdir_cleanup_release_checked(vr_db_pool *db,vr_workdir_cleanup_lease *lease,vr_error *e){
    if(!lease||!lease->held||!lease->owner[0])return fail(e,VR_ERROR_CONFLICT,"workdir cleanup lease lost");
    return release_core(db,lease,true,e);
}
bool vr_workdir_cleanup_release_owned_draft(vr_db_pool *db,vr_cleanup_fixture_fs *fs,vr_workdir_cleanup_lease *lease,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR) || VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR != 1
    return fail(e,VR_ERROR_CONFLICT,"workdir cleanup owner not qualified");
#else
    if(!lease||!lease->owner[0]||!memchr(lease->owner,0,sizeof(lease->owner))||
       !vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_WORKDIR,e)||
       !vr_cleanup_fixture_scope_note_lease_draft(fs,lease->owner,e)||!vr_cleanup_fixture_db_marker(db,fs,e))return false;
    char owner[96];memcpy(owner,lease->owner,sizeof(owner));
    bool ok=release_core(db,lease,true,e);
    if(ok)ok=vr_cleanup_fixture_scope_release_confirmed_draft(fs,owner,e);
    if(!ok)vr_cleanup_fixture_scope_hold_lease_draft(fs,owner);
    return ok;
#endif
}
