#define _POSIX_C_SOURCE 200809L
#include "videoroll/v2_raw_asset_upload_draft.h"
#include "videoroll/native_raw_upload_storage_private.h"
#include "videoroll/crypto.h"
#include "asset_upload_ledger_private.h"
#include <pthread.h>
#include <unistd.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHUNK_CAP (1024U*1024U)
#define FRAME_CAP (1024U*1024U)
const char *vr_task_info_detail_projection_sql(void);
const char *vr_asset_info_detail_projection_sql(void);
struct vr_v2_raw_upload_owner {
    vr_db_pool *db;const atomic_bool *cancel;vr_native_raw_storage_owner *storage_owner;
    pthread_t thread;pid_t pid;
    char raw_method[8],raw_path[128],task[37],kind[32],extension[8];
    char database[64],role[64],system_id[32],marker[65];
    bool protected_authenticated,immutable_query,exact_decoded_query,owned_body_stream,sole_private_db;
    atomic_bool consumed;
};
struct vr_v2_raw_upload {
    vr_v2_raw_upload_owner *owner;vr_native_raw_storage *storage;
    const vr_v2_raw_chunk_receipt *active;
    vr_raw_upload_state state;
    char file_id[37],key[160],digest[65],retain[64];
    uint64_t sequence,bytes,cap;bool finish_attempted,db_attempted,db_ack,tainted;
};
struct vr_v2_raw_chunk_receipt {
    const vr_v2_raw_upload *upload;const vr_v2_raw_upload_owner *owner;const atomic_bool *cancel;
    uint64_t sequence;const unsigned char *body;size_t length;
    unsigned char sha[32];bool independently_owned,immutable_chunk,framed_complete,eof,body_error;
    atomic_bool consumed;
};
static vr_v2_raw_upload_owner *registered=NULL;
static vr_v2_raw_chunk_receipt *registered_receipt=NULL;
static bool enabled(void){return false;}
static bool uuid(const char *s){
    if(!s||strnlen(s,37U)!=36U)return false;
    for(size_t i=0;i<36U;i++){
        bool sep=i==8U||i==13U||i==18U||i==23U;
        if(sep?s[i]!='-':!strchr("0123456789abcdef",s[i]))return false;
    }return true;
}
static bool private_name(const char *s){
    size_t n=strnlen(s,64U);if(n<9U||n>=64U||memcmp(s,"vr_b251_",8U))return false;
    for(size_t i=0;i<n;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",s[i]))return false;
    return true;
}
static bool authority(vr_v2_raw_upload_owner *o,vr_db_pool *db,const atomic_bool *c){
    if(!enabled()||!o||o!=registered||!db||o->db!=db||!c||o->cancel!=c||atomic_load(c)||!o->storage_owner||
       o->pid!=getpid()||!pthread_equal(o->thread,pthread_self())||!o->protected_authenticated||
       !o->immutable_query||!o->exact_decoded_query||!o->owned_body_stream||!o->sole_private_db||
       !uuid(o->task)||!memchr(o->raw_method,0,sizeof(o->raw_method))||strcmp(o->raw_method,"POST")||
       !memchr(o->raw_path,0,sizeof(o->raw_path))||!memchr(o->kind,0,sizeof(o->kind))||!memchr(o->extension,0,sizeof(o->extension))||
       !private_name(o->database)||!private_name(o->role)||!o->system_id[0]||
       !memchr(o->system_id,0,sizeof(o->system_id))||strnlen(o->marker,sizeof(o->marker))!=64U)return false;
    for(size_t i=0;o->system_id[i];i++)if(!strchr("0123456789",o->system_id[i]))return false;
    for(size_t i=0;i<64U;i++)if(!strchr("0123456789abcdef",o->marker[i]))return false;
    char expected[128];int n=snprintf(expected,sizeof(expected),"/api/v2/tasks/%s/assets/upload",o->task);
    return n>0&&(size_t)n<sizeof(expected)&&!strcmp(o->raw_path,expected);
}
static bool active(vr_v2_raw_upload *u,const atomic_bool *c){
    return u&&!u->tainted&&authority(u->owner,u->owner->db,c)&&atomic_load(&u->owner->consumed);
}
static bool out_empty(const vr_raw_upload_result *o){return o&&o->state==VR_RAW_UPLOAD_HELD&&!o->status&&!o->body&&!o->length;}
static bool held(vr_v2_raw_upload *u,vr_raw_upload_result *out,vr_error *e){
    if(u){u->tainted=true;if(u->db_ack)u->state=VR_RAW_UPLOAD_ACK_HELD;else if(u->db_attempted)u->state=VR_RAW_UPLOAD_WRITE_UNKNOWN;else u->state=VR_RAW_UPLOAD_HELD;if(out)out->state=u->state;}
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"native raw asset upload held; retain exact owner, do not retry");return false;
}
static uint64_t allowed(const char *k,const char *x){
    if((!strcmp(k,"video_raw")||!strcmp(k,"video_final")||!strcmp(k,"video_dubbed"))&&
       (!strcmp(x,"mp4")||!strcmp(x,"webm")||!strcmp(x,"mkv")||!strcmp(x,"mov")))return UINT64_C(80)*1024U*1024U*1024U;
    if((!strcmp(k,"audio_wav")||!strcmp(k,"dubbing_audio"))&&
       (!strcmp(x,"wav")||!strcmp(x,"m4a")||!strcmp(x,"flac")))return UINT64_C(10)*1024U*1024U*1024U;
    if((!strcmp(k,"subtitle_srt")&&!strcmp(x,"srt"))||(!strcmp(k,"subtitle_ass")&&!strcmp(x,"ass"))||
       ((!strcmp(k,"segments_json")||!strcmp(k,"metadata_json")||!strcmp(k,"publish_result"))&&!strcmp(x,"json"))||
       (!strcmp(k,"log")&&!strcmp(x,"log")))return UINT64_C(64)*1024U*1024U;
    if(!strcmp(k,"cover_image")&&(!strcmp(x,"jpg")||!strcmp(x,"jpeg")||!strcmp(x,"png")))return UINT64_C(30)*1024U*1024U;
    return 0;
}
static bool shape(vr_db_result *r,size_t rows,size_t cols){return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==rows&&vr_db_result_columns(r)==cols;}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e)&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND;vr_db_result_free(r);return ok;
}
static bool truth(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&shape(r,1,1);
    const char *v=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,vr_v2_raw_upload *u,const atomic_bool *c,vr_error *e){
    if(!active(u,c))return false;vr_v2_raw_upload_owner *o=u->owner;
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,"SELECT pg_catalog.pg_stat_clear_snapshot()",0,NULL,&r,e)&&shape(r,1,1);vr_db_result_free(r);
    return ok&&truth(tx,"SELECT current_database()=$1::text AND current_user=$2::text AND session_user=$2::text"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND (SELECT system_identifier::text FROM pg_catalog.pg_control_system())=$3::text"
        " AND EXISTS(SELECT 1 FROM public.app_settings WHERE key='b251.synthetic.raw_upload' AND value_json=to_jsonb($4::text))"
        " AND (SELECT count(*) FROM pg_catalog.pg_stat_activity WHERE backend_type='client backend')=1"
        " AND EXISTS(SELECT 1 FROM pg_catalog.pg_stat_activity WHERE pid=pg_catalog.pg_backend_pid() AND backend_type='client backend'"
        " AND datname=current_database() AND usename=current_user)",4,
        (const char *const[]){o->database,o->role,o->system_id,o->marker},e)&&active(u,c);
}
static bool begin(vr_v2_raw_upload *u,vr_db_transaction **tx,const atomic_bool *c,bool readonly,vr_error *e){
    return active(u,c)&&vr_db_transaction_begin(u->owner->db,tx,e)&&
        command(*tx,readonly?"SET TRANSACTION READ ONLY":"SET TRANSACTION READ WRITE",e)&&
        command(*tx,"SET LOCAL statement_timeout='3s'",e)&&command(*tx,"SET LOCAL lock_timeout='250ms'",e)&&
        command(*tx,"SET LOCAL search_path=pg_catalog,public,pg_temp",e)&&identity(*tx,u,c,e);
}
static bool commit(vr_db_transaction **tx,vr_v2_raw_upload *u,vr_error *e){
    bool ok=vr_db_transaction_commit(*tx,e);*tx=NULL;if(!ok)u->tainted=true;return ok;
}
static void rollback(vr_db_transaction *tx,vr_v2_raw_upload *u){if(tx){vr_db_transaction_rollback(tx);u->tainted=true;}}
static bool copy(vr_db_result *r,size_t col,char *dst,size_t cap){
    size_t n=0;const char *v=vr_db_result_value(r,0,col,&n);if(!v||!n||n>=cap||memchr(v,0,n))return false;memcpy(dst,v,n);dst[n]=0;return true;
}
bool vr_v2_raw_upload_begin(vr_db_pool *db,vr_v2_raw_upload_owner *o,const atomic_bool *c,vr_v2_raw_upload **out,vr_raw_upload_result *result,vr_error *e){
    if(!e||!out||*out||!out_empty(result))return false;
    if(!authority(o,db,c))return held(NULL,result,e);
    bool unused=false;if(!atomic_compare_exchange_strong(&o->consumed,&unused,true))return held(NULL,result,e);
    uint64_t cap=allowed(o->kind,o->extension);
    if(!cap){result->state=VR_RAW_UPLOAD_REJECTED;result->status=400;vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"unsupported output kind/extension");return true;}
    vr_v2_raw_upload *u=calloc(1,sizeof(*u));if(!u)return held(NULL,result,e);
    u->owner=o;u->sequence=1;u->cap=cap;*out=u;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    if(!begin(u,&tx,c,true,e)||!vr_db_transaction_query(tx,vr_task_info_detail_projection_sql(),1,(const char *const[]){o->task},&r,e))goto fail;
    if(shape(r,0,2)){
        vr_db_result_free(r);r=NULL;
        if(!identity(tx,u,c,e)||!commit(&tx,u,e)||!active(u,c))goto fail;
        result->state=VR_RAW_UPLOAD_REJECTED;result->status=404;u->state=VR_RAW_UPLOAD_REJECTED;vr_error_set(e,VR_ERROR_NOT_FOUND,"task %s",o->task);return true;
    }
    if(!shape(r,1,2))goto fail;
    const char *severity=vr_db_result_value(r,0,0,NULL);size_t length=0;const char *task=vr_db_result_value(r,0,1,&length);
    if(!severity||strcmp(severity,"0")||!task||length<2U||length>FRAME_CAP||task[0]!='{'||task[length-1]!='}'||memchr(task,0,length))goto fail;
    vr_db_result_free(r);r=NULL;
    /* Existing PG UUIDv4 allocator produces same allowed identity domain.
     * No task ownership/status filter and no V1 local video probe/update. */
    if(!vr_db_transaction_query(tx,"SELECT pg_catalog.gen_random_uuid()::text",0,NULL,&r,e)||!shape(r,1,1)||
       !copy(r,0,u->file_id,sizeof(u->file_id))||!uuid(u->file_id)||u->file_id[14]!='4'||!strchr("89ab",u->file_id[19])||
       !identity(tx,u,c,e)||!commit(&tx,u,e)||!active(u,c))goto fail;
    vr_db_result_free(r);r=NULL;
    int n=snprintf(u->key,sizeof(u->key),"v2/artifacts/%s/%s.%s",o->task,u->file_id,o->extension);
    if(n<=0||(size_t)n>=sizeof(u->key)||!vr_storage_key_valid(u->key,(size_t)n)||
       !vr_native_raw_storage_begin(o->storage_owner,o->task,u->file_id,u->key,u->cap,c,&u->storage,e)||!active(u,c))goto fail;
    result->state=u->state=VR_RAW_UPLOAD_STREAMING;return true;
