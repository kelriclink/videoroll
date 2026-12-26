#define _POSIX_C_SOURCE 200809L
#include "videoroll/v2_render_enrollment_draft.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "render_enrollment_crypto_private.h"
#include <yyjson.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAME_CAP (2U*1024U*1024U)
#define RESPONSE_CAP 2048U
struct vr_v2_render_enrollment_owner {
    vr_db_pool *db;
    const atomic_bool *cancel;
    const char *frame;
    size_t frame_len;
    unsigned char frame_sha256[32];
    pthread_t thread;
    pid_t pid;
    bool protected_ingress,private_db,sole_client,frame_owned,immutable_frame;
    char database[64],role[64],system_id[32],marker[65];
    char id[37],token[69],hash[65],label[129],stored_label[129],app_expiry[40],db_expiry[40];
    size_t label_len;
    atomic_bool consumed,tainted,attempted,acknowledged;
};
/* No owner mint and no authority even when the source target is selected.
 * Never read a request, DB, clock or random source before this authority. */
static bool authority(const vr_v2_render_enrollment_owner *o){(void)o;return false;}
static bool private_name(const char s[64]){
    size_t n=strnlen(s,64U);
    if(n<9U||n>=64U||memcmp(s,"vr_b243_",8U))return false;
    for(size_t i=0;i<n;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",s[i]))return false;
    return true;
}
static bool bound(vr_v2_render_enrollment_owner *o,vr_db_pool *db,const atomic_bool *cancel){
    if(!authority(o)||!db||o->db!=db||!cancel||o->cancel!=cancel||atomic_load(cancel)||
       atomic_load(&o->tainted)||o->pid!=getpid()||!pthread_equal(o->thread,pthread_self())||
       !o->protected_ingress||!o->private_db||!o->sole_client||!o->frame_owned||!o->immutable_frame||
       !o->frame||!o->frame_len||o->frame_len>FRAME_CAP||
       !private_name(o->database)||!private_name(o->role)||!o->system_id[0]||
       !memchr(o->system_id,0,sizeof(o->system_id))||strnlen(o->marker,sizeof(o->marker))!=64U)return false;
    for(size_t i=0;o->system_id[i];i++)if(!strchr("0123456789",o->system_id[i]))return false;
    for(size_t i=0;i<64U;i++)if(!strchr("0123456789abcdef",o->marker[i]))return false;
    return true;
}
static bool shape(vr_db_result *r,size_t rows,size_t cols){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==rows&&vr_db_result_columns(r)==cols;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e)&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND;
    vr_db_result_free(r);return ok;
}
static bool truth(vr_db_transaction *tx,const char *sql,int count,const char *const *params,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,count,params,&r,e)&&shape(r,1,1);
    const char *v=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");
    vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,vr_v2_render_enrollment_owner *o,vr_db_pool *db,const atomic_bool *cancel,vr_error *e){
    if(!bound(o,db,cancel))return false;
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,"SELECT pg_catalog.pg_stat_clear_snapshot()",0,NULL,&r,e)&&shape(r,1,1);
    vr_db_result_free(r);
    return ok&&truth(tx,"SELECT current_database()=$1::text AND current_user=$2::text AND session_user=$2::text"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND (SELECT system_identifier::text FROM pg_catalog.pg_control_system())=$3::text"
        " AND EXISTS(SELECT 1 FROM public.app_settings WHERE key='b243.synthetic.enrollment' AND value_json=to_jsonb($4::text))"
        " AND (SELECT count(*) FROM pg_catalog.pg_stat_activity WHERE backend_type='client backend')=1"
        " AND EXISTS(SELECT 1 FROM pg_catalog.pg_stat_activity WHERE pid=pg_catalog.pg_backend_pid() AND backend_type='client backend'"
        " AND datname=current_database() AND usename=current_user)",4,
        (const char *const[]){o->database,o->role,o->system_id,o->marker},e)&&bound(o,db,cancel);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_v2_render_enrollment_owner *o,const atomic_bool *cancel,bool readonly,vr_error *e){
    return bound(o,db,cancel)&&vr_db_transaction_begin(db,tx,e)&&
        command(*tx,readonly?"SET TRANSACTION READ ONLY":"SET TRANSACTION READ WRITE",e)&&
        command(*tx,"SET LOCAL statement_timeout='3s'",e)&&command(*tx,"SET LOCAL lock_timeout='250ms'",e)&&
        command(*tx,"SET LOCAL search_path=pg_catalog,public",e)&&identity(*tx,o,db,cancel,e);
}
static bool commit(vr_db_transaction **tx,vr_v2_render_enrollment_owner *o,vr_error *e){
    bool ok=vr_db_transaction_commit(*tx,e);*tx=NULL;if(!ok)atomic_store(&o->tainted,true);return ok;
}
static void rollback(vr_db_transaction *tx,vr_v2_render_enrollment_owner *o){
    if(tx){vr_db_transaction_rollback(tx);atomic_store(&o->tainted,true);} /* void rollback does not prove no effect */
}
static void clear_secret(vr_v2_render_enrollment_owner *o){
    vr_crypto_clear(o->token,sizeof(o->token));vr_crypto_clear(o->hash,sizeof(o->hash));
}
void vr_v2_render_enrollment_result_clear(vr_v2_enrollment_result *out){
    if(!out)return;
    if(out->body){vr_crypto_clear(out->body,out->length);free(out->body);}
    *out=(vr_v2_enrollment_result){0};
}
/* Hold unsupported/raw extractor shapes rather than inventing Axum 422
 * text. Known duplicate typed fields cannot silently become last-wins.
 * Rust String defaults only on missing; null is not a default. */
