/* Isolated test-only transactional prototype. No runtime HTTP entry point. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/desktop_grants_policy.h"
#include "videoroll/crypto.h"
#include "videoroll/auth.h"
#include "videoroll/db.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FIXTURE_SECRET "desktop-grant-test-only-secret"
static vr_desktop_span span(yyjson_val *v) {return (vr_desktop_span){yyjson_get_str(v),yyjson_get_len(v)};}
static vr_desktop_span field(yyjson_val *v,const char *key){return span(yyjson_obj_get(v,key));}
static vr_desktop_span col(vr_db_result *r,size_t i){
    size_t n=0;const char *s=vr_db_result_value(r,0,i,&n);
    return (vr_desktop_span){s,n};
}
static bool eq(vr_desktop_span s,const char *text){return s.data&&s.length==strlen(text)&&!memcmp(s.data,text,s.length);}
static bool cookie_owner(vr_db_pool *db,yyjson_val *input,char owner[65]){
    vr_desktop_span headers[128],cookie;size_t n=0;
    yyjson_arr_iter it;yyjson_val *v;
    if(!yyjson_arr_iter_init(yyjson_obj_get(input,"cookies"),&it))return false;
    while((v=yyjson_arr_iter_next(&it))){if(n==128)return false;headers[n++]=span(v);}
    if(!vr_desktop_cookie_extract(headers,n,&cookie)||!cookie.length||cookie.length>=2048)return false;
    /* Reuse existing verifier for canonical minted cookie values only. Rust
     * canonicalizes the integer before MAC; generic C verifier signs input.
     * Reject noncanonical timestamps pending shared verifier qualification. */
    const char *first=memchr(cookie.data,'.',cookie.length);
    if(!first)return false;
    size_t remain=cookie.length-(size_t)(first+1-cookie.data);
    const char *last=memchr(first+1,'.',remain);
    if(!last||last==first+1||first[1]<'1'||first[1]>'9')return false;
    for(const char *p=first+1;p<last;p++)if(*p<'0'||*p>'9')return false;
    char header[2072],hash[512];vr_error err;
    int len=snprintf(header,sizeof(header),"videoroll_admin_device=%.*s",(int)cookie.length,cookie.data);
    bool ok=len>0&&(size_t)len<sizeof(header)&&vr_auth_load_admin_password_hash(db,hash,sizeof(hash),&err)
        &&vr_auth_admin_cookie_valid(FIXTURE_SECRET,hash,header)&&vr_desktop_fingerprint(cookie,owner);
    vr_crypto_clear(header,sizeof(header));vr_crypto_clear(hash,sizeof(hash));
    return ok;
}
static bool uuid4(char out[37]){
    unsigned char b[16];if(!vr_crypto_random_bytes(b,sizeof(b)))return false;
    b[6]=(unsigned char)((b[6]&15U)|64U);b[8]=(unsigned char)((b[8]&63U)|128U);
    int n=snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
    vr_crypto_clear(b,sizeof(b));return n==36;
}
static void status(unsigned code){printf("{\"status\":%u}\n",code);}
static void create(vr_db_pool *db,yyjson_val *input,const char owner[65]){
    vr_desktop_request request;vr_desktop_result parsed=vr_desktop_create_parse(field(input,"body"),&request);
    if(parsed!=VR_DESKTOP_OK){status(parsed==VR_DESKTOP_PAYLOAD_TOO_LARGE?413:400);return;}
    char token[44],hash[65],id[37],expiry[40];vr_error err;vr_db_result *r=NULL;
    bool ok=vr_db_query_params(db,"SELECT to_char((clock_timestamp()+interval '300 seconds') AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')",0,NULL,&r,&err);
    vr_desktop_span exp=ok?col(r,0):(vr_desktop_span){0};
    if(!exp.data||exp.length>=sizeof(expiry)){vr_db_result_free(r);status(500);return;}
    memcpy(expiry,exp.data,exp.length);expiry[exp.length]='\0';vr_db_result_free(r);r=NULL;
    unsigned result=502;
    for(unsigned i=0;i<3;i++){
        if(!vr_desktop_token_generate(token)||!vr_desktop_hash((vr_desktop_span){token,43},hash)||!uuid4(id)){result=500;break;}
        const char *params[]={id,hash,owner,vr_desktop_kind_name(request.kind),request.resource,expiry};
        if(!vr_db_query_params(db,"INSERT INTO desktop_access_grants(id,token_hash,subject,scope_json,status,expires_at) "
            "VALUES($1::uuid,$2,$3::text,jsonb_build_object('desktop_type',$4::text,'resource_id',$5::text,'session_fingerprint',$3::text,"
            "'reconnect_limit',8,'reconnect_count',0),'active',$6::timestamptz) ON CONFLICT(token_hash) DO NOTHING",6,params,&r,&err)){result=500;break;}
        unsigned long rows=0;ok=vr_db_result_affected_rows(r,&rows);vr_db_result_free(r);r=NULL;
        if(!ok){result=500;break;}
        if(rows==1){printf("{\"status\":200,\"token\":\"%s\",\"desktop_type\":\"%s\",\"resource_id\":\"%s\",\"expires_at\":\"%s\",\"reconnect_limit\":8}\n",
            token,vr_desktop_kind_name(request.kind),request.resource,expiry);result=200;break;}
    }
    vr_db_result_free(r);vr_crypto_clear(token,sizeof(token));vr_crypto_clear(hash,sizeof(hash));
    if(result!=200)status(result);
}
static unsigned authorize(vr_db_pool *db,yyjson_val *input,const char owner[65]){
    vr_desktop_scope scope;
    if(vr_desktop_scope_parse(field(input,"uri"),field(input,"grant"),field(input,"resource"),&scope)!=VR_DESKTOP_OK)return 403;
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL,*time=NULL,*update=NULL;vr_error err;
    unsigned result=500;const char *params[]={scope.token_hash};
    if(!vr_db_transaction_begin(db,&tx,&err))goto done;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&update,&err))goto done;
    vr_db_result_free(update);update=NULL;
    if(!vr_db_transaction_query(tx,"SELECT subject,CASE WHEN octet_length(scope_json::text)<=65536 THEN scope_json::text ELSE NULL END,status FROM desktop_access_grants WHERE token_hash=$1 FOR UPDATE",1,params,&row,&err))goto done;
    if(vr_db_result_rows(row)!=1){result=403;goto done;}
    /* Separate evaluation after row lock: a transaction started before expiry
     * may have waited on another consumer until after expiration. */
    if(!vr_db_transaction_query(tx,"SELECT expires_at<=clock_timestamp() FROM desktop_access_grants WHERE token_hash=$1",1,params,&time,&err))goto done;
    if(vr_db_result_rows(time)!=1)goto done;
    int64_t next=-1;
    vr_desktop_fence f=vr_desktop_grant_fence(&scope,owner,true,col(row,0),col(row,2),eq(col(time,0),"t"),col(row,1),&next);
    if(f==VR_DESKTOP_FENCE_DENY){result=403;goto done;}
    if(f==VR_DESKTOP_FENCE_EXPIRE||f==VR_DESKTOP_FENCE_REVOKE||f==VR_DESKTOP_FENCE_EXHAUSTED){
        const char *p[]={scope.token_hash,f==VR_DESKTOP_FENCE_EXPIRE?"expired":f==VR_DESKTOP_FENCE_REVOKE?"revoked":"consumed",
            f==VR_DESKTOP_FENCE_EXPIRE?"expired":f==VR_DESKTOP_FENCE_REVOKE?"invalid_scope":"reconnect_limit_reached"};
        if(!vr_db_transaction_query(tx,"UPDATE desktop_access_grants SET status=$2,last_error=$3,updated_at=now() WHERE token_hash=$1",3,p,&update,&err))goto done;
        result=403;
    }else if(f==VR_DESKTOP_FENCE_STATIC){result=204;}
    else {
        char count[32];snprintf(count,sizeof(count),"%lld",(long long)next);
        const char *p[]={scope.token_hash,count,f==VR_DESKTOP_FENCE_CONSUME_FINAL?"consumed":"active"};
        if(!vr_db_transaction_query(tx,"UPDATE desktop_access_grants SET scope_json=jsonb_set(scope_json,'{reconnect_count}',to_jsonb($2::bigint)),status=$3,consumed_at=now(),updated_at=now() WHERE token_hash=$1",3,p,&update,&err))goto done;
        result=204;
    }
    if(update){unsigned long rows=0;if(!vr_db_result_affected_rows(update,&rows)||rows!=1){result=500;goto done;}}
    if(!vr_db_transaction_commit(tx,&err))result=500;
    tx=NULL;
