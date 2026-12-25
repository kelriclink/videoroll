#define _POSIX_C_SOURCE 200809L
#include "videoroll/desktop_grants.h"
#include "videoroll/auth.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define SECRET_LIMIT 8192U
#define COOKIE_LIMIT 2048U
#define HASH_LIMIT 512U

static const char denied[]="forbidden: desktop grant is invalid or expired";
static const char disabled[]="not authorized";
static const char internal[]="internal server error";

void vr_desktop_grants_reply_clear(vr_desktop_grants_reply *reply) {
    if (reply) vr_crypto_clear(reply,sizeof(*reply));
}
static unsigned finish(vr_desktop_grants_reply *reply,unsigned status,const char *detail) {
    if (reply) { reply->status=status; reply->detail=detail; }
    return status;
}
static bool gate_valid(const vr_desktop_grants_gate *gate,bool proxy) {
    return gate && gate->mode==VR_DESKTOP_GRANTS_ISOLATED_FIXTURE &&
        gate->raw_target_validated && gate->ordered_cookie_headers_validated &&
        (!proxy || gate->trusted_proxy_scope_validated);
}
static bool nonblank(const char *text,size_t limit) {
    if (!text) return false;
    size_t n=strnlen(text,limit+1U),start,length;
    return n<=limit && vr_management_trim_unicode_space(text,n,&start,&length) && length!=0;
}
static void hex(const unsigned char *bytes,size_t n,char *out) {
    static const char digits[]="0123456789abcdef";
    for (size_t i=0;i<n;i++) {out[2U*i]=digits[bytes[i]>>4U];out[2U*i+1U]=digits[bytes[i]&15U];}
    out[n*2U]='\0';
}
/* Original auth verifies MAC over canonical decimal i64 expiry, while owner
 * fingerprint hashes the ORIGINAL trimmed cookie. Do not use internal-token
 * auth or canonicalize the owner. Every temporary secret buffer is cleared. */
static bool authenticate(vr_db_pool *db,const char *secret,
    const vr_desktop_span *headers,size_t n,char owner[65]) {
    vr_desktop_span cookie={0};
    char hash[HASH_LIMIT]={0},cookie_secret[68]={0},key_text[640]={0};
    char message[COOKIE_LIMIT+32U]={0},canonical_sig[44]={0};
    unsigned char derived[32]={0},key[32]={0},mac[32]={0},received[32]={0};
    bool valid=false;
    vr_error err; vr_error_clear(&err); owner[0]='\0';
    if (!db || !nonblank(secret,SECRET_LIMIT) ||
        !vr_desktop_cookie_extract(headers,n,&cookie) || !cookie.data ||
        !cookie.length || cookie.length>=COOKIE_LIMIT ||
        memchr(cookie.data,'\0',cookie.length)) goto done;
    const char *first=memchr(cookie.data,'.',cookie.length);
    if (!first || first==cookie.data) goto done;
    const char *last=memchr(first+1,'.',cookie.length-(size_t)(first+1-cookie.data));
    if (!last || last==first+1 || cookie.length-(size_t)(last+1-cookie.data)!=43U) goto done;
    const char *p=first+1;
    if (*p=='+') ++p;
    if (p==last || *p=='-') goto done; /* negative i64 is already expired */
    int64_t expires=0;
    while (p<last) {
        if (*p<'0'||*p>'9') goto done;
        int digit=*p++-'0';
        if (expires>(INT64_MAX-digit)/10) goto done;
        expires=expires*10+digit;
    }
    if (!vr_auth_load_admin_password_hash(db,hash,sizeof(hash),&err) ||
        !nonblank(hash,HASH_LIMIT-1U)) goto done;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME,&now)!=0 || now.tv_sec<0 ||
        (int64_t)now.tv_sec>=expires) goto done;
    size_t got=0,canonical_length=0;
    if (!vr_crypto_base64url_decode(last+1,43U,received,sizeof(received),&got) ||
        got!=sizeof(received) ||
        !vr_crypto_base64url_encode(received,sizeof(received),canonical_sig,sizeof(canonical_sig),&canonical_length) ||
        canonical_length!=43U || memcmp(canonical_sig,last+1,43U)!=0) goto done;
    static const char label[]="videoroll-admin-cookie:v1";
    if (!vr_crypto_hmac_sha256((const unsigned char *)secret,strlen(secret),
            (const unsigned char *)label,sizeof(label)-1U,derived)) goto done;
    memcpy(cookie_secret,"v1.",3U); hex(derived,sizeof(derived),cookie_secret+3U);
    int k=snprintf(key_text,sizeof(key_text),"videoroll-admin-cookie-key:v1:%s:%s",cookie_secret,hash);
    int m=snprintf(message,sizeof(message),"%.*s.%" PRId64,(int)(first-cookie.data),cookie.data,expires);
    if (k<0 || (size_t)k>=sizeof(key_text) || m<0 || (size_t)m>=sizeof(message) ||
        !vr_crypto_sha256((const unsigned char *)key_text,(size_t)k,key) ||
        !vr_crypto_hmac_sha256(key,sizeof(key),(const unsigned char *)message,(size_t)m,mac) ||
        !vr_crypto_constant_time_equal(mac,received,sizeof(mac))) goto done;
    valid=vr_desktop_fingerprint(cookie,owner);
