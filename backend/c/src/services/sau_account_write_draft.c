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
#define RESPONSE_MAX (256U*1024U)
#define TS(f) "to_char(" f " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')" \
 "||CASE WHEN to_char(" f " AT TIME ZONE 'UTC','US')='000000' THEN ''" \
 " WHEN right(to_char(" f " AT TIME ZONE 'UTC','US'),3)='000' THEN '.'||to_char(" f " AT TIME ZONE 'UTC','MS')" \
 " ELSE '.'||to_char(" f " AT TIME ZONE 'UTC','US') END||'Z'"
#define SEV(f) "CASE WHEN " f " IS NULL THEN 0 WHEN NOT isfinite(" f ") THEN 2" \
 " WHEN extract(year FROM " f " AT TIME ZONE 'UTC')>262142 THEN 2" \
 " WHEN extract(year FROM " f " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 1 ELSE 0 END"
static unsigned int fail(unsigned int status,const char *detail,char **body){
    *body=strdup(detail);return *body?status:500U;
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r){
    vr_error e={0};vr_db_result_free(*r);*r=NULL;
    /* Never log DB error text or parameters: credentials may be present. */
    bool ok=vr_db_transaction_query(tx,sql,n,p,r,&e);vr_crypto_clear(&e,sizeof(e));return ok;
}
static int flag(vr_db_result *r,size_t column){
    const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,column,NULL):NULL;
    return v&&!strcmp(v,"t")?1:v&&!strcmp(v,"f")?0:-1;
}
static bool text(vr_db_result *r,size_t column,char *out,size_t cap){
    size_t n=0;const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,column,&n):NULL;
    if(!v||n>=cap||memchr(v,0,n))return false;memcpy(out,v,n);out[n]=0;return true;
}
static bool platform(const char *raw,char out[12]){
    if(!raw||strlen(raw)>4096U)return false;
    int32_t n=(int32_t)strlen(raw),i=0,left=-1,right=0;
    while(i<n){int32_t before=i;UChar32 c;U8_NEXT((const uint8_t*)raw,i,n,c);if(c<0)return false;
        if(!u_isUWhiteSpace(c)){if(left<0)left=before;right=i;}}
    if(left<0||right-left>11)return false;
    for(i=left;i<right;++i){char c=raw[i];out[i-left]=c>='A'&&c<='Z'?(char)(c+32):c;}
    out[right-left]=0;
    return !strcmp(out,"douyin")||!strcmp(out,"xiaohongshu")||!strcmp(out,"kuaishou");
}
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
static int account_busy(vr_db_transaction *tx,const char *id,const char *state,vr_db_result **r){
    if(!query(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox o JOIN accounts a ON a.id=$1::uuid "
      "WHERE o.runtime_engine='rust-sau-login' AND o.status IN ('pending','processing') "
      "AND o.request_json->>'platform'=a.platform::text AND o.request_json->>'account_name'=a.name)",1,&id,r))return -1;
    int b=flag(*r,0);if(b!=0)return b<0?-1:1;
    if(!query(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE account_id=$1::uuid AND state::text='submitting')",1,&id,r))return -1;
    b=flag(*r,0);if(b<0)return -1;return b||!strcmp(state,"checking")?2:0;
}
/* Returns 0 no pending, 1 existing, -1 error. All callers hold account row. */
static int pending(vr_db_transaction *tx,const char *id,vr_db_result **r,char op[37]){
    if(!query(tx,"SELECT id::text FROM operation_inbox WHERE runtime_engine='rust-sau-check' AND status='pending' "
      "AND request_json->>'account_id'=$1 ORDER BY created_at DESC LIMIT 1",1,&id,r))return -1;
    if(!vr_db_result_rows(*r))return 0;
    return text(*r,0,op,37)?1:-1;
}
static bool enqueue(vr_db_transaction *tx,const char *id,vr_db_result **r,char op[37]){
    int found=pending(tx,id,r,op);
    if(found!=0)return found==1;
    return query(tx,"WITH fresh AS MATERIALIZED (SELECT gen_random_uuid() AS id) "
      "INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) SELECT id,'sau-account-check:'||$1||':'||id::text,"
      "'rust-sau-check','pending',jsonb_build_object('account_id',$1::text) FROM fresh RETURNING id::text",1,&id,r)&&text(*r,0,op,37);
}
static bool receipt(vr_db_transaction *tx,const char *id,const char *op,vr_db_result **r,char **body){
    const char *p[]={id,op};size_t n=0;
    if(!query(tx,"WITH a AS MATERIALIZED (SELECT *,GREATEST(" SEV("last_checked_at") "," SEV("rotated_at") ") severity FROM accounts WHERE id=$1::uuid) "
      "SELECT CASE WHEN severity=0 THEN jsonb_build_object('account',jsonb_build_object('id',id,'platform',platform::text,'name',name,"
      "'is_active',is_active,'check_state',check_state,'last_checked_at'," TS("last_checked_at") ",'last_check_message',last_check_message,"
      "'rotated_at'," TS("rotated_at") "),'check_job_id',$2::text)::text END FROM a",2,p,r))return false;
    const char *v=vr_db_result_rows(*r)==1U?vr_db_result_value(*r,0,0,&n):NULL;
    if(!v||!n||n>RESPONSE_MAX||memchr(v,0,n))return false;
    *body=strdup(v);return *body!=NULL;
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
