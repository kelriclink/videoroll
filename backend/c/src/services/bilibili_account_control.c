#define _POSIX_C_SOURCE 200809L
#include "videoroll/bilibili_account_control.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#if defined(VR_WITH_BILI_NAMED_CONTROL) && VR_WITH_BILI_NAMED_CONTROL == 1
/* Canonical UUID only; never broaden active path admission. */
static bool canonical_uuid(const char *in,char out[37]) {
    if(!in||strlen(in)!=36U)return false;
    for(size_t i=0U;i<36U;++i){
        unsigned char c=(unsigned char)in[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
        out[i]=(char)c;
    }
    out[36]='\0';return true;
}
static int refusal(vr_error *e,int status,vr_error_code code,const char *detail) {
    vr_error_set(e,code,"%s",detail);return status;
}
static bool decimal_mid(const char *s,size_t n,int64_t *out) {
    size_t i=0U;uint64_t value=0U;
    if(!s||!n)return false;
    if(s[0]=='+')++i;
    if(i==n)return false;
    for(;i<n;++i){
        if(s[i]<'0'||s[i]>'9')return false;
        unsigned digit=(unsigned)(s[i]-'0');
        if(value>((uint64_t)INT64_MAX-digit)/10U)return false;
        value=value*10U+digit;
    }
    if(!value)return false;
    *out=(int64_t)value;return true;
}
#endif

int vr_bilibili_named_account_disable(vr_db_pool *db,const char *account_id,
                                      char **response,vr_error *error) {
#if !defined(VR_WITH_BILI_NAMED_CONTROL) || VR_WITH_BILI_NAMED_CONTROL != 1
    (void)db;(void)account_id;if(response)*response=NULL;
    vr_error_set(error,VR_ERROR_UNAVAILABLE,"named Bilibili account control is not qualified");
    return 501;
#else
    static const char lock_account[]=
        "SELECT name FROM accounts WHERE id=$1::uuid AND platform='bilibili'::platform FOR UPDATE";
    static const char flight[]=
        "SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE account_id=$1::uuid"
        " AND platform='bilibili' AND state='submitting')";
    static const char disable[]=
        "UPDATE accounts SET secrets_encrypted='',is_active=false,check_state='unchecked',"
        " last_checked_at=NULL,last_check_message=NULL,rotated_at=now() WHERE id=$1::uuid"
        " RETURNING id";
    static const char receipt_sql[]=
        "SELECT jsonb_build_object('id',$1::uuid,'name',$2::text,'is_active',false,"
        " 'cookie_set',false,'in_flight',$3::boolean,'warning',CASE WHEN $3::boolean"
        " THEN 'already running platform publication may still finish; verify external result'"
        " ELSE NULL END)::text";
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;char id[37],*name=NULL;
    bool inflight=false;int status=500;
    if(!response||!error||!db)return 500;
    *response=NULL;vr_error_clear(error);
    if(!canonical_uuid(account_id,id))
        return refusal(error,400,VR_ERROR_INVALID_ARGUMENT,"invalid account ID");
    if(!vr_db_transaction_begin(db,&tx,error))goto done;
    if(!vr_db_transaction_query(tx,lock_account,1,(const char *const[]){id},&row,error))goto done;
    if(!vr_db_result_rows(row)){
        status=refusal(error,404,VR_ERROR_NOT_FOUND,"Bilibili account not found");goto done;
    }
    if(vr_db_result_rows(row)!=1U||vr_db_result_columns(row)!=1U)goto done;
    const char *raw=vr_db_result_value(row,0,0,NULL);if(!raw)goto done;
    name=strdup(raw);if(!name){vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"allocation failed");goto done;}
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,flight,1,(const char *const[]){id},&row,error)||
       vr_db_result_rows(row)!=1U||vr_db_result_columns(row)!=1U)goto done;
    raw=vr_db_result_value(row,0,0,NULL);
    if(!raw||(strcmp(raw,"t")&&strcmp(raw,"f")))goto done;
    inflight=!strcmp(raw,"t");vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,disable,1,(const char *const[]){id},&row,error)||
       vr_db_result_rows(row)!=1U||vr_db_result_columns(row)!=1U)goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,receipt_sql,3,(const char *const[]){id,name,inflight?"true":"false"},&row,error)||
       vr_db_result_rows(row)!=1U||vr_db_result_columns(row)!=1U)goto done;
    size_t n=0U;raw=vr_db_result_value(row,0,0,&n);
    if(!raw||n>4096U)goto done;
    *response=malloc(n+1U);if(!*response){vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"allocation failed");goto done;}
    memcpy(*response,raw,n);(*response)[n]='\0';
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_commit(tx,error)){tx=NULL;goto done;}tx=NULL;
    status=200;
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    free(name);
    if(status!=200){free(*response);*response=NULL;}
    if(status==500&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_INTERNAL,"invalid named account disable receipt");
    return status;
