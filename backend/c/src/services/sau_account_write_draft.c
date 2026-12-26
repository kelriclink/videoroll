#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_account_write_draft.h"
#include "videoroll/sau_config_policy.h"
#include "videoroll/crypto.h"
#include "subtitle_request.h"
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define STATE_MAX (1024U*1024U)
#include "sau_check_shared.inc"
static bool distinct(const char *self,const char *init){
    char a[128],b[128];ssize_t na=readlink(self,a,sizeof(a)),nb=readlink(init,b,sizeof(b));
    return na>0&&nb>0&&na<(ssize_t)sizeof(a)&&nb<(ssize_t)sizeof(b)&&(na!=nb||memcmp(a,b,(size_t)na)!=0);
}
static bool marker(vr_db_transaction *tx,const char *m,vr_db_result **r){
    /* Additional independent owned container/socket/namespace/credential
     * proof required by future actual wrapper. Marker alone not authority. */
    return m&&strlen(m)==36U&&distinct("/proc/self/ns/mnt","/proc/1/ns/mnt")&&distinct("/proc/self/ns/net","/proc/1/ns/net")&&
       query(tx,"SELECT current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS("
         "SELECT 1 FROM app_settings WHERE key='b99.synthetic.social' AND value_json=to_jsonb($1::text))",
         1,&m,r)&&flag(*r,0)==1;
}
static const char *storage_shape(const unsigned char *raw,size_t n){
    if(n>STATE_MAX)return "storage_state exceeds 1 MiB";
    if(!raw||!n)return "storage_state must be valid UTF-8 JSON";
    size_t memory=yyjson_read_max_memory_usage(n,0);
    void *pool=memory&&memory<=16U*1024U*1024U?malloc(memory):NULL;yyjson_alc a;yyjson_doc *doc=NULL;
    if(pool&&yyjson_alc_pool_init(&a,pool,memory))doc=yyjson_read_opts((char*)(void*)raw,n,0,&a,NULL);
    const char *err=NULL;yyjson_val *root=doc?yyjson_doc_get_root(doc):NULL;
    if(!doc)err="storage_state must be valid UTF-8 JSON";
    else if(!yyjson_is_obj(root))err="storage_state root must be an object";
    else{
        yyjson_obj_iter it=yyjson_obj_iter_with(root);yyjson_val *key,*cookies=NULL,*origins=NULL;
        while((key=yyjson_obj_iter_next(&it))){
            const char *s=yyjson_get_str(key);size_t k=yyjson_get_len(key);
            if(k==7U&&!memcmp(s,"cookies",7U))cookies=yyjson_obj_iter_get_val(key);
            if(k==7U&&!memcmp(s,"origins",7U))origins=yyjson_obj_iter_get_val(key);
        }
        if(!yyjson_is_arr(cookies))err="storage_state must contain a cookies array";
        else if(origins&&!yyjson_is_arr(origins))err="storage_state origins must be an array";
    }
    yyjson_doc_free(doc);if(pool){vr_crypto_clear(pool,memory);free(pool);}return err;
}
static int logging_in(vr_db_transaction *tx,const char *p,const char *name,vr_db_result **r){
    const char *params[]={p,name};
    if(!query(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status IN ('pending','processing') "
       "AND request_json->>'platform'=$1 AND request_json->>'account_name'=$2)",2,params,r))return -1;
    return flag(*r,0);
}
static unsigned int admission(vr_db_pool *db,bool enabled,const char *m,const char *p,const char *name,
    const char *secret,const char *request_id,const atomic_bool *cancel,char **body){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e={0};
    char id[37],state[64],op[37];unsigned int status=500U;
    const char *detail="{\"detail\":\"internal server error\"}";*body=NULL;
    if(!enabled)return fail(409U,"{\"detail\":\"conflict: native SAU account check worker not explicitly enabled\"}",body);
    if(!m||strlen(m)!=36U||!distinct("/proc/self/ns/mnt","/proc/1/ns/mnt")||
       !distinct("/proc/self/ns/net","/proc/1/ns/net"))
        return fail(409U,"{\"detail\":\"conflict: SAU native write fixture not qualified\"}",body);
    if(!active(cancel)||!vr_db_transaction_begin(db,&tx,&e)||
       !query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r)||
       !query(tx,"SET LOCAL log_parameter_max_length=0",0,NULL,&r)||
       !query(tx,"SET LOCAL log_parameter_max_length_on_error=0",0,NULL,&r)||
       !marker(tx,m,&r))goto done;
    if(secret){
        char key[112];int n=snprintf(key,sizeof(key),"videoroll:sau-account:%s:%s",p,name);
        if(n<0||(size_t)n>=sizeof(key)||!query(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1,0))",1,(const char *const[]){key},&r))goto done;
        int b=logging_in(tx,p,name,&r);if(b<0)goto done;if(b){status=409U;detail="{\"detail\":\"conflict: account is busy; wait for browser login\"}";goto done;}
        if(!query(tx,"INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state) "
          "VALUES(gen_random_uuid(),$1::platform,$2,'',false,'unchecked') ON CONFLICT(platform,name) DO NOTHING",2,(const char *const[]){p,name},&r)||
           !query(tx,"SELECT id::text,check_state,is_active,secrets_encrypted=$3 FROM accounts "
             "WHERE platform::text=$1 AND name=$2 FOR UPDATE",3,(const char *const[]){p,name,secret},&r)||
           !text(r,0,id,sizeof(id))||!text(r,1,state,sizeof(state)))goto done;
        int a=flag(r,2),same=flag(r,3);if(a<0||same<0)goto done;
        b=account_busy(tx,id,state,&r);if(b<0)goto done;if(b){status=409U;detail=b==1?"{\"detail\":\"conflict: account is busy; wait for browser login\"}":"{\"detail\":\"conflict: account is busy; wait for the current check or publish job\"}";goto done;}
        if(a&&same&&!strcmp(state,"queued")){
            int found=pending(tx,id,&r,op);if(found<0)goto done;if(found==1)goto success;
        }
        if(!active(cancel)||!query(tx,"UPDATE operation_inbox SET status='completed',result_json='{\"status\":\"superseded\"}'::jsonb,"
           "completed_at=now(),updated_at=now() WHERE runtime_engine='rust-sau-check' AND status='pending' AND request_json->>'account_id'=$1",1,(const char *const[]){id},&r)||
           !query(tx,"UPDATE accounts SET secrets_encrypted=$2,rotated_at=now(),is_active=true,check_state='queued',last_checked_at=NULL,last_check_message=NULL WHERE id=$1::uuid",2,(const char *const[]){id,secret},&r))goto done;
    }else{
        memcpy(id,request_id,37U);
        if(!query(tx,"SELECT platform::text,check_state,is_active,secrets_encrypted<>'' FROM accounts WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){id},&r))goto done;
        char raw_platform[64],norm[12];
        if(!vr_db_result_rows(r)||!text(r,0,raw_platform,sizeof(raw_platform))||!platform(raw_platform,norm)){status=404U;detail="{\"detail\":\"resource not found: social account not found\"}";goto done;}
        if(!text(r,1,state,sizeof(state)))goto done;
        int a=flag(r,2),has_secret=flag(r,3);if(a<0||has_secret<0)goto done;
        if(!a||!has_secret){status=400U;detail="{\"detail\":\"invalid input: social account is inactive\"}";goto done;}
        int b=account_busy(tx,id,state,&r);if(b<0)goto done;if(b){status=409U;detail=b==1?"{\"detail\":\"conflict: account is busy; wait for browser login\"}":"{\"detail\":\"conflict: account is busy; wait for the current check or publish job\"}";goto done;}
        if(!active(cancel)||!query(tx,"UPDATE accounts SET check_state='queued',last_check_message=NULL WHERE id=$1::uuid",1,(const char *const[]){id},&r))goto done;
    }
    if(!enqueue(tx,id,&r,op))goto done;
success:
    if(!active(cancel)||!receipt(tx,id,op,&r,body)||!active(cancel)||!marker(tx,m,&r))goto done;
    {bool committed=vr_db_transaction_commit(tx,&e);tx=NULL;if(committed){status=200U;goto done;}}
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);vr_crypto_clear(&e,sizeof(e));
    if(status!=200U){free(*body);*body=NULL;return fail(status,detail,body);}return status;
}
unsigned int vr_sau_native_import_draft(vr_db_pool *db,bool enabled,const char *m,const char *raw_platform,const char *raw_name,size_t name_len,
    const unsigned char *raw,size_t n,const atomic_bool *cancel,char **body){
    if(!enabled)return fail(409U,"{\"detail\":\"conflict: native SAU account check worker not explicitly enabled\"}",body);
    char p[12],name[65];
    if(!platform(raw_platform,p))return fail(400U,"{\"detail\":\"invalid input: unsupported social platform\"}",body);
    if(!vr_sau_account_name(raw_name,name_len,name))return fail(400U,"{\"detail\":\"invalid input: invalid account name\"}",body);
    const char *shape=storage_shape(raw,n);
    if(shape){char detail[160];(void)snprintf(detail,sizeof(detail),"{\"detail\":\"invalid input: %s\"}",shape);return fail(400U,detail,body);}
    char *secret=NULL;size_t len=0;
    vr_sau_canonical_result cr=vr_sau_account_write_secret(raw,n,&secret,&len);
    if(cr!=VR_SAU_CANONICAL_OK)return fail(409U,"{\"detail\":\"conflict: credential canonicalization outside qualified subset\"}",body);
    unsigned int status=admission(db,enabled,m,p,name,secret,NULL,cancel,body);
    vr_crypto_clear(secret,len+1U);free(secret);vr_crypto_clear(name,sizeof(name));return status;
}
unsigned int vr_sau_native_recheck_draft(vr_db_pool *db,bool enabled,const char *m,const char *raw,const atomic_bool *cancel,char **body){
    if(!enabled)return fail(409U,"{\"detail\":\"conflict: native SAU account check worker not explicitly enabled\"}",body);
    char id[37];if(!raw||!vr_subtitle_uuid(raw,strlen(raw),id)||strcmp(raw,id))
        return fail(400U,"{\"detail\":\"invalid input: invalid SAU resource path\"}",body);
    return admission(db,enabled,m,NULL,NULL,NULL,id,cancel,body);
}

/* Shared C multipart visitor retains borrowed exact fields only. No filename
 * trust, no upload to disk, no credential copies, no accepting unknown fields.
 * Raw ingress/header/field-order exact error parity remains unqualified. */
#include "videoroll/dictionary_import_core.h"
static int field(void *opaque,const char *name,const char *filename,bool present,const char *bytes,size_t n){
    (void)filename;(void)present;vr_sau_import_fields_draft *v=opaque;
    if(!strcmp(name,"account_name")&&!v->name&&n<=4096U){v->name=bytes;v->name_len=n;return 200;}
    if(!strcmp(name,"file")&&!v->file&&n<=STATE_MAX){v->file=(const unsigned char*)bytes;v->file_len=n;return 200;}
    return 400;
}
int vr_sau_parse_import_fields_draft(const char *boundary,const char *body,size_t length,
    const atomic_bool *cancel,vr_sau_import_fields_draft *out){
    if(!out)return 400;memset(out,0,sizeof(*out));
    int status=vr_multipart_visit_fields(boundary,body,length,2U*1024U*1024U,cancel,field,out);
    if(status==200&&(!out->name||!out->file))status=400;
    if(status!=200)memset(out,0,sizeof(*out));return status;
}
