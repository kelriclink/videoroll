#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_native_read.h"
#include "videoroll/sau_canonical_policy.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"
#include "subtitle_request.h"
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sau_check_shared.inc"

static bool import_name(const char *raw,size_t length,char name[65]) {
    size_t start=0,n=0;
    if(!raw||!vr_management_trim_unicode_space(raw,length,&start,&n)||!n||n>64U)return false;
    for(size_t i=0;i<n;++i){
        unsigned char ch=(unsigned char)raw[start+i];
        bool alnum=(ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9');
        if(!alnum&&(!i||(ch!='.'&&ch!='_'&&ch!='-')))return false;
    }
    memcpy(name,raw+start,n);name[n]=0;
    return true;
}

unsigned int vr_sau_native_import(vr_db_pool *db,const char *raw_platform,
        const char *raw_name,size_t name_length,const unsigned char *raw_state,size_t state_length,
        const atomic_bool *cancel,char **body) {
    char p[12],name[65],key[112],id[37],op[37],state[64];
    const char *server_error="{\"detail\":\"internal server error\"}";
    const char *login_busy="{\"detail\":\"conflict: account is busy; wait for browser login\"}";
    const char *job_busy="{\"detail\":\"conflict: account is busy; wait for the current check or publish job\"}";
    const char *detail=server_error,*invalid=NULL;
    char *secret=NULL;
    size_t secret_length=0;
    unsigned int status=500U;
    vr_db_transaction *tx=NULL;
    vr_db_result *r=NULL;
    vr_error e={0};
    *body=NULL;
    if(!platform(raw_platform,p))return fail(400U,"{\"detail\":\"invalid input: unsupported social platform\"}",body);
    if(!import_name(raw_name,name_length,name))return fail(400U,"{\"detail\":\"invalid input: invalid account name\"}",body);
    vr_sau_canonical_result parsed=vr_sau_native_import_secret(raw_state,state_length,&secret,&secret_length,&invalid);
    if(parsed==VR_SAU_CANONICAL_REJECTED&&invalid){
        char message[160];
        int n=snprintf(message,sizeof(message),"{\"detail\":\"invalid input: %s\"}",invalid);
        return n>0&&(size_t)n<sizeof(message)?fail(400U,message,body):fail(500U,server_error,body);
    }
    if(parsed==VR_SAU_CANONICAL_UNSUPPORTED_NUMBER)
        return fail(503U,"{\"detail\":\"storage_state contains an unsupported JSON value\"}",body);
    if(parsed!=VR_SAU_CANONICAL_OK)return fail(503U,"{\"detail\":\"service temporarily unavailable\"}",body);
    int n=snprintf(key,sizeof(key),"videoroll:sau-account:%s:%s",p,name);
    if(n<0||(size_t)n>=sizeof(key)||!active(cancel)||!vr_db_transaction_begin(db,&tx,&e)||
       !query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r)||
       !query(tx,"SET LOCAL log_parameter_max_length=0",0,NULL,&r)||
       !query(tx,"SET LOCAL log_parameter_max_length_on_error=0",0,NULL,&r)||
       !query(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1,0))",1,(const char *const[]){key},&r)||
       !active(cancel)||!query(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' "
         "AND status IN ('pending','processing') AND request_json->>'platform'=$1 AND request_json->>'account_name'=$2)",
         2,(const char *const[]){p,name},&r))goto done;
    int busy=flag(r,0);
    if(busy<0)goto done;
    if(busy){detail=login_busy;status=409U;goto done;}
    if(!query(tx,"INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state) "
         "VALUES(gen_random_uuid(),$1::platform,$2,'',false,'unchecked') ON CONFLICT(platform,name) DO NOTHING",
         2,(const char *const[]){p,name},&r)||
       !query(tx,"SELECT id::text,check_state,is_active,secrets_encrypted COLLATE \"C\"=$3::text COLLATE \"C\" "
         "FROM accounts WHERE platform::text=$1 AND name=$2 FOR UPDATE",3,(const char *const[]){p,name,secret},&r)||
       !text(r,0,id,sizeof(id))||!text(r,1,state,sizeof(state)))goto done;
    int is_active=flag(r,2),same=flag(r,3);
    if(is_active<0||same<0)goto done;
    busy=account_busy(tx,id,state,&r);
    if(busy<0)goto done;
    if(busy){detail=busy==1?login_busy:job_busy;status=409U;goto done;}
    if(!active(cancel))goto done;
    if(is_active&&same&&!strcmp(state,"queued")){
        int found=pending(tx,id,&r,op);
        if(found<0)goto done;
        if(found)goto respond;
    }
    unsigned long changed=0;
    if(!query(tx,"UPDATE operation_inbox SET status='completed',result_json='{\"status\":\"superseded\"}'::jsonb,"
         "completed_at=now(),updated_at=now() WHERE runtime_engine='rust-sau-check' AND status='pending' AND request_json->>'account_id'=$1",
         1,(const char *const[]){id},&r)||
       !query(tx,"UPDATE accounts SET secrets_encrypted=$2,rotated_at=now(),is_active=true,check_state='queued',"
         "last_checked_at=NULL,last_check_message=NULL WHERE id=$1::uuid",2,(const char *const[]){id,secret},&r)||
       !vr_db_result_affected_rows(r,&changed)||changed!=1UL||!enqueue(tx,id,&r,op))goto done;