#endif
}

int vr_bilibili_named_check_fingerprint(const char *cookie,size_t n,bool rotated,
    int64_t micros,unsigned char digest[32],vr_error *error) {
#if !defined(VR_WITH_BILI_NAMED_CONTROL) || VR_WITH_BILI_NAMED_CONTROL != 1
    (void)cookie;(void)n;(void)rotated;(void)micros;
    if(digest)vr_crypto_clear(digest,32U);
    vr_error_set(error,VR_ERROR_UNAVAILABLE,"named Bilibili account control is not qualified");
    return 501;
#else
    if(!digest)return refusal(error,500,VR_ERROR_INTERNAL,"invalid fingerprint output");
    vr_crypto_clear(digest,32U);
    if(!cookie||!n||n>16384U||memchr(cookie,0,n))
        return refusal(error,400,VR_ERROR_INVALID_ARGUMENT,"invalid resolved account credential");
    /* Rust Sha256(cookie bytes || NUL || rotated_at.timestamp_micros BE i64).
       The source input must come from the qualified selected-account resolver,
       not an HTTP request or supplied digest. This helper never reads DB. */
    const size_t bytes=n+1U+(rotated?8U:0U);
    unsigned char *message=malloc(bytes);
    if(!message)return refusal(error,500,VR_ERROR_OUT_OF_MEMORY,"allocation failed");
    memcpy(message,cookie,n);message[n]=0;
    if(rotated){
        const uint64_t bits=(uint64_t)micros;
        for(unsigned int i=0U;i<8U;++i)message[n+1U+i]=(unsigned char)(bits>>(56U-8U*i));
    }
    bool okay=vr_crypto_sha256(message,bytes,digest);
    vr_crypto_clear(message,bytes);free(message);
    if(!okay){vr_crypto_clear(digest,32U);return refusal(error,500,VR_ERROR_INTERNAL,"fingerprint unavailable");}
    vr_error_clear(error);return 200;
#endif
}

