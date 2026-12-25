#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_login_service.h"
#include "videoroll/sau_native_read.h"
#include "videoroll/json.h"
#include "videoroll/agent_verification.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unicode/utf8.h>

static bool stopped(const atomic_bool *c){return c&&atomic_load(c);}
static bool gate_ok(const vr_sau_login_gate *g){
#if defined(VR_SAU_LOGIN_REVIEWED_FIXTURE_ONLY) && VR_SAU_LOGIN_REVIEWED_FIXTURE_ONLY == 1
    return g&&g->authority==VR_SAU_LOGIN_ISOLATED_FIXTURE&&g->raw_target_validated&&
        g->internal_auth_validated&&g->owned_database_validated;
#else
    (void)g;
    return false;
#endif
}
static unsigned detail(char **body,unsigned status,const char *literal){
    *body=strdup(literal);return *body?status:500U;
}
static bool safe_config_string(const char *s){
    if(!s||!s[0])return false;
    size_t n=strlen(s);
    if(n>4096U)return false;
    for(int32_t i=0;i<(int32_t)n;){
        UChar32 cp;U8_NEXT((const uint8_t *)s,i,(int32_t)n,cp);
        if(cp<0||cp<32||(cp>=127&&cp<=159))return false;
    }
    return true;
}
static bool config_valid(const vr_sau_login_config *cfg){
    static const char default_url[]="/social-login/vnc.html?autoconnect=1&resize=scale&path=/social-login/websockify";
    if(!cfg||!cfg->enabled||!cfg->check_enabled||cfg->timeout_whole_seconds<1U||cfg->timeout_whole_seconds>3600U)return false;
    const char *url=cfg->browser_url?cfg->browser_url:default_url;
    return safe_config_string(cfg->display?cfg->display:":99")&&safe_config_string(url)&&
        !strncmp(url,"/social-login/",14U)&&!strchr(url,'\\');
}
static bool uuid(const char *s){
    unsigned char bytes[16];
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;i++){
        unsigned char c=(unsigned char)s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }
    return vr_agent_uuid_parse(s,36U,bytes);
}
static bool platform_canonical(const char *s){
    return s&&(!strcmp(s,"douyin")||!strcmp(s,"xiaohongshu")||!strcmp(s,"kuaishou"));
}
static bool name_canonical(const char *s,size_t n){
    if(!s||!n||n>64U)return false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)s[i];
        bool alpha=(c>='0'&&c<='9')||(c>='a'&&c<='z')||(c>='A'&&c<='Z');
        if(!alpha&&(!i||(c!='.'&&c!='_'&&c!='-')))return false;
    }
    return true;
}
static bool work_valid(const vr_sau_login_work *w){
    return w&&memchr(w->id,0,sizeof(w->id))&&memchr(w->platform,0,sizeof(w->platform))&&
        memchr(w->account_name,0,sizeof(w->account_name))&&uuid(w->id)&&
        platform_canonical(w->platform)&&name_canonical(w->account_name,strlen(w->account_name));
}
unsigned vr_sau_login_start_json(vr_db_pool *db,const vr_sau_login_gate *gate,
    const vr_sau_login_config *cfg,const char *platform,const char *json,size_t len,
    const atomic_bool *cancel,char **body){
    if(!body)return 500U;
    *body=NULL;
    if(!gate_ok(gate)||stopped(cancel))return detail(body,503U,"{\"detail\":\"SAU login service gate closed\"}");
    /* Rust native Start ignores unknown object fields, rejects duplicate
     * account_name; struct sequence accepts one string. Native extraction
     * precedes enabled check. Numerical/position/error text remains held. */
    vr_json_document *doc=NULL;vr_error error;
    const char *s=NULL;size_t n=0;
    if(!json||!vr_json_parse(json,len,4096U,&doc,&error))
        return detail(body,503U,"{\"detail\":\"SAU login JSON outside qualified extraction envelope\"}");
    if(vr_json_root_is_object(doc)){
        if(vr_json_object_key_count(doc,"account_name")==1U)vr_json_object_string(doc,"account_name",&s,&n);
    }else{
        size_t count=0;
        if(vr_json_array_size(doc,&count)&&count==1U)
            vr_json_value_is_string(doc,vr_json_array_get_value(doc,vr_json_root_value(doc),0U),&s,&n);
    }
    unsigned status;
    if(!s||memchr(s,0,n)){status=detail(body,503U,"{\"detail\":\"SAU login typed extraction outside qualified envelope\"}");goto out;}
    if(!cfg||!cfg->enabled){
        /* Disabled start returns before inspecting platform/name or DB. */
        status=vr_sau_native_session_start(db,false,NULL,NULL,NULL,cancel,body);goto out;
    }
    if(!config_valid(cfg)){status=detail(body,503U,"{\"detail\":\"SAU login config outside qualified envelope\"}");goto out;}
    /* Parsed strings are owned by doc, explicit termination before C NUL API. */
    char *name=malloc(n+1U);
    if(!name){status=500U;goto out;}
    memcpy(name,s,n);name[n]=0;
    status=vr_sau_native_session_start(db,true,platform,name,cfg->browser_url,cancel,body);
    free(name);
out:vr_json_document_free(doc);return status;
}
unsigned vr_sau_login_cancel_uuid(vr_db_pool *db,const vr_sau_login_gate *gate,
    const char *id,const atomic_bool *cancel,char **body){
    if(!body)return 500U;
    *body=NULL;
    if(!gate_ok(gate)||stopped(cancel))return detail(body,503U,"{\"detail\":\"SAU login service gate closed\"}");
    if(!uuid(id))return detail(body,503U,"{\"detail\":\"SAU login UUID outside qualified extraction envelope\"}");
    return vr_sau_native_session_cancel(db,id,cancel,body);
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;
    return vr_db_transaction_query(tx,sql,n,args,r,e);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return vr_db_transaction_begin(db,tx,e)&&query(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e);
}
static bool commit(vr_db_transaction **tx,vr_error *e){
    vr_db_transaction *owned=*tx;*tx=NULL;return vr_db_transaction_commit(owned,e);
}
vr_sau_login_result vr_sau_login_recover(vr_db_pool *db,const vr_sau_login_gate *gate,
    const atomic_bool *cancel,unsigned long *changed){
    if(!changed)return VR_SAU_LOGIN_ERROR;
    *changed=0;
    if(!gate_ok(gate)||stopped(cancel))return VR_SAU_LOGIN_HELD;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e;unsigned long rows=0;
    vr_sau_login_result result=VR_SAU_LOGIN_ERROR;
    if(begin(db,&tx,&r,&e)&&!stopped(cancel)&&query(tx,
        "UPDATE operation_inbox SET status='completed',result_json=CASE WHEN result_json->>'state'='canceling'"
        " THEN '{\"state\":\"canceled\",\"message\":\"login canceled\"}'::jsonb"
        " ELSE '{\"state\":\"failed\",\"message\":\"browser login interrupted; verify stale cookie file before retry\"}'::jsonb END,"
        " completed_at=now(),updated_at=now(),lease_owner=NULL,lease_until=NULL"
        " WHERE runtime_engine='rust-sau-login' AND status='processing' AND lease_until<=now()",0,NULL,&r,&e)&&
        vr_db_result_affected_rows(r,&rows)&&!stopped(cancel)&&commit(&tx,&e)){
        *changed=rows;result=VR_SAU_LOGIN_OK;
    }
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return result;
}
vr_sau_login_result vr_sau_login_claim(vr_db_pool *db,const vr_sau_login_gate *gate,
    const vr_sau_login_config *cfg,const atomic_bool *cancel,vr_sau_login_work *work){
    if(!work)return VR_SAU_LOGIN_ERROR;
    memset(work,0,sizeof(*work));
    if(!gate_ok(gate)||stopped(cancel))return VR_SAU_LOGIN_HELD;
    if(!cfg||!cfg->enabled)return VR_SAU_LOGIN_NO_WORK;
    if(!config_valid(cfg))return VR_SAU_LOGIN_HELD;
    char lease[24];snprintf(lease,sizeof(lease),"%u",cfg->timeout_whole_seconds+60U);
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e;vr_sau_login_work temp={0};
    vr_sau_login_result result=VR_SAU_LOGIN_ERROR;
    if(!begin(db,&tx,&r,&e)||stopped(cancel)||!query(tx,
        "UPDATE operation_inbox SET status='processing',"
        " result_json='{\"state\":\"running\",\"message\":\"browser opening; complete login in the new window\"}'::jsonb,"
        " attempt_count=attempt_count+1,lease_owner='rust-sau-login',"
        " lease_until=now()+($1::bigint * interval '1 second'),heartbeat_at=now(),updated_at=now()"
        " WHERE id=(SELECT id FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status='pending'"
        " ORDER BY created_at,id LIMIT 1 FOR UPDATE SKIP LOCKED)"
        " RETURNING id::text,CASE WHEN jsonb_typeof(request_json->'platform')='string' AND octet_length(request_json->>'platform')<=64 THEN request_json->>'platform' END,"
        " CASE WHEN jsonb_typeof(request_json->'account_name')='string' AND octet_length(request_json->>'account_name')<=64 THEN request_json->>'account_name' END",
        1,(const char *const[]){lease},&r,&e))goto out;
    if(vr_db_result_rows(r)==0U){if(commit(&tx,&e))result=VR_SAU_LOGIN_NO_WORK;goto out;}
    if(vr_db_result_rows(r)!=1U)goto out;
    const char *id=vr_db_result_value(r,0,0,NULL),*p=vr_db_result_value(r,0,1,NULL),*n=vr_db_result_value(r,0,2,NULL);
    if(!uuid(id)||!platform_canonical(p)||!n||!name_canonical(n,strlen(n))){result=VR_SAU_LOGIN_HELD;goto out;}
    snprintf(temp.id,sizeof(temp.id),"%s",id);snprintf(temp.platform,sizeof(temp.platform),"%s",p);
    snprintf(temp.account_name,sizeof(temp.account_name),"%s",n);
    if(!stopped(cancel)&&commit(&tx,&e)){*work=temp;result=VR_SAU_LOGIN_OK;}
out:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return result;
}
vr_sau_login_result vr_sau_login_canceled(vr_db_pool *db,const vr_sau_login_gate *gate,
    const vr_sau_login_work *work,const atomic_bool *cancel,bool *canceled){
    if(!canceled)return VR_SAU_LOGIN_ERROR;
    *canceled=true;
    if(!gate_ok(gate)||!work_valid(work)||stopped(cancel))return VR_SAU_LOGIN_HELD;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e;vr_sau_login_result result=VR_SAU_LOGIN_ERROR;
    if(begin(db,&tx,&r,&e)&&query(tx,"SELECT result_json->>'state' FROM operation_inbox"
        " WHERE id=$1::uuid AND runtime_engine='rust-sau-login' AND status='processing'",1,(const char *const[]){work->id},&r,&e)&&
        vr_db_result_rows(r)<=1U){
        const char *s=vr_db_result_rows(r)?vr_db_result_value(r,0,0,NULL):NULL;
        bool value=!s||strcmp(s,"running");
        if(!stopped(cancel)&&commit(&tx,&e)){*canceled=value;result=VR_SAU_LOGIN_OK;}
    }
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return result;
}
vr_sau_login_result vr_sau_login_finish_failure(vr_db_pool *db,const vr_sau_login_gate *gate,
    const vr_sau_login_work *work,vr_sau_login_failure failure,const atomic_bool *cancel){
    static const char *const messages[]={
        "invalid stored login request","SAU cookie file already exists; verify stale file before retry",
        "login canceled","SAU login process could not start","login timed out","login state unavailable",
        "SAU login failed","SAU login process failed","SAU returned missing or invalid storage_state"
    };
    if(!gate_ok(gate)||!work_valid(work)||stopped(cancel)||(unsigned)failure>=sizeof(messages)/sizeof(messages[0]))return VR_SAU_LOGIN_HELD;
    const char *state=failure==VR_SAU_LOGIN_CANCELED?"canceled":"failed",*message=messages[failure];
    char lock[180];snprintf(lock,sizeof(lock),"videoroll:sau-account:%s:%s",work->platform,work->account_name);
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e;vr_sau_login_result result=VR_SAU_LOGIN_ERROR;
    if(!begin(db,&tx,&r,&e)||!query(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1,0))",1,(const char *const[]){lock},&r,&e)||
       !query(tx,"SELECT id FROM accounts WHERE platform::text=$1 AND name=$2 FOR UPDATE",2,
          (const char *const[]){work->platform,work->account_name},&r,&e)||vr_db_result_rows(r)>1U||
       !query(tx,"SELECT status,result_json->>'state',request_json->>'platform',request_json->>'account_name' FROM operation_inbox"
          " WHERE id=$1::uuid AND runtime_engine='rust-sau-login' FOR UPDATE",1,(const char *const[]){work->id},&r,&e)||vr_db_result_rows(r)!=1U)goto out;
    const char *status=vr_db_result_value(r,0,0,NULL),*prior=vr_db_result_value(r,0,1,NULL),
        *p=vr_db_result_value(r,0,2,NULL),*n=vr_db_result_value(r,0,3,NULL);
    if(!status||!p||!n||strcmp(p,work->platform)||strcmp(n,work->account_name)){result=VR_SAU_LOGIN_HELD;goto out;}
    if(strcmp(status,"processing")){result=VR_SAU_LOGIN_NO_WORK;goto out;}
    if(prior&&!strcmp(prior,"canceling")){state="canceled";message="login canceled";}
    unsigned long changed=0;
    if(!stopped(cancel)&&query(tx,"UPDATE operation_inbox SET status='completed',result_json=jsonb_build_object('state',$2::text,'message',$3::text),"
        " completed_at=now(),updated_at=now(),lease_owner=NULL,lease_until=NULL WHERE id=$1::uuid",
        3,(const char *const[]){work->id,state,message},&r,&e)&&vr_db_result_affected_rows(r,&changed)&&changed==1UL&&
        !stopped(cancel)&&commit(&tx,&e))result=VR_SAU_LOGIN_OK;
out:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return result;
}