respond:
    if(!active(cancel)||!receipt(tx,id,op,&r,body)||!active(cancel))goto done;
    if(vr_db_transaction_commit(tx,&e))status=200U;
    tx=NULL;
done:
    vr_db_result_free(r);
    if(tx&&!vr_db_transaction_rollback_checked(tx)){status=500U;detail=server_error;}
    vr_crypto_clear(secret,secret_length+1U);free(secret);
    vr_crypto_clear(&e,sizeof(e));
    if(status==200U)return status;
    free(*body);
    return fail(status,detail,body);
}

/* Admission only. A separately owned C/native-compatible checker executes it. */
unsigned int vr_sau_native_recheck(vr_db_pool *db, const char *request_id,
                                   const atomic_bool *cancel, char **body) {
    vr_db_transaction *tx=NULL;
    vr_db_result *r=NULL;
    vr_error e={0};
    char id[37], state[64], op[37];
    unsigned int status=500U;
    const char *detail="{\"detail\":\"internal server error\"}";
    *body=NULL;
    if (!request_id || !vr_subtitle_uuid(request_id,strlen(request_id),id) || strcmp(id,request_id))
        return fail(400U,"{\"detail\":\"invalid input: invalid SAU resource path\"}",body);
    if (!active(cancel) || !vr_db_transaction_begin(db,&tx,&e) ||
        !query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r)) goto done;
    if(!query(tx,"SELECT platform::text,check_state,is_active,secrets_encrypted<>'' FROM accounts WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){id},&r))goto done;
    char raw_platform[64],norm[12];
    if(!vr_db_result_rows(r)||!text(r,0,raw_platform,sizeof(raw_platform))||!platform(raw_platform,norm)){status=404U;detail="{\"detail\":\"resource not found: social account not found\"}";goto done;}
    if(!text(r,1,state,sizeof(state)))goto done;
    int a=flag(r,2),has_secret=flag(r,3);if(a<0||has_secret<0)goto done;
    if(!a||!has_secret){status=400U;detail="{\"detail\":\"invalid input: social account is inactive\"}";goto done;}
    int b=account_busy(tx,id,state,&r);if(b<0)goto done;if(b){status=409U;detail=b==1?"{\"detail\":\"conflict: account is busy; wait for browser login\"}":"{\"detail\":\"conflict: account is busy; wait for the current check or publish job\"}";goto done;}
    if(!active(cancel)||!query(tx,"UPDATE accounts SET check_state='queued',last_check_message=NULL WHERE id=$1::uuid",1,(const char *const[]){id},&r))goto done;
    if (!enqueue(tx,id,&r,op) || !active(cancel) ||
        !receipt(tx,id,op,&r,body) || !active(cancel)) goto done;
    if (vr_db_transaction_commit(tx,&e)) status=200U;
    tx=NULL;
done:
    vr_db_result_free(r);
    if (tx) vr_db_transaction_rollback(tx);
    vr_crypto_clear(&e,sizeof(e));
    if (status==200U) return status;
    free(*body);
    return fail(status,detail,body);
}