fail:vr_db_result_free(r);rollback(tx,u);return held(u,result,e);
}
/* Raw body only, not multipart, no content type requirement. Exact framed
 * input receipt from future listener; no header-based byte count guess. */
bool vr_v2_raw_upload_accept(vr_v2_raw_upload *u,const vr_v2_raw_chunk_receipt *r,const atomic_bool *c,vr_raw_upload_result *out,vr_error *e){
    if(!e||!out_empty(out))return false;
    if(!active(u,c)||u->state!=VR_RAW_UPLOAD_STREAMING||u->active||!r||r!=registered_receipt||
       r->upload!=u||r->owner!=u->owner||r->cancel!=c||r->sequence!=u->sequence||!r->independently_owned||
       !r->immutable_chunk||!r->framed_complete||(!r->body&&r->length)||r->length>CHUNK_CAP||(r->eof&&r->length))return held(u,out,e);
    u->active=r;if(atomic_exchange(&registered_receipt->consumed,true))return held(u,out,e);
    unsigned char empty=0,hash[32],*bytes=NULL;
    if(r->length){bytes=malloc(r->length);if(!bytes)return held(u,out,e);memcpy(bytes,r->body,r->length);}
    if(!vr_crypto_sha256(bytes?bytes:&empty,r->length,hash)||memcmp(hash,r->sha,sizeof(hash))||!active(u,c)||r->body_error){free(bytes);return held(u,out,e);}
    if(u->bytes>u->cap){free(bytes);return held(u,out,e);}
    if((uint64_t)r->length>u->cap-u->bytes||(r->eof&&!u->bytes)){
        free(bytes);
        if(!vr_native_raw_storage_finish(&u->storage,c,false,e)||!active(u,c))return held(u,out,e);
        u->active=NULL;out->state=u->state=VR_RAW_UPLOAD_REJECTED;out->status=400;
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,r->eof?"zero-byte media is not a valid asset":"upload exceeds media kind byte limit");return true;
    }
    if(r->eof){free(bytes);u->active=NULL;out->state=u->state=VR_RAW_UPLOAD_EOF;return true;}
    if(u->sequence==UINT64_MAX||!vr_native_raw_storage_append(u->storage,bytes,r->length,c,e)||!active(u,c)){free(bytes);return held(u,out,e);}
    free(bytes);u->bytes+=(uint64_t)r->length;++u->sequence;u->active=NULL;out->state=u->state;return true;
}
static bool change(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;unsigned long changed=0;
    bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&vr_db_result_affected_rows(r,&changed)&&changed==1UL;
    vr_db_result_free(r);return ok;
}
static bool proof(vr_db_transaction *tx,vr_v2_raw_upload *u,const char *bytes,vr_error *e){
    return truth(tx,"SELECT EXISTS(SELECT 1 FROM public.storage_objects WHERE storage_key=$1 AND checksum_sha256=$2"
        " AND size_bytes=$3::bigint AND state='live' AND retain_until=$4::timestamptz)"
        " AND EXISTS(SELECT 1 FROM public.storage_object_refs WHERE storage_key=$1 AND owner_type='task' AND owner_id=$5::uuid AND role=$6::text)"
        " AND EXISTS(SELECT 1 FROM public.assets WHERE id=$7::uuid AND task_id=$5::uuid AND kind=$6::text::asset_kind"
        " AND storage_key=$1 AND sha256=$2 AND size_bytes=$3::bigint)",7,
        (const char *const[]){u->key,u->digest,bytes,u->retain,u->owner->task,u->owner->kind,u->file_id},e);
}
bool vr_v2_raw_upload_finish(vr_v2_raw_upload *u,const atomic_bool *c,vr_raw_upload_result *out,vr_error *e){
    if(!e||!out_empty(out))return false;
    if(!active(u,c)||u->state!=VR_RAW_UPLOAD_EOF||u->active||u->finish_attempted||!u->storage)return held(u,out,e);
    u->finish_attempted=true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *body=NULL;size_t length=0;uint64_t size=0;unsigned status=0;
    if(!vr_native_raw_storage_publish(u->storage,c,&size,u->digest,e)||size!=u->bytes||!active(u,c)||
       !vr_native_raw_storage_prove(u->storage,c,u->bytes,u->digest,e)||!begin(u,&tx,c,false,e))goto fail;
    vr_v2_raw_upload_owner *o=u->owner;
    if(!vr_db_transaction_query(tx,"SELECT upper(status::text) FROM public.tasks WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){o->task},&r,e))goto fail;
    if(shape(r,0,1))status=404;
    else if(!shape(r,1,1))goto fail;
    else{const char *state=vr_db_result_value(r,0,0,NULL);if(!state)goto fail;if(!strcmp(state,"CANCELED"))status=409;}
    vr_db_result_free(r);r=NULL;
    if(status){
        if(!identity(tx,u,c,e)||!commit(&tx,u,e)||!active(u,c)||!vr_native_raw_storage_finish(&u->storage,c,false,e)||!active(u,c))goto fail;
        out->state=u->state=VR_RAW_UPLOAD_REJECTED;out->status=status;
        vr_error_set(e,status==404?VR_ERROR_NOT_FOUND:VR_ERROR_CONFLICT,status==404?"task not found":"task was canceled while uploading an artifact");return true;
    }
    char bytes[32];int n=snprintf(bytes,sizeof(bytes),"%" PRIu64,u->bytes);
    if(n<=0||(size_t)n>=sizeof(bytes)||!vr_db_transaction_query(tx,"SELECT (now()+interval '2 days')::text",0,NULL,&r,e)||
       !shape(r,1,1)||!copy(r,0,u->retain,sizeof(u->retain))||!identity(tx,u,c,e)||
       !vr_native_raw_storage_prove(u->storage,c,u->bytes,u->digest,e)||!vr_native_raw_storage_db_attempt(u->storage,c,e))goto fail;
    vr_db_result_free(r);r=NULL;
    u->db_attempted=true;out->state=u->state=VR_RAW_UPLOAD_WRITE_UNKNOWN;
    if(!change(tx,object_sql,3,(const char *const[]){u->key,u->digest,bytes},e)||!identity(tx,u,c,e)||
       !change(tx,ref_sql,3,(const char *const[]){u->key,o->task,o->kind},e)||!identity(tx,u,c,e)||
       !change(tx,asset_sql,6,(const char *const[]){u->file_id,o->task,o->kind,u->key,u->digest,bytes},e)||
       !proof(tx,u,bytes,e)||!vr_native_raw_storage_prove(u->storage,c,u->bytes,u->digest,e)||!identity(tx,u,c,e)||!commit(&tx,u,e))goto fail;
    u->db_ack=true;out->state=u->state=VR_RAW_UPLOAD_ACK_HELD;
    if(!vr_native_raw_storage_db_ack(u->storage,c,e)||!begin(u,&tx,c,true,e)||!proof(tx,u,bytes,e)||
       !vr_db_transaction_query(tx,vr_asset_info_detail_projection_sql(),1,(const char *const[]){u->file_id},&r,e)||!shape(r,1,1))goto fail;
    const char *raw=vr_db_result_value(r,0,0,&length);
    if(!raw||!length||length>FRAME_CAP||memchr(raw,0,length))goto fail;
    body=malloc(length+1U);if(!body)goto fail;memcpy(body,raw,length);body[length]=0;
    if(!identity(tx,u,c,e)||!commit(&tx,u,e)||!active(u,c)||
       !vr_native_raw_storage_prove(u->storage,c,u->bytes,u->digest,e)||!vr_native_raw_storage_finish(&u->storage,c,true,e)||!active(u,c))goto fail;
    vr_db_result_free(r);out->state=u->state=VR_RAW_UPLOAD_CREATED;out->status=201;out->body=body;out->length=length;return true;
fail:
    vr_db_result_free(r);free(body);rollback(tx,u);return held(u,out,e);
}