done:
    vr_crypto_clear(hash,sizeof(hash));vr_crypto_clear(cookie_secret,sizeof(cookie_secret));
    vr_crypto_clear(key_text,sizeof(key_text));vr_crypto_clear(message,sizeof(message));
    vr_crypto_clear(canonical_sig,sizeof(canonical_sig));vr_crypto_clear(derived,sizeof(derived));
    vr_crypto_clear(key,sizeof(key));vr_crypto_clear(mac,sizeof(mac));vr_crypto_clear(received,sizeof(received));
    if (!valid) vr_crypto_clear(owner,65U);
    return valid;
}
unsigned vr_desktop_grants_preflight(vr_db_pool *db,const char *secret,
    const vr_desktop_grants_gate *gate,const vr_desktop_span *cookies,size_t n) {
    char owner[65]={0};
    bool ok=gate_valid(gate,false)&&authenticate(db,secret,cookies,n,owner);
    vr_crypto_clear(owner,sizeof(owner));
    return ok?200U:401U;
}
static bool uuid4(char out[37]) {
    unsigned char b[16];bool ok=vr_crypto_random_bytes(b,sizeof(b));
    if (ok) {
        b[6]=(unsigned char)((b[6]&15U)|64U);b[8]=(unsigned char)((b[8]&63U)|128U);
        int n=snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
          (unsigned)b[0],(unsigned)b[1],(unsigned)b[2],(unsigned)b[3],(unsigned)b[4],(unsigned)b[5],(unsigned)b[6],(unsigned)b[7],
          (unsigned)b[8],(unsigned)b[9],(unsigned)b[10],(unsigned)b[11],(unsigned)b[12],(unsigned)b[13],(unsigned)b[14],(unsigned)b[15]);
        ok=n==36;
    }
    vr_crypto_clear(b,sizeof(b));return ok;
}
/* Rust Utc::now + TTL is computed once before the retry loop, independent of
 * the DB clock. PostgreSQL/sqlx timestamp storage has microsecond precision;
 * public Chrono serialization uses AutoSi (0/3/6/9 fractional digits). */
