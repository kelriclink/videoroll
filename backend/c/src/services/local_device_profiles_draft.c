#define _GNU_SOURCE
#include "videoroll/local_device_profiles_draft.h"
#include "videoroll/local_render_policy.h"
#include "videoroll/crypto.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#define FRAME_MAX (4U*1024U*1024U)
struct vr_local_device_profiles_authority {
    vr_db_pool *db;pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],marker[128];bool private_db,private_namespaces,sole_client,tainted;
    bool attempt_active,commit_acknowledged,rollback_unconfirmed;
    int32_t expected_version,attempted_version;
    unsigned char attempted_profile_sha256[32];
};
static vr_local_device_profiles_authority *registered=NULL;
static bool authority(const vr_local_device_profiles_authority *a,vr_db_pool *db){
#if defined(VR_ENABLE_QUALIFIED_DEVICE_PROFILES) && VR_ENABLE_QUALIFIED_DEVICE_PROFILES == 1
    struct stat m,n;
    return a&&a==registered&&!a->tainted&&a->db==db&&a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&
       a->private_db&&a->private_namespaces&&a->sole_client&&memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&
       memchr(a->marker,0,sizeof(a->marker))&&a->marker[0]&&!stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&
       m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
#else
    (void)a;(void)db;(void)registered;return false;
#endif
}
static int failure(vr_error *e,int status,const char *reason){
    vr_error_set(e,status==409?VR_ERROR_CONFLICT:status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",reason);return status;
}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_local_device_profiles_authority *a,vr_error *e){
    const char *p[]={a->system_id,a->marker};vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b205.synthetic.device_profiles' AND value_json=to_jsonb($2::text))"
       " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
       " AND backend_type='client backend' AND pid<>pg_backend_pid())",2,p,&r,e);
    const char *value=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;ok=value&&!strcmp(value,"t");
    vr_db_result_free(r);return ok;
}
static bool begin(vr_db_pool *db,const vr_local_device_profiles_authority *a,vr_db_transaction **tx,vr_error *e){
    return authority(a,db)&&vr_db_transaction_begin(db,tx,e)&&command(*tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,e)&&
       command(*tx,"SET LOCAL lock_timeout='250ms'",0,NULL,e)&&identity(*tx,a,e);
}
static bool i32_cell(vr_db_result *r,size_t col,int32_t *out){
    size_t len=0;const char *s=vr_db_result_value(r,0,col,&len);if(!s||!len||len>=16U)return false;
    char *end=NULL;intmax_t v=strtoimax(s,&end,10);
    if(end!=s+len||v<INT32_MIN||v>INT32_MAX)return false;*out=(int32_t)v;return true;
}
static bool gate_env(const char *name){const char *v=getenv(name);return v&&(!strcmp(v,"1")||!strcmp(v,"true"));}
static bool can_write(void){
    return gate_env("VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE")||gate_env("VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL");
}
static int view(vr_db_transaction *tx,const char *capacity,char **out,vr_error *e){
    vr_db_result *r=NULL;int code=503;int32_t version=0;
    if(!vr_db_transaction_query(tx,"SELECT CASE WHEN octet_length(value_json::text)<=4194304 THEN value_json::text END,version::text"
       " FROM app_settings WHERE key='render.local_devices'",0,NULL,&r,e)||vr_db_result_rows(r)>1U)goto done;
    bool configured=vr_db_result_rows(r)==1U;size_t n=0;const char *raw=configured?vr_db_result_value(r,0,0,&n):NULL;
    if(configured&&(!raw||n>FRAME_MAX||!i32_cell(r,1,&version)))goto done;
    code=vr_local_render_policy_view_draft(raw,n,configured,version,capacity,out,e);
done:vr_db_result_free(r);return code;
}
static bool exact_readback(vr_db_transaction *tx,const char *profile,const char *version,vr_error *e){
    const char *p[]={profile,version};vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,"SELECT value_json=$1::jsonb AND version=$2::int FROM app_settings WHERE key='render.local_devices'",2,p,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
int vr_local_device_profiles_get_draft(vr_db_pool *db,const vr_local_device_profiles_authority *a,const atomic_bool *cancel,vr_device_policy_outcome *out,char **response,vr_error *e){
    if(!out||*out!=VR_DEVICE_POLICY_HELD||!response||*response||!alive(cancel)||!authority(a,db)||a->attempt_active)return failure(e,503,"render device profile owner not qualified");
    vr_db_transaction *tx=NULL;int code=503;
    if(begin(db,a,&tx,e)&&alive(cancel))code=view(tx,getenv("VIDEOROLL_V2_RENDER_SLOTS"),response,e);
    if(tx)vr_db_transaction_rollback(tx);
    if(code==200&&alive(cancel)&&authority(a,db))*out=VR_DEVICE_POLICY_READ;
    else{free(*response);*response=NULL;if(code==200)code=503;}return code;
}
int vr_local_device_profiles_put_draft(vr_db_pool *db,const vr_local_device_profiles_authority *a,const char *raw,size_t n,const atomic_bool *cancel,vr_device_policy_outcome *out,char **response,vr_error *e){
    if(!out||*out!=VR_DEVICE_POLICY_HELD||!response||*response||!alive(cancel)||!authority(a,db)||a->attempt_active)return failure(e,503,"render device profile owner not qualified");
    vr_local_device_profiles_authority *owner=registered;
    int32_t expected=0,actual=0;const char *reason=NULL;char *profile=NULL;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    int code=vr_local_render_update_decode_draft(raw,n,&expected,&profile,&reason,e);if(code!=200)goto done;
    if(!can_write()){
        code=failure(e,409,"V1 RenderWorker controls disabled until explicitly enabled on an isolated or audited deployment");goto done;}
    if(reason){code=failure(e,400,reason);goto done;}code=503;
    if(!begin(db,a,&tx,e)||!alive(cancel)||!command(tx,"SELECT pg_advisory_xact_lock(hashtextextended('app.settings:render.local_devices',0))",0,NULL,e)||
       !vr_db_transaction_query(tx,"SELECT version::text FROM app_settings WHERE key='render.local_devices' FOR UPDATE",0,NULL,&r,e)||
       vr_db_result_rows(r)>1U||(vr_db_result_rows(r)&&!i32_cell(r,0,&actual)))goto done;
    vr_db_result_free(r);r=NULL;
    if(actual!=expected){code=failure(e,409,"render device settings changed; reload before saving");goto done;}
    if(expected==INT32_MAX){code=failure(e,409,"render policy version exhausted");goto done;}
    int32_t next=expected+1;char version[16];snprintf(version,sizeof(version),"%" PRId32,next);
    const char *p[]={profile,version};unsigned long changed=0;
    unsigned char digest[32];
    if(!alive(cancel)||!authority(a,db)||!can_write()||!identity(tx,a,e)||
       !vr_crypto_sha256((const unsigned char *)profile,strlen(profile),digest))goto done;
    /* Retain exact attempted generation and canonical profile identity
     * before dispatch. A later void rollback is not a proof of no effect. */
    owner->expected_version=expected;owner->attempted_version=next;
    memcpy(owner->attempted_profile_sha256,digest,sizeof(digest));
    owner->attempt_active=true;owner->commit_acknowledged=false;owner->rollback_unconfirmed=false;
    if(!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('render.local_devices',$1::jsonb,$2::int)"
       " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=EXCLUDED.version,updated_at=now()",2,p,&r,e)||
       !vr_db_result_affected_rows(r,&changed)||changed!=1U||!exact_readback(tx,profile,version,e)||!alive(cancel)||!authority(a,db)||
       !can_write()||!identity(tx,a,e))goto done;
    vr_db_result_free(r);r=NULL;bool committed=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!committed){owner->tainted=true;*out=VR_DEVICE_POLICY_COMMIT_UNKNOWN;code=failure(e,503,"render policy commit outcome unknown");goto done;}
    owner->commit_acknowledged=true;*out=VR_DEVICE_POLICY_COMMITTED_READBACK_HELD;
    if(!begin(db,a,&tx,e)||!exact_readback(tx,profile,version,e)||!alive(cancel))goto done;
    code=vr_local_render_policy_view_draft(profile,strlen(profile),true,next,getenv("VIDEOROLL_V2_RENDER_SLOTS"),response,e);
    if(code==200&&authority(a,db)&&alive(cancel)){
        *out=VR_DEVICE_POLICY_SAVED;owner->attempt_active=false;
    }else{free(*response);*response=NULL;owner->tainted=true;if(code==200)code=503;}
done:vr_db_result_free(r);
    if(owner->attempt_active&&!owner->commit_acknowledged){
        /* Unknown covers attempted write + local rollback as well as
         * lost commit acknowledgement. No replay until independent proof. */
        owner->tainted=true;owner->rollback_unconfirmed=tx!=NULL;
        *out=VR_DEVICE_POLICY_COMMIT_UNKNOWN;
        code=failure(e,503,"render policy write/rollback outcome unconfirmed");
    }
    if(tx)vr_db_transaction_rollback(tx);free(profile);
    if(*out==VR_DEVICE_POLICY_COMMITTED_READBACK_HELD)owner->tainted=true;return code;
}
