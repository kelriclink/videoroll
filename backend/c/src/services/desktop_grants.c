#define _POSIX_C_SOURCE 200809L
#include "videoroll/desktop_grants.h"
#include "videoroll/auth.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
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

/* B172 private raw listener request. No constructor, registrar or caller
 * exists. Independent authority remains false even in manually opted builds.
 * Its eventual sole owner must prove exact raw bytes/header framing, proxy
 * identity+overwrite, one request lifecycle and off-loop DB execution. */
struct vr_desktop_listener_request {
    vr_db_pool *db;
    const char *legacy_secret; /* immutable config owned by trusted listener */
    vr_desktop_span method,target;
    const vr_desktop_span *cookies;
    size_t cookie_count;
    vr_desktop_grants_proxy_headers proxy;
    bool raw_valid,ordered_headers,private_proxy,no_body,consumed;
};
static bool listener_authority(void){return false;}
static bool live_listener(const vr_desktop_listener_request *r,bool proxy){
    return listener_authority()&&r&&r->raw_valid&&r->ordered_headers&&
        (!proxy||r->private_proxy);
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
    return gate_valid(gate,false)?vr_desktop_grants_v1_preflight(db,secret,cookies,n):401U;
}
unsigned vr_desktop_grants_v1_preflight(vr_db_pool *db,const char *secret,
    const vr_desktop_span *cookies,size_t n) {
    char owner[65]={0};
    bool ok=authenticate(db,secret,cookies,n,owner);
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
static unsigned issue_core(vr_db_pool *db,const char *secret,
    bool admitted,
    const vr_desktop_span *cookies,size_t n,vr_desktop_span body,
    bool (*permit)(void *),void *permit_context,const char *marker,vr_desktop_grants_reply *reply) {
    if(!reply)return 500U;
    vr_desktop_grants_reply_clear(reply);
    char owner[65]={0},token[44]={0},hash[65]={0},id[37]={0},expiry[40]={0};
    vr_db_result *row=NULL;vr_db_transaction *tx=NULL;vr_error err;vr_error_clear(&err);
    unsigned status=500U;const char *detail=internal;
    if(!admitted||!authenticate(db,secret,cookies,n,owner)){
        status=401U;detail=disabled;goto done;
    }
    if(permit&&!permit(permit_context)){status=503U;detail="desktop request interrupted";goto done;}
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
        if(permit&&!permit(permit_context)){status=503U;detail="desktop request interrupted";break;}
        static const char insert[]=
            "INSERT INTO desktop_access_grants(id,token_hash,subject,scope_json,status,expires_at) "
            "VALUES($1::uuid,$2,$3::text,jsonb_build_object('desktop_type',$4::text,'resource_id',$5::text,"
            "'session_fingerprint',$3::text,'reconnect_limit',8,'reconnect_count',0),'active',$6::timestamptz) "
            "ON CONFLICT(token_hash) DO NOTHING";
        /* The generated fixture marker is row-locked by the same DB session
         * as the business INSERT, not merely checked by an earlier read. */
        if(marker){
            if(!vr_db_transaction_begin(db,&tx,&err)||
               !vr_db_transaction_query(tx,"SELECT marker FROM public.desktop_b93_test_guard WHERE marker=$1 FOR SHARE",
                 1,(const char *const[]){marker},&row,&err)||vr_db_result_rows(row)!=1U){
                status=503U;detail="desktop request interrupted";break;
            }
            vr_db_result_free(row);row=NULL;
            if(!permit(permit_context)){status=503U;detail="desktop request interrupted";break;}
        }
        if(!(tx?vr_db_transaction_query(tx,insert,6,params,&row,&err):
                 vr_db_query_params(db,insert,6,params,&row,&err))){
            status=500U;detail=internal;break;
        }
        unsigned long affected=0;
        bool ok=vr_db_result_affected_rows(row,&affected);vr_db_result_free(row);row=NULL;
        if(!ok||affected>1UL){status=500U;detail=internal;break;}
        if(tx){
            if(!permit(permit_context)){status=503U;detail="desktop request interrupted";break;}
            bool committed=vr_db_transaction_commit(tx,&err);tx=NULL;
            if(!committed){status=500U;detail=internal;break;}
            /* Commit is already durable; failed delivery requalification
             * cannot imply rollback or another token attempt. */
            if(!permit(permit_context)){status=503U;detail="desktop request interrupted";break;}
        }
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
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);vr_crypto_clear(owner,sizeof(owner));vr_crypto_clear(token,sizeof(token));
    vr_crypto_clear(hash,sizeof(hash));vr_crypto_clear(id,sizeof(id));vr_crypto_clear(expiry,sizeof(expiry));
    if(status!=200U)vr_desktop_grants_reply_clear(reply);
    return finish(reply,status,detail);
}
unsigned vr_desktop_grants_issue(vr_db_pool *db,const char *secret,
    const vr_desktop_grants_gate *gate,const vr_desktop_span *cookies,size_t n,
    vr_desktop_span body,vr_desktop_grants_reply *reply) {
    return issue_core(db,secret,gate_valid(gate,false),cookies,n,body,NULL,NULL,NULL,reply);
}
unsigned vr_desktop_grants_v1_issue(vr_db_pool *db,const char *secret,
    const vr_desktop_span *cookies,size_t n,vr_desktop_span body,
    vr_desktop_grants_reply *reply) {
    return issue_core(db,secret,true,cookies,n,body,NULL,NULL,NULL,reply);
}
unsigned vr_desktop_grants_issue_guarded(vr_db_pool *db,const char *secret,
    const vr_desktop_grants_gate *gate,const vr_desktop_span *cookies,size_t n,vr_desktop_span body,
    bool (*permit)(void *),void *context,const char *marker,vr_desktop_grants_reply *reply){
    if(!reply)return 500U;
    if(!gate_valid(gate,false)||!permit||!marker||strlen(marker)!=32U||strspn(marker,"0123456789abcdef")!=32U||!permit(context)){
        vr_desktop_grants_reply_clear(reply);return finish(reply,503U,"desktop request interrupted");
    }
    return issue_core(db,secret,true,cookies,n,body,permit,context,marker,reply);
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
static unsigned authorize_core(vr_db_pool *db,const char *secret,
    bool admitted,
    const vr_desktop_span *cookies,size_t n,const vr_desktop_grants_proxy_headers *headers,
    bool (*permit)(void *),void *permit_context,const char *marker,vr_desktop_grants_reply *reply) {
    if(!reply)return 500U;
    vr_desktop_grants_reply_clear(reply);
    char owner[65]={0},now[40]={0};vr_desktop_scope scope={0};
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL,*time_row=NULL,*update=NULL;
    vr_error err;vr_error_clear(&err);unsigned status=500U;const char *detail=internal;
    if(!admitted||!authenticate(db,secret,cookies,n,owner)){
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
    if(permit&&!permit(permit_context)){status=503U;detail="desktop request interrupted";goto done;}
    const char *params[]={scope.token_hash};
    if(!vr_db_transaction_begin(db,&tx,&err))goto done;
    if(marker){
        if(!vr_db_transaction_query(tx,"SELECT marker FROM public.desktop_b93_test_guard WHERE marker=$1 FOR SHARE",
              1,(const char *const[]){marker},&update,&err)||vr_db_result_rows(update)!=1U||
           !permit(permit_context)){status=503U;detail="desktop request interrupted";goto done;}
        vr_db_result_free(update);update=NULL;
    }
    if(!vr_db_transaction_query(tx,marker?"SET LOCAL statement_timeout='3000ms'":"SET LOCAL statement_timeout='5000ms'",0,NULL,&update,&err))goto done;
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
    if(permit&&!permit(permit_context)){status=503U;detail="desktop request interrupted";goto done;}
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
    if(permit&&!permit(permit_context)){status=503U;detail="desktop request interrupted";goto done;}
    if(!vr_db_transaction_commit(tx,&err)){status=500U;detail=internal;}
    else if(permit&&!permit(permit_context)){status=503U;detail="desktop request interrupted";}
    tx=NULL;
done:
    vr_db_result_free(row);vr_db_result_free(time_row);vr_db_result_free(update);
    if(tx)vr_db_transaction_rollback(tx);
    vr_crypto_clear(&scope,sizeof(scope));vr_crypto_clear(owner,sizeof(owner));vr_crypto_clear(now,sizeof(now));
    return finish(reply,status,detail);
}

unsigned vr_desktop_grants_authorize(vr_db_pool *db,const char *secret,
    const vr_desktop_grants_gate *gate,const vr_desktop_span *cookies,size_t n,
    const vr_desktop_grants_proxy_headers *headers,vr_desktop_grants_reply *reply) {
    return authorize_core(db,secret,gate_valid(gate,true),cookies,n,headers,NULL,NULL,NULL,reply);
}

unsigned vr_desktop_grants_v1_authorize(vr_db_pool *db,const char *secret,
    const vr_desktop_span *cookies,size_t n,const vr_desktop_grants_proxy_headers *headers,
    vr_desktop_grants_reply *reply) {
    return authorize_core(db,secret,true,cookies,n,headers,NULL,NULL,NULL,reply);
}

unsigned vr_desktop_grants_authorize_guarded(vr_db_pool *db,const char *secret,
    const vr_desktop_grants_gate *gate,const vr_desktop_span *cookies,size_t n,
    const vr_desktop_grants_proxy_headers *headers,bool (*permit)(void *),void *context,
    const char *marker,vr_desktop_grants_reply *reply) {
    if(!reply)return 500U;
    if(!gate_valid(gate,true)||!permit||!marker||strlen(marker)!=32U||
       strspn(marker,"0123456789abcdef")!=32U||!permit(context)){
        vr_desktop_grants_reply_clear(reply);return finish(reply,503U,"desktop request interrupted");
    }
    return authorize_core(db,secret,true,cookies,n,headers,permit,context,marker,reply);
}

/* The future trusted listener owns this ticket from header admission to
 * frame completion or abort; no socket or worker registration in B172. */
#define LISTENER_COOKIE_BYTES 32768U
#define LISTENER_COOKIE_COUNT 128U
struct vr_desktop_listener_ticket {
    vr_desktop_listener_request proof;
    vr_desktop_span cookies[LISTENER_COOKIE_COUNT];
    char cookie_bytes[LISTENER_COOKIE_BYTES],secret[SECRET_LIMIT+1U];
    unsigned char body[VR_DESKTOP_GRANT_BODY_MAX];
    size_t received;
    int64_t deadline;
};
static bool listener_active(int64_t deadline,const atomic_bool *cancel){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return false;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000<deadline&&
        (!cancel||!atomic_load(cancel));
}
static bool listener_empty(const vr_desktop_listener_reply *r){
    return r&&!r->handled&&!r->json&&!r->length&&!r->effect_attempted;
}
void vr_desktop_listener_reply_clear(vr_desktop_listener_reply *r){
    if(!r)return;
    if(r->json){vr_crypto_clear(r->json,r->length);free(r->json);}
    *r=(vr_desktop_listener_reply){0};
}
static unsigned listener_reply(vr_desktop_listener_reply *r,unsigned status,
    const char *detail,const vr_desktop_grants_reply *grant,bool effect){
    if(!listener_empty(r))return 409U;
    r->handled=true;r->status=status;r->effect_attempted=effect;
    if(status==204U)return status;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;
    bool ok=o!=NULL;
    if(ok&&grant&&status==200U){
        ok=yyjson_mut_obj_add_strcpy(d,o,"token",grant->token)&&
            yyjson_mut_obj_add_strcpy(d,o,"desktop_type",grant->desktop_type)&&
            yyjson_mut_obj_add_strcpy(d,o,"resource_id",grant->resource_id)&&
            yyjson_mut_obj_add_strcpy(d,o,"expires_at",grant->expires_at)&&
            yyjson_mut_obj_add_uint(d,o,"reconnect_limit",grant->reconnect_limit);
    }else if(ok){
        ok=yyjson_mut_obj_add_strcpy(d,o,"detail",detail?detail:internal);
    }
    if(ok){yyjson_mut_doc_set_root(d,o);r->json=yyjson_mut_write(d,0,&r->length);}
    yyjson_mut_doc_free(d);
    /* A failed post-commit receipt is not a rollback or permission to retry. */
    if(!r->json){r->length=0;r->status=500U;}
    return r->status;
}
void vr_desktop_listener_abort(vr_desktop_listener_ticket **owned){
    if(!owned||!*owned)return;
    vr_desktop_listener_ticket *t=*owned;*owned=NULL;
    vr_crypto_clear(t,sizeof(*t));free(t);
}
static bool listener_headers_bounded(const vr_desktop_listener_request *r){
    if(!r->cookies||r->cookie_count>LISTENER_COOKIE_COUNT)return false;
    size_t total=0;
    for(size_t i=0;i<r->cookie_count;i++){
        vr_desktop_span s=r->cookies[i];
        if(!s.data||s.length>LISTENER_COOKIE_BYTES-total)return false;
        total+=s.length;
    }
    return true;
}
static bool copy_listener(vr_desktop_listener_ticket *t,const vr_desktop_listener_request *r){
    if(!r->db||!r->legacy_secret||!listener_headers_bounded(r))return false;
    size_t k=strnlen(r->legacy_secret,SECRET_LIMIT+1U);
    if(!k||k>SECRET_LIMIT)return false;
    memcpy(t->secret,r->legacy_secret,k+1U);
    size_t at=0;
    for(size_t i=0;i<r->cookie_count;i++){
        vr_desktop_span s=r->cookies[i];
        if(!s.data||s.length>LISTENER_COOKIE_BYTES-at)return false;
        memcpy(t->cookie_bytes+at,s.data,s.length);
        t->cookies[i]=(vr_desktop_span){t->cookie_bytes+at,s.length};
        at+=s.length;
    }
    /* Snapshot exact header order and bytes, not a normalized reconstructed
     * cookie. Config epoch/lifetime is an opaque listener qualification. */
    t->proof.db=r->db;t->proof.legacy_secret=t->secret;
    t->proof.cookies=t->cookies;t->proof.cookie_count=r->cookie_count;
    t->proof.raw_valid=true;t->proof.ordered_headers=true;t->proof.consumed=true;
    return true;
}
unsigned vr_desktop_listener_begin(vr_desktop_listener_request *r,int64_t deadline,
    const atomic_bool *cancel,vr_desktop_listener_ticket **out,vr_desktop_listener_reply *reply){
    if(!out||*out||!listener_empty(reply))return 409U;
    if(!live_listener(r,false))return listener_reply(reply,501U,"desktop listener not qualified",NULL,false);
    if(r->consumed)return listener_reply(reply,409U,"conflict: desktop request already consumed",NULL,false);
    r->consumed=true;
    if(!eq(r->method,"POST")||!eq(r->target,"/api/v1/desktop/grants"))
        return listener_reply(reply,404U,"resource not found: unsupported route",NULL,false);
    if(!listener_active(deadline,cancel))
        return listener_reply(reply,503U,"desktop request interrupted",NULL,false);
    vr_desktop_listener_ticket *t=calloc(1,sizeof(*t));
    if(!t)return listener_reply(reply,500U,internal,NULL,false);
    t->deadline=deadline;
    char owner[65]={0};
    bool auth=copy_listener(t,r)&&authenticate(t->proof.db,t->secret,t->cookies,t->proof.cookie_count,owner);
    vr_crypto_clear(owner,sizeof(owner));
    if(!auth){vr_desktop_listener_abort(&t);return listener_reply(reply,401U,disabled,NULL,false);}
    if(!listener_active(deadline,cancel)){vr_desktop_listener_abort(&t);return listener_reply(reply,503U,"desktop request interrupted",NULL,false);}
    *out=t;return 100U; /* internal admission sentinel, NOT HTTP 100 Continue */
}
unsigned vr_desktop_listener_feed(vr_desktop_listener_ticket **owned,const void *bytes,
    size_t n,const atomic_bool *cancel,vr_desktop_listener_reply *reply){
    if(!owned||!*owned||!listener_empty(reply))return 409U;
    vr_desktop_listener_ticket *t=*owned;
    if(!live_listener(&t->proof,false)||!listener_active(t->deadline,cancel)){
        vr_desktop_listener_abort(owned);return listener_reply(reply,503U,"desktop request interrupted",NULL,false);
    }
    if(n>VR_DESKTOP_GRANT_BODY_MAX-t->received||(n&&!bytes)){
        vr_desktop_listener_abort(owned);
        return listener_reply(reply,413U,create_detail(VR_DESKTOP_PAYLOAD_TOO_LARGE),NULL,false);
    }
    if(n)memcpy(t->body+t->received,bytes,n);
    t->received+=n;return 100U;
}
unsigned vr_desktop_listener_finish(vr_desktop_listener_ticket **owned,bool complete_frame,
    const atomic_bool *cancel,vr_desktop_listener_reply *reply){
    if(!owned||!*owned||!listener_empty(reply))return 409U;
    vr_desktop_listener_ticket *t=*owned;
    if(!live_listener(&t->proof,false)||!listener_active(t->deadline,cancel)){
        vr_desktop_listener_abort(owned);return listener_reply(reply,503U,"desktop request interrupted",NULL,false);
    }
    if(!complete_frame){
        vr_desktop_listener_abort(owned);
        return listener_reply(reply,413U,create_detail(VR_DESKTOP_PAYLOAD_TOO_LARGE),NULL,false);
    }
    /* One attempt, reauth at issue_core before typed body parsing. Even an
     * ambiguous insert or receipt allocation failure consumes the ticket. */
    *owned=NULL;
    vr_desktop_grants_reply grant={0};
    unsigned status=issue_core(t->proof.db,t->secret,live_listener(&t->proof,false),t->cookies,t->proof.cookie_count,
        (vr_desktop_span){(const char *)t->body,t->received},NULL,NULL,NULL,&grant);
    unsigned result=listener_reply(reply,status,grant.detail,&grant,true);
    vr_desktop_grants_reply_clear(&grant);vr_desktop_listener_abort(&t);
    return result;
}
unsigned vr_desktop_listener_authorize(vr_desktop_listener_request *r,int64_t deadline,
    const atomic_bool *cancel,vr_desktop_listener_reply *reply){
    if(!listener_empty(reply))return 409U;
    if(!live_listener(r,true))return listener_reply(reply,501U,"desktop proxy listener not qualified",NULL,false);
    if(r->consumed)return listener_reply(reply,409U,"conflict: desktop request already consumed",NULL,false);
    r->consumed=true;
    if(!eq(r->method,"GET")||(!eq(r->target,"/desktop/authorize")&&!eq(r->target,"/api/v1/desktop/authorize")))
        return listener_reply(reply,404U,"resource not found: unsupported route",NULL,false);
    if(!r->no_body||!listener_active(deadline,cancel)||!listener_headers_bounded(r)||
       r->proxy.original_uri.length>VR_DESKTOP_GRANT_URI_MAX||r->proxy.grant.length>VR_DESKTOP_GRANT_URI_MAX||
       r->proxy.resource.length>VR_DESKTOP_GRANT_URI_MAX)
        return listener_reply(reply,503U,"desktop proxy request not qualified",NULL,false);
    /* Exact proxy scope only, cookie auth precedes policy and row-lock.
     * The 403 may durably revoke/expire/exhaust and 204 may consume one
     * reconnect; never retry a handled authorization on delivery failure. */
    vr_desktop_grants_reply grant={0};
    unsigned status=authorize_core(r->db,r->legacy_secret,live_listener(r,true),r->cookies,r->cookie_count,&r->proxy,NULL,NULL,NULL,&grant);
    unsigned result=listener_reply(reply,status,grant.detail,NULL,true);
    vr_desktop_grants_reply_clear(&grant);return result;
}