static bool clock_text(unsigned add,char db[40],char public_text[40]) {
    struct timespec ts;struct tm tm;char prefix[24];
    if(clock_gettime(CLOCK_REALTIME,&ts)!=0||ts.tv_sec<0||ts.tv_nsec<0||
       ts.tv_nsec>=1000000000L||(uint64_t)ts.tv_sec>INT64_MAX-add)return false;
    int64_t sec=(int64_t)ts.tv_sec+(int64_t)add;
    time_t value=(time_t)sec;if((int64_t)value!=sec||!gmtime_r(&value,&tm))return false;
    if(strftime(prefix,sizeof(prefix),"%Y-%m-%dT%H:%M:%S",&tm)!=19U)return false;
    int a=snprintf(db,40,"%s.%06ldZ",prefix,ts.tv_nsec/1000L);
    int b=1;
    if(public_text) {
        if(ts.tv_nsec==0)b=snprintf(public_text,40,"%sZ",prefix);
        else if(ts.tv_nsec%1000000L==0)b=snprintf(public_text,40,"%s.%03ldZ",prefix,ts.tv_nsec/1000000L);
        else if(ts.tv_nsec%1000L==0)b=snprintf(public_text,40,"%s.%06ldZ",prefix,ts.tv_nsec/1000L);
        else b=snprintf(public_text,40,"%s.%09ldZ",prefix,ts.tv_nsec);
    }
    return a>0&&a<40&&b>0&&b<40;
}
static const char *create_detail(vr_desktop_result value) {
    switch(value) {
    case VR_DESKTOP_PAYLOAD_TOO_LARGE:return "payload too large: desktop grant payload too large";
    case VR_DESKTOP_RESOURCE_LENGTH:return "invalid input: desktop resource_id length invalid";
    case VR_DESKTOP_UNSUPPORTED_TYPE:return "invalid input: unsupported desktop type";
    case VR_DESKTOP_INVALID_UUID:return "invalid input: desktop resource_id must be a UUID";
    case VR_DESKTOP_INVALID_PAYLOAD:return "invalid input: invalid desktop grant payload";
    default:return internal;
    }
}
unsigned vr_desktop_grants_issue(vr_db_pool *db,const char *secret,
    const vr_desktop_grants_gate *gate,const vr_desktop_span *cookies,size_t n,
    vr_desktop_span body,vr_desktop_grants_reply *reply) {
    if(!reply)return 500U;
    vr_desktop_grants_reply_clear(reply);
    char owner[65]={0},token[44]={0},hash[65]={0},id[37]={0},expiry[40]={0};
    vr_db_result *row=NULL;vr_error err;vr_error_clear(&err);
    unsigned status=500U;const char *detail=internal;
    if(!gate_valid(gate,false)||!authenticate(db,secret,cookies,n,owner)){
        status=401U;detail=disabled;goto done;
    }
    vr_desktop_request request;
    vr_desktop_result parsed=vr_desktop_create_parse(body,&request);
    if(parsed!=VR_DESKTOP_OK){
        status=parsed==VR_DESKTOP_PAYLOAD_TOO_LARGE?413U:
               parsed==VR_DESKTOP_INTERNAL?500U:400U;
        detail=create_detail(parsed);goto done;
    }
    const char *kind=vr_desktop_kind_name(request.kind);
    if(!kind||!clock_text(VR_DESKTOP_GRANT_TTL,expiry,reply->expires_at))goto done;
    status=502U;detail="upstream temporarily unavailable";
    for(unsigned i=0;i<3U;i++){
        if(!vr_desktop_token_generate(token)||!vr_desktop_hash((vr_desktop_span){token,43U},hash)||!uuid4(id)){
            status=500U;detail=internal;break;
        }
        const char *params[]={id,hash,owner,kind,request.resource,expiry};
        if(!vr_db_query_params(db,
            "INSERT INTO desktop_access_grants(id,token_hash,subject,scope_json,status,expires_at) "
            "VALUES($1::uuid,$2,$3::text,jsonb_build_object('desktop_type',$4::text,'resource_id',$5::text,"
            "'session_fingerprint',$3::text,'reconnect_limit',8,'reconnect_count',0),'active',$6::timestamptz) "
            "ON CONFLICT(token_hash) DO NOTHING",6,params,&row,&err)){
            status=500U;detail=internal;break;
        }
        unsigned long affected=0;
        bool ok=vr_db_result_affected_rows(row,&affected);vr_db_result_free(row);row=NULL;
        if(!ok||affected>1UL){status=500U;detail=internal;break;}
        if(affected==1UL){
            memcpy(reply->token,token,sizeof(reply->token));
            memcpy(reply->desktop_type,kind,strlen(kind)+1U);
            memcpy(reply->resource_id,request.resource,sizeof(reply->resource_id));
            reply->reconnect_limit=VR_DESKTOP_GRANT_RECONNECT;
            status=200U;detail=NULL;break;
        }
        vr_crypto_clear(token,sizeof(token));vr_crypto_clear(hash,sizeof(hash));
    }
done:
    vr_db_result_free(row);vr_crypto_clear(owner,sizeof(owner));vr_crypto_clear(token,sizeof(token));
    vr_crypto_clear(hash,sizeof(hash));vr_crypto_clear(id,sizeof(id));vr_crypto_clear(expiry,sizeof(expiry));
    if(status!=200U)vr_desktop_grants_reply_clear(reply);
    return finish(reply,status,detail);
}
static vr_desktop_span col(vr_db_result *row,size_t index) {
    size_t n=0;const char *s=vr_db_result_value(row,0U,index,&n);return (vr_desktop_span){s,n};
}
static bool eq(vr_desktop_span s,const char *text) {
    return s.data&&s.length==strlen(text)&&memcmp(s.data,text,s.length)==0;
}
static const char *scope_detail(vr_desktop_result value) {
    switch(value){
    case VR_DESKTOP_PATH_FORBIDDEN:return "forbidden: desktop path is not authorized";
    case VR_DESKTOP_GRANT_REQUIRED:return "forbidden: desktop grant is required";
    case VR_DESKTOP_RESOURCE_INVALID:return "forbidden: desktop resource is invalid";
    case VR_DESKTOP_INTERNAL:return internal;
    default:return denied;
    }
}
unsigned vr_desktop_grants_authorize(vr_db_pool *db,const char *secret,
    const vr_desktop_grants_gate *gate,const vr_desktop_span *cookies,size_t n,
    const vr_desktop_grants_proxy_headers *headers,vr_desktop_grants_reply *reply) {
    if(!reply)return 500U;
    vr_desktop_grants_reply_clear(reply);
    char owner[65]={0},now[40]={0};vr_desktop_scope scope={0};
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL,*time_row=NULL,*update=NULL;
    vr_error err;vr_error_clear(&err);unsigned status=500U;const char *detail=internal;
    if(!gate_valid(gate,true)||!authenticate(db,secret,cookies,n,owner)){
        status=401U;detail=disabled;goto done;
    }
    /* Trusted proxy transport must prove singleton occurrence and absence.
     * Do not emulate Rust first-value selection for ambiguous injected headers. */
    if(!headers||headers->original_uri_count!=1U||headers->grant_count>1U||headers->resource_count>1U||
       (headers->grant_count==0U&&headers->grant.length)||(headers->resource_count==0U&&headers->resource.length)){
        status=403U;detail="forbidden: desktop path is not authorized";goto done;
    }
    vr_desktop_result parsed=vr_desktop_scope_parse(headers->original_uri,headers->grant,headers->resource,&scope);
    if(parsed!=VR_DESKTOP_OK){
        status=parsed==VR_DESKTOP_INTERNAL?500U:403U;detail=scope_detail(parsed);goto done;
    }
    const char *params[]={scope.token_hash};
    if(!vr_db_transaction_begin(db,&tx,&err))goto done;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&update,&err))goto done;
    vr_db_result_free(update);update=NULL;
    if(!vr_db_transaction_query(tx,
        "SELECT CASE WHEN octet_length(subject)<=65 THEN subject ELSE NULL END,"
        "CASE WHEN octet_length(scope_json::text)<=65536 THEN scope_json::text ELSE NULL END,"
        "CASE WHEN octet_length(status)<=16 THEN status ELSE NULL END FROM desktop_access_grants "
        "WHERE token_hash=$1 FOR UPDATE",1,params,&row,&err))goto done;
    if(vr_db_result_rows(row)!=1U){status=403U;detail=denied;goto done;}
    vr_desktop_span subject=col(row,0),state=col(row,2);
    if(!eq(state,"active")||!subject.data||subject.length!=64U||
       !vr_crypto_constant_time_equal((const unsigned char *)subject.data,(const unsigned char *)owner,64U)){
        status=403U;detail=denied;goto done;
    }
    /* Original evaluates Utc::now after acquiring and checking ownership of
     * the row; preserve that ordering even if the lock waited past expiry. */
    if(!clock_text(0U,now,NULL)||
       !vr_db_transaction_query(tx,
        "SELECT CASE WHEN expires_at IS NULL OR NOT isfinite(expires_at) THEN 'invalid' "
        "WHEN extract(year FROM expires_at AT TIME ZONE 'UTC')>262142 THEN 'invalid' "
        "WHEN expires_at<=$2::timestamptz THEN 'expired' ELSE 'active' END "
        "FROM desktop_access_grants WHERE token_hash=$1",2,(const char *const[]){scope.token_hash,now},&time_row,&err))goto done;
    if(vr_db_result_rows(time_row)!=1U||(!eq(col(time_row,0),"expired")&&!eq(col(time_row,0),"active")))goto done;
    int64_t next=-1;
    vr_desktop_fence f=vr_desktop_grant_fence(&scope,owner,true,subject,state,
                                             eq(col(time_row,0),"expired"),col(row,1),&next);
    if(f==VR_DESKTOP_FENCE_DENY){status=403U;detail=denied;goto done;}
    if(f==VR_DESKTOP_FENCE_EXPIRE||f==VR_DESKTOP_FENCE_REVOKE||f==VR_DESKTOP_FENCE_EXHAUSTED){
        const char *p[]={scope.token_hash,f==VR_DESKTOP_FENCE_EXPIRE?"expired":f==VR_DESKTOP_FENCE_REVOKE?"revoked":"consumed",
            f==VR_DESKTOP_FENCE_EXPIRE?"expired":f==VR_DESKTOP_FENCE_REVOKE?"invalid_scope":"reconnect_limit_reached"};
        if(!vr_db_transaction_query(tx,
            "UPDATE desktop_access_grants SET status=$2,last_error=$3,updated_at=now() WHERE token_hash=$1",
            3,p,&update,&err))goto done;
        status=403U;detail=denied;
    }else if(f==VR_DESKTOP_FENCE_STATIC){status=204U;detail=NULL;}
    else if(f==VR_DESKTOP_FENCE_CONSUME_ACTIVE||f==VR_DESKTOP_FENCE_CONSUME_FINAL){
        char count[32];int written=snprintf(count,sizeof(count),"%" PRId64,next);
        if(written<0||(size_t)written>=sizeof(count))goto done;
        const char *p[]={scope.token_hash,count,f==VR_DESKTOP_FENCE_CONSUME_FINAL?"consumed":"active"};
        if(!vr_db_transaction_query(tx,
            "UPDATE desktop_access_grants SET scope_json=jsonb_set(scope_json,'{reconnect_count}',to_jsonb($2::bigint)),"
            "status=$3,consumed_at=now(),updated_at=now() WHERE token_hash=$1",3,p,&update,&err))goto done;
        status=204U;detail=NULL;
    }else goto done;
    if(update){unsigned long affected=0;if(!vr_db_result_affected_rows(update,&affected)||affected!=1UL){
        status=500U;detail=internal;goto done;
    }}
    if(!vr_db_transaction_commit(tx,&err)){status=500U;detail=internal;}tx=NULL;
done:
    vr_db_result_free(row);vr_db_result_free(time_row);vr_db_result_free(update);
    if(tx)vr_db_transaction_rollback(tx);
    vr_crypto_clear(&scope,sizeof(scope));vr_crypto_clear(owner,sizeof(owner));vr_crypto_clear(now,sizeof(now));
    return finish(reply,status,detail);
}