done:
    vr_db_result_free(row);vr_db_result_free(time);vr_db_result_free(update);
    if(tx)vr_db_transaction_rollback(tx);
    vr_crypto_clear(&scope,sizeof(scope));
    return result;
}
static bool hex32(const char *s){
    if(!s)return false;
    for(size_t i=0;i<32;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
static bool fixture_url(const char *url){
    static const char prefix[]="postgresql://postgres:",host[]="@127.0.0.1:";
    if(!url||strncmp(url,prefix,sizeof(prefix)-1))return false;
    const char *p=url+sizeof(prefix)-1;
    if(!hex32(p)||strncmp(p+32,host,sizeof(host)-1))return false;
    p+=32+sizeof(host)-1;
    unsigned port=0,digits=0;
    while(*p>='0'&&*p<='9'){if(++digits>5)return false;port=port*10U+(unsigned)(*p++-'0');}
    return digits>0&&port>0&&port<=65535U&&!strcmp(p,"/postgres");
}
int main(void){
    const char *url=getenv("VR_DESKTOP_FIXTURE_DATABASE_URL"),*marker=getenv("VR_DESKTOP_FIXTURE_MARKER");
    vr_db_pool *db=NULL;vr_db_result *r=NULL;vr_error err;
    if(!fixture_url(url)||!marker||strlen(marker)!=32||!hex32(marker)||!vr_db_pool_open(url,1,3,&db,&err))return 2;
    const char *p[]={marker};
    bool fixture=vr_db_query_params(db,"SELECT 1 FROM desktop_grant_test_guard WHERE marker=$1",1,p,&r,&err)&&vr_db_result_rows(r)==1;
    vr_db_result_free(r);if(!fixture){vr_db_pool_close(db);return 2;}
    char buf[65536];if(!fgets(buf,sizeof(buf),stdin)||!strchr(buf,'\n')){vr_db_pool_close(db);return 2;}
    yyjson_doc *doc=yyjson_read(buf,strlen(buf),0);vr_crypto_clear(buf,sizeof(buf));
    if(!doc){vr_db_pool_close(db);return 2;}
    yyjson_val *input=yyjson_doc_get_root(doc);
    char owner[65];if(!cookie_owner(db,input,owner))status(401);
    else if(eq(field(input,"op"),"create"))create(db,input,owner);
    else if(eq(field(input,"op"),"authorize"))status(authorize(db,input,owner));
    else status(400);
    vr_crypto_clear(owner,sizeof(owner));yyjson_doc_free(doc);vr_db_pool_close(db);return 0;
}