static bool depth(const char *p,size_t n){
    unsigned d=0;bool quoted=false,escaped=false;
    for(size_t i=0;i<n;i++){
        char c=p[i];
        if(quoted){if(escaped)escaped=false;else if(c=='\\')escaped=true;else if(c=='"')quoted=false;continue;}
        if(c=='"')quoted=true;
        else if(c=='{'||c=='['){if(++d>127U)return false;}
        else if(c=='}'||c==']'){if(!d)return false;--d;}
    }
    return !d&&!quoted&&!escaped;
}
typedef enum {REQUEST_HELD,REQUEST_INVALID,REQUEST_READY} request_state;
static request_state request(vr_v2_render_enrollment_owner *o,vr_db_pool *db,const atomic_bool *cancel,int64_t *ttl,vr_error *e){
    vr_json_document *doc=NULL;request_state state=REQUEST_HELD;
    const char *label="";size_t n=0,start=0,trim=0;*ttl=30;
    char *copy=NULL;unsigned char digest[32],pinned[32];size_t frame_len=0;const char *frame=NULL;
    if(!bound(o,db,cancel))goto done;
    frame=o->frame;frame_len=o->frame_len;memcpy(pinned,o->frame_sha256,sizeof(pinned));
    copy=malloc(frame_len);if(!copy)goto done;
    /* Future issuer pins decoded request frame and SHA. Parse only the
     * owned copy proven byte-identical, never the borrowed owner pointer. */
    memcpy(copy,frame,frame_len);
    if(!vr_crypto_sha256((const unsigned char *)copy,frame_len,digest)||memcmp(digest,pinned,sizeof(digest))||
       !bound(o,db,cancel)||frame!=o->frame||frame_len!=o->frame_len||memcmp(pinned,o->frame_sha256,sizeof(pinned))||!depth(copy,frame_len)||
       !vr_json_parse(copy,frame_len,FRAME_CAP,&doc,e)||!vr_json_root_is_object(doc)||
       vr_json_object_key_count(doc,"label")>1||vr_json_object_key_count(doc,"ttl_minutes")>1)goto done;
    if(vr_json_object_has(doc,"label")&&!vr_json_object_string(doc,"label",&label,&n))goto done;
    if(vr_json_object_has(doc,"ttl_minutes")&&!vr_json_object_i64(doc,"ttl_minutes",ttl))goto done;
    /* Raw -0 can be f64 in serde while a JSON C integer reader sees 0.
     * Hold every typed zero until raw subtype parity is qualified. */
    if(*ttl==0||!bound(o,db,cancel))goto done;
    if(n>128U||*ttl<5||*ttl>1440){state=REQUEST_INVALID;goto done;}
    if(memchr(label,0,n)||!vr_management_trim_unicode_space(label,n,&start,&trim)||start>n||trim>n-start)goto done;
    memcpy(o->label,label,n);o->label[n]=0;o->label_len=n;
    memcpy(o->stored_label,label+start,trim);o->stored_label[trim]=0;state=REQUEST_READY;
done:
    vr_json_document_free(doc);if(copy){vr_crypto_clear(copy,frame_len);free(copy);}
    vr_crypto_clear(digest,sizeof(digest));vr_crypto_clear(pinned,sizeof(pinned));return state;
}
/* Original expires_at is application Utc::now()+minutes, NOT PostgreSQL
 * transaction now. SQLx sends microseconds; the original response retains
 * Chrono AutoSi precision up to nanoseconds. Qualify UTC years 2000..9999. */
