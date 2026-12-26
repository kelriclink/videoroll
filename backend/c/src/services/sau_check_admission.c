#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_native_read.h"
#include "videoroll/crypto.h"
#include "subtitle_request.h"
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <stdlib.h>
#include <string.h>
#include "sau_check_shared.inc"

/* Admission only. The dedicated Rust checker owns execution and recovery. */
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