int vr_bilibili_named_check_prepare(const char *account_id,const char *profile,size_t length,
    const unsigned char before[32],const unsigned char after[32],
    char **prospective_receipt,char **check_label,vr_error *error) {
#if !defined(VR_WITH_BILI_NAMED_CONTROL) || VR_WITH_BILI_NAMED_CONTROL != 1
    (void)account_id;(void)profile;(void)length;(void)before;(void)after;
    if(prospective_receipt)*prospective_receipt=NULL;
    if(check_label)*check_label=NULL;
    vr_error_set(error,VR_ERROR_UNAVAILABLE,"named Bilibili account control is not qualified");
    return 501;
#else
    vr_json_document *parsed=NULL,*out=NULL;char id[37],prefix[64];
    int status=500;int64_t code=0,mid=0;size_t n=0U,begin=0U,trimmed=0U,cut=0U;
    const char *uname=NULL,*mid_text=NULL;size_t mid_n=0U;
    if(!prospective_receipt||!check_label||!error)return 500;
    *prospective_receipt=NULL;*check_label=NULL;vr_error_clear(error);
    if(!canonical_uuid(account_id,id))return refusal(error,400,VR_ERROR_INVALID_ARGUMENT,"invalid account ID");
    if(!profile||length>2U*1024U*1024U)
        return refusal(error,502,VR_ERROR_UNAVAILABLE,"Bilibili metadata response too large");
    if(!vr_json_parse(profile,length,2U*1024U*1024U,&parsed,error)){
        status=refusal(error,502,VR_ERROR_UNAVAILABLE,"Bilibili metadata returned invalid JSON");goto done;
    }
    vr_json_value root=vr_json_root_value(parsed);
    if(!vr_json_value_i64(parsed,vr_json_object_get_last_value(parsed,root,"code"),&code)||code!=0){
        status=refusal(error,401,VR_ERROR_UNAVAILABLE,"not authorized");goto done;
    }
    vr_json_value data=vr_json_object_get_last_value(parsed,root,"data");
    if(!vr_json_value_is_object(parsed,data)){
        status=refusal(error,502,VR_ERROR_UNAVAILABLE,"Bilibili profile is incomplete");goto done;
    }
    vr_json_value mv=vr_json_object_get_last_value(parsed,data,"mid");
    if(!vr_json_value_i64(parsed,mv,&mid)&&
       !(vr_json_value_is_string(parsed,mv,&mid_text,&mid_n)&&decimal_mid(mid_text,mid_n,&mid)))mid=0;
    if(mid<=0){status=refusal(error,502,VR_ERROR_UNAVAILABLE,"Bilibili account mid missing");goto done;}
    if(!vr_json_value_is_string(parsed,vr_json_object_get_last_value(parsed,data,"uname"),&uname,&n)||
       !vr_management_trim_unicode_space(uname,n,&begin,&trimmed)||!trimmed){
        status=refusal(error,502,VR_ERROR_UNAVAILABLE,"Bilibili account name missing");goto done;
    }
    uname+=begin;n=trimmed;
    /* Rust would fail to persist a NUL label in PostgreSQL. Fail closed. */
    if(memchr(uname,0,n)){
        status=refusal(error,500,VR_ERROR_INTERNAL,"Bilibili profile label cannot be represented");goto done;
    }
    /* Comparing fingerprints is necessary, never sufficient provenance for
       a write. There is no settlement route or provider caller in this port. */
    if(!before||!after||!vr_crypto_constant_time_equal(before,after,32U)){
        status=refusal(error,409,VR_ERROR_CONFLICT,"Bilibili account changed during verification");goto done;
    }
    int32_t pos=0;
    for(size_t i=0;i<80U&&pos<(int32_t)n;++i){
        UChar32 cp;U8_NEXT((const uint8_t*)uname,pos,(int32_t)n,cp);
        if(cp<0)goto done;
        cut=(size_t)pos;
    }
    int chars=snprintf(prefix,sizeof(prefix),"Bilibili mid=%" PRId64 ", uname=",mid);
    if(chars<0||(size_t)chars>=sizeof(prefix))goto done;
    *check_label=malloc((size_t)chars+cut+1U);if(!*check_label)goto done;
    memcpy(*check_label,prefix,(size_t)chars);memcpy(*check_label+(size_t)chars,uname,cut);
    (*check_label)[(size_t)chars+cut]='\0';
    size_t outlen=0U;
    if(!vr_json_parse("{}",2U,2U*1024U*1024U,&out,error)||
       !vr_json_object_set_string(out,"id",id,36U,error)||
       !vr_json_object_set_i64(out,"mid",mid,error)||
       !vr_json_object_set_string(out,"uname",uname,n,error)||
       !vr_json_write(out,prospective_receipt,&outlen,error))goto done;
    /* Source candidate only: no check_state=valid field or API response.
       Only after a durable UPDATE under trusted provider/credential/locked
       row proof may an actual handler construct the final Rust receipt. */
    status=200;
done:
    vr_json_document_free(parsed);vr_json_document_free(out);
    if(status!=200){free(*prospective_receipt);*prospective_receipt=NULL;free(*check_label);*check_label=NULL;}
    if(status==500&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_INTERNAL,"profile receipt unavailable");
    return status;
#endif
}