static bool expiry(vr_v2_render_enrollment_owner *o,int64_t ttl){
    struct timespec now;
    if(clock_gettime(CLOCK_REALTIME,&now)||now.tv_nsec<0||now.tv_nsec>=1000000000L)return false;
    if(now.tv_sec<(time_t)946684800||now.tv_sec>(time_t)(INT64_C(253402300799)-ttl*60))return false;
    time_t expires=(time_t)((int64_t)now.tv_sec+ttl*60);struct tm utc;
    if(!gmtime_r(&expires,&utc)||utc.tm_year<100||utc.tm_year>8099)return false;
    char base[24];int n=snprintf(base,sizeof(base),"%04d-%02d-%02dT%02d:%02d:%02d",
        utc.tm_year+1900,utc.tm_mon+1,utc.tm_mday,utc.tm_hour,utc.tm_min,utc.tm_sec);
    if(n!=19)return false;
    long ns=now.tv_nsec;int a;
    if(ns==0)a=snprintf(o->app_expiry,sizeof(o->app_expiry),"%sZ",base);
    else if(ns%1000000L==0)a=snprintf(o->app_expiry,sizeof(o->app_expiry),"%s.%03ldZ",base,ns/1000000L);
    else if(ns%1000L==0)a=snprintf(o->app_expiry,sizeof(o->app_expiry),"%s.%06ldZ",base,ns/1000L);
    else a=snprintf(o->app_expiry,sizeof(o->app_expiry),"%s.%09ldZ",base,ns);
    int b=snprintf(o->db_expiry,sizeof(o->db_expiry),"%s.%06ldZ",base,ns/1000L);
    return a>=20&&(size_t)a<sizeof(o->app_expiry)&&b==27;
}
static bool row_proof(vr_db_transaction *tx,const vr_v2_render_enrollment_owner *o,vr_error *e){
    return truth(tx,"SELECT EXISTS(SELECT 1 FROM public.render_worker_enrollments WHERE id=$1::uuid"
        " AND runtime_engine='rust-v2' AND token_hash=$2::text AND label=$3::text AND expires_at=$4::timestamptz"
        " AND status='active' AND consumed_at IS NULL AND worker_id IS NULL AND created_at IS NOT NULL)",4,
        (const char *const[]){o->id,o->hash,o->stored_label,o->db_expiry},e);
}
/* Isolated JSON encoder sees label only, never raw token. The secret is
 * placed in the final buffer only after ACK plus qualified readback. */
static bool response(vr_v2_render_enrollment_owner *o,char **out,size_t *length){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);char *label=NULL,*body=NULL;size_t label_len=0;bool ok=false;
    yyjson_mut_val *v=doc?yyjson_mut_strncpy(doc,o->label,o->label_len):NULL;
    if(!v)goto done;
    yyjson_mut_doc_set_root(doc,v);label=yyjson_mut_write(doc,0,&label_len);
    if(!label||!label_len||label_len>1024U)goto done;
    body=malloc(RESPONSE_CAP);if(!body)goto done;
    int n=snprintf(body,RESPONSE_CAP,"{\"id\":\"%s\",\"label\":%s,\"expires_at\":\"%s\",\"server_url\":\"/api\",\"token\":\"%s\"}",
        o->id,label,o->app_expiry,o->token);
    if(n<=0||n>=(int)RESPONSE_CAP)goto done;
    *out=body;*length=(size_t)n;body=NULL;ok=true;
done:
    if(body){vr_crypto_clear(body,RESPONSE_CAP);free(body);}
    free(label);yyjson_mut_doc_free(doc);return ok;
}
bool vr_v2_render_enrollment_create_draft(vr_v2_render_enrollment_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,vr_v2_enrollment_result *out,vr_error *e){
    if(!e)return false;
    if(!out||out->state!=VR_V2_ENROLLMENT_HELD||out->status||out->body||out->length||
       !bound(o,db,cancel)||atomic_load(&o->attempted)||atomic_load(&o->acknowledged)||
       o->id[0]||o->token[0]||o->hash[0]||o->app_expiry[0]||o->db_expiry[0]){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native render enrollment owner not qualified");return false;
    }
    bool unused=false;
    if(!atomic_compare_exchange_strong(&o->consumed,&unused,true)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native render enrollment already consumed");return false;
    }
    vr_error_clear(e);int64_t ttl=30;
    request_state req=request(o,db,cancel,&ttl,e);
    if(req==REQUEST_INVALID&&bound(o,db,cancel)){
        out->state=VR_V2_ENROLLMENT_REJECTED;out->status=400;
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"enrollment TTL or label invalid");return true;
    }
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *body=NULL;size_t bytes=0;bool ok=false;
    if(req!=REQUEST_READY||!begin(db,&tx,o,cancel,false,e)||!identity(tx,o,db,cancel,e))goto held;
    /* Rust generates token then id, then samples application time.
     * All three values remain owner-private; no actual invocation in this
     * source-only draft because authority is hard false. */
    if(!enrollment_token(true,o->token,o->hash,e)||!random_uuid_text(o->id,e)||!expiry(o,ttl)||
       !identity(tx,o,db,cancel,e))goto held;
    atomic_store(&o->attempted,true);out->state=VR_V2_ENROLLMENT_WRITE_UNKNOWN;
    if(!vr_db_transaction_query(tx,"INSERT INTO public.vr2_render_enrollments(id,token_hash,label,expires_at)"
        " VALUES($1::uuid,$2::text,$3::text,$4::timestamptz)",4,
        (const char *const[]){o->id,o->hash,o->stored_label,o->db_expiry},&r,e))goto held;
    unsigned long changed=0;
    if(!vr_db_result_affected_rows(r,&changed)||changed!=1UL||!row_proof(tx,o,e)||!identity(tx,o,db,cancel,e))goto held;
    vr_db_result_free(r);r=NULL;
    if(!commit(&tx,o,e))goto held;
    atomic_store(&o->acknowledged,true);out->state=VR_V2_ENROLLMENT_ACK_HELD;
    if(!begin(db,&tx,o,cancel,true,e)||!row_proof(tx,o,e)||!identity(tx,o,db,cancel,e)||!commit(&tx,o,e)||
       !bound(o,db,cancel)||!response(o,&body,&bytes)||!bound(o,db,cancel))goto held;
    out->state=VR_V2_ENROLLMENT_CREATED;out->status=201;out->body=body;out->length=bytes;body=NULL;
    clear_secret(o);vr_error_clear(e);ok=true;goto done;
held:
    if(atomic_load(&o->attempted))atomic_store(&o->tainted,true);
    else clear_secret(o);
    /* Never pass DB detail/parameters into the response or log. Retain
     * attempted secret/ID privately until owned reconciliation or explicit
     * secure destruction. An acknowledged but unread invitation is not retried. */
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"native render enrollment held; do not retry");
done:
    vr_db_result_free(r);if(body){vr_crypto_clear(body,bytes);free(body);}rollback(tx,o);return ok;
}
