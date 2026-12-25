#define _POSIX_C_SOURCE 200809L
#include "videoroll/stage_gateway_draft.h"
#include "videoroll/json.h"
#include "videoroll/curl_runtime.h"
#include <curl/curl.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BODY_CAP (2U*1024U*1024U)
#define HEADER_CAP (64U*1024U)
struct vr_stage_gateway_owner {
    vr_db_pool *db;
    vr_gateway_item exact;
    const char *base,*host,*numeric_peer,*token;
    unsigned short port;
    unsigned lease_seconds;
    bool secure;
    atomic_bool started; /* explicitly initialized false by a future qualified mint */
};
/* No native provider/credential/selection owner has been qualified or minted.
 * Constant false: not a compile switch, configuration setting or caller fact. */
static bool authority(const vr_stage_gateway_owner *o){(void)o;return false;}
static const char *stage_name(vr_gateway_stage s){
    switch(s){case VR_GATEWAY_SUBTITLE:return "subtitle";case VR_GATEWAY_DUBBING:return "dubbing";
    case VR_GATEWAY_PUBLISH:return "publish";default:return NULL;}
}
static bool uuid(const char a[37]){
    if(!a||a[36])return false;
    for(size_t i=0;i<36;i++){
        bool sep=i==8||i==13||i==18||i==23;
        if(sep?a[i]!='-':!a[i]||!strchr("0123456789abcdef",a[i]))return false;
    }
    return true;
}
static bool valid_item(const vr_gateway_item *i){return i&&uuid(i->task)&&uuid(i->workflow)&&uuid(i->job)&&uuid(i->lease)&&i->generation>0&&stage_name(i->stage);}
static bool same(const vr_gateway_item *a,const vr_gateway_item *b){
    return valid_item(a)&&valid_item(b)&&a->stage==b->stage&&a->generation==b->generation&&
        !strcmp(a->task,b->task)&&!strcmp(a->workflow,b->workflow)&&!strcmp(a->job,b->job)&&!strcmp(a->lease,b->lease);
}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static void wipe(void *p,size_t n){volatile unsigned char *s=p;while(n--)*s++=0;}
void vr_gateway_receipt_clear(vr_gateway_receipt *r){
    if(!r)return;
    if(r->private_response){wipe(r->private_response,r->response_length);free(r->private_response);}
    if(r->private_request){wipe(r->private_request,r->request_length);free(r->private_request);}
    memset(r,0,sizeof(*r));
}
static bool empty(const vr_gateway_receipt *r){return r&&!r->attempted&&r->state==VR_GATEWAY_HELD&&!r->http_status&&!r->private_response&&!r->response_length&&!r->private_request&&!r->request_length;}
static bool changed(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_error *e){
    vr_db_result *r=NULL;unsigned long affected=0;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&vr_db_result_affected_rows(r,&affected)&&affected==1;
    vr_db_result_free(r);return ok;
}
static bool shape(vr_db_result *r,size_t rows,size_t cols){return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==rows&&vr_db_result_columns(r)==cols;}
static bool query_true(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&shape(r,1,1);
    const char *v=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool lock(vr_db_transaction *tx,const char *sql,const char *id,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,1,&id,&r,e)&&shape(r,1,1);vr_db_result_free(r);return ok;
}
#define ITEM_FROM " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
#define ITEM_WHERE " WHERE t.id=$1::uuid AND w.id=$2::uuid AND j.id=$3::uuid AND j.lease_token=$4::uuid" \
    " AND j.stage=$5 AND j.generation=$6::int AND w.generation=j.generation AND w.task_id=t.id" \
    " AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status AND w.state='running'" \
    " AND (w.current_stage=j.stage OR (j.stage='dubbing' AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb)))" \
    " AND j.state='running' AND j.lease_until>clock_timestamp()" \
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)" \
    " AND (j.stage<>'publish' OR (t.source_license::text<>'unknown' AND t.stopped_status IS NULL" \
    " AND NOT (w.configuration ? 'after_render_publish') AND NOT (w.configuration ? 'bilibili_direct_v1')))"
#define ITEM_DTO "jsonb_build_object('job_id',j.id,'workflow_id',w.id,'task_id',t.id,'operation_key',j.operation_key,'payload',j.payload)"
static void params(const vr_gateway_item *i,char gen[16],const char *p[6]){
    snprintf(gen,16,"%" PRId32,i->generation);
    p[0]=i->task;p[1]=i->workflow;p[2]=i->job;p[3]=i->lease;p[4]=stage_name(i->stage);p[5]=gen;
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_error *e){
    vr_db_result *r=NULL;
    if(!vr_db_transaction_begin(db,tx,e))return false;
    bool ok=vr_db_transaction_query(*tx,"SET LOCAL statement_timeout='1s'",0,NULL,&r,e);vr_db_result_free(r);r=NULL;
    if(ok)ok=vr_db_transaction_query(*tx,"SET LOCAL lock_timeout='250ms'",0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
static bool snapshot(vr_db_pool *db,const vr_gateway_item *i,char **request,size_t *len,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    char gen[16];const char *p[6];params(i,gen,p);
    if(!begin(db,&tx,e)||!vr_db_transaction_query(tx,"SELECT CASE WHEN octet_length((" ITEM_DTO ")::text)<=2097152 THEN (" ITEM_DTO ")::text ELSE NULL END"
        ITEM_FROM ITEM_WHERE " AND j.operation_key IS NOT NULL",6,p,&r,e)||!shape(r,1,1))goto done;
    size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);if(!v||!n||n>BODY_CAP||memchr(v,0,n))goto done;
    *request=malloc(n+1);if(!*request)goto done;memcpy(*request,v,n);(*request)[n]=0;*len=n;ok=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
typedef struct {
    const vr_stage_gateway_owner *owner;
    vr_db_pool *db;
    const vr_gateway_item *item;
    const atomic_bool *cancelled;
    const char *request;
    char *body;
    size_t used,headers;
    struct sockaddr_storage pin;
    time_t next_heartbeat;
} transport;

static bool renew(transport *t,vr_error *e){
    vr_db_transaction *tx=NULL;bool ok=false;
    char gen[16],seconds[16];const char *p[8];params(t->item,gen,p);p[6]=t->request;
    snprintf(seconds,sizeof(seconds),"%u",t->owner->lease_seconds);p[7]=seconds;
    if(!begin(t->db,&tx,e)||
       !lock(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",t->item->task,e)||
       !lock(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",t->item->workflow,e)||
       !lock(tx,"SELECT id FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE",t->item->job,e)||
       !changed(tx,
        "UPDATE vr2_jobs dst SET lease_until=clock_timestamp()+($8::bigint*interval '1 second'),updated_at=now()"
        " WHERE dst.id=$3::uuid AND dst.lease_token=$4::uuid AND dst.state='running' AND dst.lease_until>clock_timestamp()"
        " AND dst.stage=$5 AND dst.generation=$6::int AND EXISTS(SELECT 1" ITEM_FROM ITEM_WHERE
        " AND " ITEM_DTO "=$7::jsonb)",8,p,e))goto done;
    if(t->item->stage==VR_GATEWAY_SUBTITLE){
        vr_db_result *r=NULL;bool wrote=vr_db_transaction_query(tx,
            "UPDATE subtitle_jobs s SET lease_until=j.lease_until,heartbeat_at=now() FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
            " WHERE s.id=j.id AND s.operation_key=j.operation_key AND s.lease_owner=$2::uuid::text"
            " AND j.id=$1::uuid AND j.lease_token=$2::uuid AND j.state='running' AND w.state='running' AND s.status::text='running'",
            2,(const char *const[]){t->item->job,t->item->lease},&r,e);vr_db_result_free(r);if(!wrote)goto done;
    }
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
done:
    if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool same_peer(transport *t,int family,const void *addr,unsigned short port){
    if(port!=t->owner->port||family!=t->pin.ss_family)return false;
    if(family==AF_INET)return !memcmp(addr,&((struct sockaddr_in *)&t->pin)->sin_addr,sizeof(struct in_addr));
    if(family==AF_INET6)return !memcmp(addr,&((struct sockaddr_in6 *)&t->pin)->sin6_addr,sizeof(struct in6_addr));
    return false;
}
static curl_socket_t open_socket(void *ctx,curlsocktype purpose,struct curl_sockaddr *addr){
    transport *t=ctx;if(!alive(t->cancelled)||purpose!=CURLSOCKTYPE_IPCXN||addr->socktype!=SOCK_STREAM)return CURL_SOCKET_BAD;
    bool pin=false;
    if(addr->family==AF_INET&&addr->addrlen>=sizeof(struct sockaddr_in)){
        const struct sockaddr_in *a=(const struct sockaddr_in *)&addr->addr;pin=same_peer(t,AF_INET,&a->sin_addr,ntohs(a->sin_port));
    }else if(addr->family==AF_INET6&&addr->addrlen>=sizeof(struct sockaddr_in6)){
        const struct sockaddr_in6 *a=(const struct sockaddr_in6 *)&addr->addr;pin=!a->sin6_scope_id&&same_peer(t,AF_INET6,&a->sin6_addr,ntohs(a->sin6_port));
    }
    if(!pin)return CURL_SOCKET_BAD;
    return socket(addr->family,addr->socktype|SOCK_CLOEXEC,addr->protocol);
}
static size_t body_cb(char *p,size_t n,size_t count,void *ctx){
    transport *t=ctx;if(!alive(t->cancelled)||(n&&count>SIZE_MAX/n))return 0;
    size_t bytes=n*count;if(bytes>BODY_CAP-t->used)return 0;
    memcpy(t->body+t->used,p,bytes);t->used+=bytes;t->body[t->used]=0;return bytes;
}
static size_t header_cb(char *p,size_t n,size_t count,void *ctx){
    (void)p;transport *t=ctx;if(!alive(t->cancelled)||(n&&count>SIZE_MAX/n))return 0;
    size_t bytes=n*count;if(bytes>HEADER_CAP-t->headers)return 0;t->headers+=bytes;return bytes;
}
static int progress(void *ctx,curl_off_t dt,curl_off_t dn,curl_off_t ut,curl_off_t un){
    (void)dt;(void)dn;(void)ut;(void)un;transport *t=ctx;
    struct timespec now;if(!alive(t->cancelled)||clock_gettime(CLOCK_MONOTONIC,&now))return 1;
    if(now.tv_sec>=t->next_heartbeat){vr_error e={0};if(!renew(t,&e))return 1;t->next_heartbeat=now.tv_sec+30;}
    return 0;
}
static bool safe_base(const vr_stage_gateway_owner *o,char url[2048],char resolve[512],transport *t){
    if(!o->base||!o->host||!o->numeric_peer||!o->port||!o->token||strlen(o->base)>1700||strlen(o->host)>253)return false;
    size_t token=strlen(o->token);if(token<32||token>2048)return false;
    for(size_t i=0;i<token;i++)if((unsigned char)o->token[i]<0x21||(unsigned char)o->token[i]>0x7e)return false;
    if(inet_pton(AF_INET,o->numeric_peer,&((struct sockaddr_in *)&t->pin)->sin_addr)==1)t->pin.ss_family=AF_INET;
    else if(inet_pton(AF_INET6,o->numeric_peer,&((struct sockaddr_in6 *)&t->pin)->sin6_addr)==1)t->pin.ss_family=AF_INET6;
    else return false;
    CURLU *u=curl_url();char *scheme=NULL,*host=NULL,*port=NULL,*path=NULL,*part=NULL;bool ok=false;
    if(!u||curl_url_set(u,CURLUPART_URL,o->base,0)||curl_url_get(u,CURLUPART_SCHEME,&scheme,0)||
       curl_url_get(u,CURLUPART_HOST,&host,0)||curl_url_get(u,CURLUPART_PORT,&port,CURLU_DEFAULT_PORT)||
       curl_url_get(u,CURLUPART_PATH,&path,0)||strcmp(host,o->host))goto done;
    /* Reject inherited URL credentials, redirects/base query/fragment and
     * noncanonical path bytes; owner holds exact configured canonical base. */
    const CURLUPart forbidden[]={CURLUPART_USER,CURLUPART_PASSWORD,CURLUPART_OPTIONS,CURLUPART_QUERY,CURLUPART_FRAGMENT,CURLUPART_ZONEID};
    const CURLUcode absent[]={CURLUE_NO_USER,CURLUE_NO_PASSWORD,CURLUE_NO_OPTIONS,CURLUE_NO_QUERY,CURLUE_NO_FRAGMENT,CURLUE_NO_ZONEID};
    for(size_t i=0;i<sizeof(forbidden)/sizeof(*forbidden);i++){
        if(curl_url_get(u,forbidden[i],&part,0)!=absent[i]||part)goto done;
    }
    char portstr[8];snprintf(portstr,sizeof(portstr),"%hu",o->port);if(strcmp(port,portstr))goto done;
    if(o->secure){
        if(strcmp(scheme,"https"))goto done;
        /* HTTPS owner pin is private trusted resolver output, not a user URL.
         * Strict lower DNS name subset; IP SAN endpoints held for later. */
        if(strspn(host,"abcdefghijklmnopqrstuvwxyz0123456789.-")!=strlen(host)||!strchr(host,'.'))goto done;
    }else{
        if(strcmp(scheme,"http")||
           !((!strcmp(host,"127.0.0.1")&&!strcmp(o->numeric_peer,"127.0.0.1"))||
             (!strcmp(host,"[::1]")&&!strcmp(o->numeric_peer,"::1"))))goto done;
        const char *literal=!strcmp(host,"127.0.0.1")?"http://127.0.0.1:":"http://[::1]:";
        if(strncmp(o->base,literal,strlen(literal)))goto done;
    }
    for(size_t i=0;path[i];i++)if(!strchr("/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.",path[i]))goto done;
    if(strstr(path,"//")||strstr(path,"/../")||strstr(path,"/./")||strstr(o->base,"%"))goto done;
    size_t n=strlen(o->base);while(n&&o->base[n-1]=='/')n--;
    int wrote=snprintf(url,2048,"%.*s/v2/stages/%s",(int)n,o->base,stage_name(t->item->stage));
    if(wrote<=0||wrote>=2048)goto done;
    /* Require curl's canonical absolute URI exactly as produced by owner. */
    if(curl_url_set(u,CURLUPART_URL,url,0)||curl_url_get(u,CURLUPART_URL,&part,0)||strcmp(url,part))goto done;
    curl_free(part);part=NULL;
    resolve[0]=0;
    if(o->secure){
        wrote=snprintf(resolve,512,t->pin.ss_family==AF_INET6?"%s:%hu:[%s]":"%s:%hu:%s",host,o->port,o->numeric_peer);
        if(wrote<=0||wrote>=512)goto done;
    }
    ok=true;
done:
    curl_free(part);curl_free(scheme);curl_free(host);curl_free(port);curl_free(path);curl_url_cleanup(u);return ok;
}
static bool append(struct curl_slist **list,const char *value){
    struct curl_slist *next=curl_slist_append(*list,value);if(!next)return false;*list=next;return true;
}
static void free_headers(struct curl_slist *list){
    for(struct curl_slist *p=list;p;p=p->next)if(p->data)wipe(p->data,strlen(p->data));
    curl_slist_free_all(list);
}
static bool wire(transport *t,const char *url,const char *resolve,size_t length,vr_gateway_receipt *r){
    CURL *c=curl_easy_init();struct curl_slist *headers=NULL,*pins=NULL;bool ok=false;
    char token[2100];int n=snprintf(token,sizeof(token),"x-videoroll-v2-internal-token: %s",t->owner->token);
    if(!c||n<=0||(size_t)n>=sizeof(token)||!append(&headers,token)||!append(&headers,"Content-Type: application/json")||
       !append(&headers,"Expect:")||(*resolve&&!append(&pins,resolve)))goto done;
#define OPT(k,v) do{if(curl_easy_setopt(c,k,v)!=CURLE_OK)goto done;}while(0)
    OPT(CURLOPT_URL,url);OPT(CURLOPT_PROTOCOLS_STR,t->owner->secure?"https":"http");
    OPT(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);OPT(CURLOPT_FOLLOWLOCATION,0L);OPT(CURLOPT_PROXY,"");
    OPT(CURLOPT_NETRC,CURL_NETRC_IGNORED);OPT(CURLOPT_SSL_VERIFYPEER,1L);OPT(CURLOPT_SSL_VERIFYHOST,2L);
    OPT(CURLOPT_NOSIGNAL,1L);OPT(CURLOPT_TIMEOUT_MS,240000L);OPT(CURLOPT_CONNECTTIMEOUT_MS,20000L);
    OPT(CURLOPT_FRESH_CONNECT,1L);OPT(CURLOPT_FORBID_REUSE,1L);OPT(CURLOPT_HTTPHEADER,headers);
    if(pins)OPT(CURLOPT_RESOLVE,pins);
    OPT(CURLOPT_OPENSOCKETFUNCTION,open_socket);OPT(CURLOPT_OPENSOCKETDATA,t);
    OPT(CURLOPT_POST,1L);OPT(CURLOPT_POSTFIELDS,t->request);OPT(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)length);
    OPT(CURLOPT_WRITEFUNCTION,body_cb);OPT(CURLOPT_WRITEDATA,t);OPT(CURLOPT_HEADERFUNCTION,header_cb);OPT(CURLOPT_HEADERDATA,t);
    OPT(CURLOPT_NOPROGRESS,0L);OPT(CURLOPT_XFERINFOFUNCTION,progress);OPT(CURLOPT_XFERINFODATA,t);
#undef OPT
    if(!alive(t->cancelled))goto done;
    /* Perform may already have delivered the credential and irreversible
     * request even if TLS/body/lease/timeout later fails. Never replay. */
    r->attempted=true;r->state=VR_GATEWAY_DISPATCH_UNKNOWN;
    CURLcode rc=curl_easy_perform(c);char *peer=NULL,*effective=NULL;long port=0,verify=-1;
    if(curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&r->http_status)!=CURLE_OK||rc!=CURLE_OK||
       curl_easy_getinfo(c,CURLINFO_PRIMARY_IP,&peer)!=CURLE_OK||curl_easy_getinfo(c,CURLINFO_PRIMARY_PORT,&port)!=CURLE_OK||
       curl_easy_getinfo(c,CURLINFO_EFFECTIVE_URL,&effective)!=CURLE_OK||!peer||!effective||strcmp(effective,url)||
       port<=0||port>65535||!alive(t->cancelled))goto done;
    if(t->owner->secure&&(curl_easy_getinfo(c,CURLINFO_SSL_VERIFYRESULT,&verify)!=CURLE_OK||verify))goto done;
    unsigned char bytes[16];if(inet_pton(t->pin.ss_family,peer,bytes)!=1||!same_peer(t,t->pin.ss_family,bytes,(unsigned short)port))goto done;
    ok=true;
done:
    curl_easy_cleanup(c);free_headers(headers);curl_slist_free_all(pins);wipe(token,sizeof(token));return ok;
}
/* Conservative whole frame bound before parsing. Independent JSON parser
 * still validates string escapes, matching delimiters and complete syntax. */
static bool depth_ok(const char *v,size_t n){
    unsigned depth=0;bool string=false,escape=false;
    for(size_t k=0;k<n;k++){
        char c=v[k];
        if(string){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')string=false;continue;}
        if(c=='"')string=true;
        else if(c=='{'||c=='['){if(++depth>127)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !depth&&!string&&!escape;
}
static bool exact_text(const char *v,size_t n,const char *s){return v&&n==strlen(s)&&!memcmp(v,s,n);}
static bool parse_response(const transport *t,long status,vr_gateway_state *state,char ticket[1025],vr_error *e){
    vr_json_document *d=NULL;bool ok=false;const char *text=NULL;size_t n=0;
    if(status<200||status>=300||!depth_ok(t->body,t->used)||!vr_json_parse(t->body,t->used,BODY_CAP,&d,e)||!vr_json_root_is_object(d))goto done;
    const char *fields[]={"status","result","ticket","detail"};
    for(size_t i=0;i<4;i++)if(vr_json_object_key_count(d,fields[i])>1)goto done;
    for(size_t i=2;i<4;i++)if(vr_json_object_has(d,fields[i])&&!vr_json_object_is_null(d,fields[i])&&
        !vr_json_object_string(d,fields[i],&text,&n))goto done;
    if(!vr_json_object_string(d,"status",&text,&n))goto done;
    if(exact_text(text,n,"accepted")){
        if(!vr_json_object_string(d,"ticket",&text,&n)||!n||n>1024||memchr(text,0,n)||
           (n>=13&&!memcmp(text,"native-batch:",13)))goto done;
        memcpy(ticket,text,n);ticket[n]=0;*state=VR_GATEWAY_AWAITING;
    }else if(status!=202&&exact_text(text,n,"completed")){
        if(t->item->stage==VR_GATEWAY_PUBLISH){
            vr_json_value result=vr_json_object_get_value(d,vr_json_root_value(d),"result");
            bool confirmed=false;
            if(!vr_json_value_is_object(d,result)||
               !vr_json_value_is_bool(d,vr_json_object_get_last_value(d,result,"confirmed"),&confirmed)||!confirmed)goto done;
            vr_json_value id=vr_json_object_get_last_value(d,result,"bvid");
            if(!id)id=vr_json_object_get_last_value(d,result,"external_id");
            if(!vr_json_value_is_string(d,id,&text,&n)||n<6||n>200)goto done;
        }
        *state=VR_GATEWAY_COMPLETED_HELD;
    }else if(status!=202&&exact_text(text,n,"skipped"))*state=VR_GATEWAY_SKIPPED_HELD;
    else goto done;
    ok=true;
done:
    vr_json_document_free(d);return ok;
}
static bool await_ticket(transport *t,const char *ticket,vr_gateway_receipt *r,vr_error *e){
    vr_db_transaction *tx=NULL;bool ok=false;char gen[16];const char *p[7];params(t->item,gen,p);p[6]=t->request;
    const vr_gateway_item *i=t->item;
    if(!begin(t->db,&tx,e)||!lock(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",i->task,e)||
       !lock(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",i->workflow,e)||
       !lock(tx,"SELECT id FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE",i->job,e)||
       !query_true(tx,"SELECT EXISTS(SELECT 1" ITEM_FROM ITEM_WHERE " AND " ITEM_DTO "=$7::jsonb)",7,p,e))goto done;
    if(!alive(t->cancelled)||!changed(tx,
        "UPDATE vr2_jobs SET state='awaiting',external_ticket=$3,lease_token=NULL,lease_until=NULL,updated_at=now()"
        " WHERE id=$1::uuid AND state='running' AND lease_token=$2::uuid AND lease_until>clock_timestamp()",
        3,(const char *const[]){i->job,i->lease,ticket},e)||
       !changed(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.awaiting',jsonb_build_object('ticket',$3::text))",
        3,(const char *const[]){i->workflow,i->job,ticket},e)||
       !query_true(tx,"SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " JOIN tasks t ON t.id=j.task_id WHERE t.id=$1::uuid AND w.id=$2::uuid AND j.id=$3::uuid"
        " AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status AND w.task_id=t.id AND w.state='running'"
        " AND j.generation=$4::int AND w.generation=j.generation AND j.stage=$5 AND j.state='awaiting'"
        " AND (w.current_stage=j.stage OR (j.stage='dubbing' AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb)))"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)"
        " AND j.external_ticket=$6 AND j.lease_token IS NULL AND j.lease_until IS NULL"
        " AND " ITEM_DTO "=$7::jsonb AND EXISTS(SELECT 1 FROM workflow_events e WHERE e.job_id=j.id AND e.workflow_id=w.id"
        " AND e.kind='job.awaiting' AND e.details=jsonb_build_object('ticket',$6::text)))",
        7,(const char *const[]){i->task,i->workflow,i->job,gen,stage_name(i->stage),ticket,t->request},e))goto done;
    if(!alive(t->cancelled))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;r->state=ok?VR_GATEWAY_AWAITING:VR_GATEWAY_COMMIT_UNKNOWN;
done:
    if(tx)vr_db_transaction_rollback(tx);return ok;
}
/* B202 only the ordinary nonparallel Subtitle/Dubbing settlement. Rust
 * dynamic parallel, post-publication, render handoff and Publish owner paths
 * must never be silently converted to the ordinary next stage. */
static const char simple_policy[]=
    "WITH selected AS (SELECT w.configuration c,COALESCE((SELECT value_json FROM app_settings"
    " WHERE key='subtitle.auto_profile'),'{}'::jsonb) profile FROM vr2_workflows w WHERE w.id=$1::uuid),"
    " opts AS MATERIALIZED (SELECT c,profile,COALESCE(c->'auto_publish_platforms',profile->'auto_publish_platforms','[]'::jsonb) platforms,"
    " COALESCE(CASE WHEN jsonb_typeof(c->'auto_publish')='boolean' THEN (c->>'auto_publish')::boolean END,"
    " CASE WHEN jsonb_typeof(profile->'auto_publish')='boolean' THEN (profile->>'auto_publish')::boolean END,true) AS enabled,"
    " COALESCE(CASE WHEN jsonb_typeof(c#>'{dubbing,enabled}')='boolean' THEN (c#>>'{dubbing,enabled}')::boolean END,"
    " CASE WHEN jsonb_typeof(c->'auto_dub_p2')='boolean' THEN (c->>'auto_dub_p2')::boolean END,"
    " profile->'auto_dub_p2'='true'::jsonb,false) AS dub_enabled FROM selected)"
    " SELECT EXISTS(SELECT 1 FROM opts WHERE jsonb_typeof(c)='object'"
    " AND NOT COALESCE(c->'parallel_echo'='true'::jsonb,false) AND NOT COALESCE(c->'parallel_youdub'='true'::jsonb,false)"
    " AND NOT(c ?| ARRAY['after_render_publish','bilibili_direct_v1','auto_publish_dubbing_job_id','post_publish_p2','source_recovery',"
    " 'selective_retranslate','subtitle_resume_plan'])"
    " AND NOT COALESCE(c->'manual_download_only'='true'::jsonb,false)"
    " AND ($2::text='dubbing' OR CASE WHEN jsonb_typeof(platforms)='array' THEN"
    " jsonb_array_length(platforms)<=4 AND NOT EXISTS(SELECT 1 FROM jsonb_array_elements(platforms) v"
    " WHERE v NOT IN ('\"bilibili\"'::jsonb,'\"douyin\"'::jsonb,'\"xiaohongshu\"'::jsonb,'\"kuaishou\"'::jsonb))"
    " AND NOT (dub_enabled AND (NOT enabled OR jsonb_array_length(platforms)=0 OR"
    " NOT EXISTS(SELECT 1 FROM jsonb_array_elements(platforms) v WHERE v<>'\"bilibili\"'::jsonb))) ELSE false END))";

typedef enum {SETTLE_HELD,SETTLE_COMMITTED,SETTLE_REPLAY,SETTLE_UNKNOWN} settle_state;
static bool changed_count(vr_db_transaction *tx,const char *sql,int n,const char *const p[],unsigned long *count,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&vr_db_result_affected_rows(r,count);
    vr_db_result_free(r);return ok;
}
/* Use exact owned response/result frame; normalize only serde Value nested
 * last-wins, not wrapper duplicate recognized fields. A wrapper avoids
 * coercing scalar/array/null result into an object. */
static bool result_wrapper(vr_json_document *d,bool callback,vr_gateway_state state,char **json,size_t *length,vr_error *e){
    vr_json_document *out=NULL;bool ok=false;vr_json_value root=vr_json_root_value(d);
    if(!json||*json||!length||!vr_json_parse("{}",2,2,&out,e))goto done;
    vr_json_value result=vr_json_object_get_value(d,root,"result");
    if(!callback&&state==VR_GATEWAY_SKIPPED_HELD){
        const char *reason="skipped by configuration";size_t n=strlen(reason);
        vr_json_value detail=vr_json_object_get_value(d,root,"detail");
        if(detail&&!vr_json_value_is_null(d,detail)&&!vr_json_value_is_string(d,detail,&reason,&n))goto done;
        /* Immediate skip result is an object. Wrap it after construction. */
        vr_json_document *skip=NULL,*immutable=NULL;
        char *encoded=NULL;size_t encoded_len=0;
        if(!vr_json_parse("{}",2,2,&skip,e))goto done;
        /* vr_json_root_value has no mutable-node handle. Serialize and
         * parse the actual projected object before copying its root;
         * a NULL root would otherwise insert JSON null as the result. */
        ok=vr_json_object_set_string(skip,"skipped",reason,n,e)&&
           vr_json_write(skip,&encoded,&encoded_len,e)&&encoded_len<=BODY_CAP&&
           vr_json_parse(encoded,encoded_len,BODY_CAP,&immutable,e)&&vr_json_root_is_object(immutable)&&
           vr_json_object_copy_value_last(out,"result",immutable,vr_json_root_value(immutable),e);
        if(encoded){wipe(encoded,encoded_len);free(encoded);}
        vr_json_document_free(immutable);vr_json_document_free(skip);if(!ok)goto done;
    }else if(!callback&&(!result||vr_json_value_is_null(d,result))){
        vr_json_document *empty_result=NULL;
        if(!vr_json_parse("{}",2,2,&empty_result,e))goto done;
        ok=vr_json_object_copy_value_last(out,"result",empty_result,vr_json_root_value(empty_result),e);
        vr_json_document_free(empty_result);if(!ok)goto done;
    }else if(!result||!vr_json_object_copy_value_last(out,"result",d,result,e))goto done;
    ok=vr_json_write(out,json,length,e)&&*length<=BODY_CAP;
done:
    vr_json_document_free(out);
    if(!ok&&json&&*json){wipe(*json,*length);free(*json);*json=NULL;*length=0;}
    return ok;
}
static settle_state settle_simple(vr_db_pool *db,const vr_gateway_item *i,const char *request,const char *ticket,
    const char *result,const atomic_bool *cancelled,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;settle_state state=SETTLE_HELD;
    char *compat_expected=NULL,*old_ticket=NULL,*old_dto=NULL;size_t compat_len=0,ticket_len=0,dto_len=0;
    bool mutation_attempted=false,compat_present=false;
    if(!db||!valid_item(i)||i->stage==VR_GATEWAY_PUBLISH||!result||((request==NULL)==(ticket==NULL))||!alive(cancelled))return state;
    const char *stage=stage_name(i->stage),*next=i->stage==VR_GATEWAY_SUBTITLE?"render":"publish";
    char gen[16];const char *p[7];params(i,gen,p);p[6]=request;
    if(!begin(db,&tx,e)||!lock(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",i->task,e)||
       !lock(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",i->workflow,e)||
       !lock(tx,"SELECT id FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE",i->job,e))goto done;
    if(ticket){
        /* Rust identical succeeded replay precedes parent running/canceled check. */
        if(!vr_db_transaction_query(tx,
            "SELECT j.state,j.external_ticket=$6::text,COALESCE(j.result=($7::jsonb->'result'),false)"
            " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.id=$3::uuid"
            " AND j.task_id=$1::uuid AND j.workflow_id=$2::uuid AND w.task_id=j.task_id AND j.stage=$4 AND j.generation=$5::int",
            7,(const char *const[]){i->task,i->workflow,i->job,stage,gen,ticket,result},&r,e)||!shape(r,1,3))goto done;
        const char *prior=vr_db_result_value(r,0,0,NULL),*matched=vr_db_result_value(r,0,1,NULL),*equal=vr_db_result_value(r,0,2,NULL);
        if(!prior||!matched||strcmp(matched,"t")||!equal)goto done;
        if(!strcmp(prior,"succeeded")){if(!strcmp(equal,"t"))state=SETTLE_REPLAY;goto done;}
        if(strcmp(prior,"awaiting"))goto done;
        vr_db_result_free(r);r=NULL;
        if(!query_true(tx,"SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
            " WHERE j.id=$3::uuid AND j.task_id=$1::uuid AND j.workflow_id=$2::uuid AND j.stage=$4"
            " AND j.generation=$5::int AND j.external_ticket=$6 AND j.state='awaiting' AND j.lease_token IS NULL AND j.lease_until IS NULL"
            " AND w.task_id=t.id AND w.generation=j.generation AND w.state='running' AND w.current_stage=j.stage"
            " AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status"
            " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation))",
            6,(const char *const[]){i->task,i->workflow,i->job,stage,gen,ticket},e))goto done;
    }else if(!query_true(tx,"SELECT EXISTS(SELECT 1" ITEM_FROM ITEM_WHERE
        " AND w.current_stage=j.stage AND " ITEM_DTO "=$7::jsonb)",7,p,e))goto done;
    /* Bind final ticket even for immediate completion of a historical
     * running row. The transition does not write external_ticket. */
    if(!vr_db_transaction_query(tx,"SELECT j.external_ticket,(" ITEM_DTO ")::text" ITEM_FROM
        " WHERE j.id=$1::uuid",1,(const char *const[]){i->job},&r,e)||!shape(r,1,2))goto done;
    const char *dto=vr_db_result_value(r,0,1,&dto_len);
    if(!dto||!dto_len||dto_len>BODY_CAP||memchr(dto,0,dto_len))goto done;
    old_dto=malloc(dto_len+1);if(!old_dto)goto done;
    memcpy(old_dto,dto,dto_len);old_dto[dto_len]=0;
    const char *previous_ticket=vr_db_result_value(r,0,0,&ticket_len);
    if(previous_ticket){
        if(ticket_len>1024||memchr(previous_ticket,0,ticket_len))goto done;
        old_ticket=malloc(ticket_len+1);if(!old_ticket)goto done;
        memcpy(old_ticket,previous_ticket,ticket_len);old_ticket[ticket_len]=0;
    }
    vr_db_result_free(r);r=NULL;
    /* Dynamic first Subtitle parallel creation is deliberately held when
     * original policy would enable it. Existing parallel/postpub config and
     * Index-Echo are also held, not silently rendered/published. */
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if((backend&&!strcmp(backend,"index-echo"))||
       !query_true(tx,simple_policy,2,(const char *const[]){i->workflow,stage},e))goto done;
    if(i->stage==VR_GATEWAY_DUBBING&&!query_true(tx,
        "SELECT NOT EXISTS(SELECT 1 FROM render_executions WHERE job_id=$1::uuid AND runtime_engine='rust-v2' AND mode='dub_burn_in')"
        " AND NOT COALESCE(($2::jsonb->'result'->'mode')='\"dub_burn_in\"'::jsonb,false)",
        2,(const char *const[]){i->job,result},e))goto done;
    if(i->stage==VR_GATEWAY_SUBTITLE){
        /* Rust compat update is optional if no matching job+operation key;
         * if present, prove physical row and exact poststate. */
        if(!vr_db_transaction_query(tx,"SELECT jsonb_set(s.request_json,'{artifacts}',COALESCE(s.request_json->'artifacts','{}'::jsonb)"
            " || CASE WHEN $2::jsonb->'result'->'no_speech'='true'::jsonb THEN '{\"no_speech_detected\":true}'::jsonb ELSE '{}'::jsonb END)::text"
            " FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id WHERE j.id=$1::uuid AND s.operation_key=j.operation_key FOR UPDATE OF s",
            2,(const char *const[]){i->job,result},&r,e)||vr_db_result_type(r)!=VR_DB_RESULT_ROWS||
            vr_db_result_columns(r)!=1||vr_db_result_rows(r)>1)goto done;
        size_t expected=vr_db_result_rows(r);compat_present=expected!=0;
        if(expected){
            const char *projected=vr_db_result_value(r,0,0,&compat_len);
            if(!projected||!compat_len||compat_len>BODY_CAP||memchr(projected,0,compat_len))goto done;
            compat_expected=malloc(compat_len+1);if(!compat_expected)goto done;
            memcpy(compat_expected,projected,compat_len);compat_expected[compat_len]=0;
        }
        vr_db_result_free(r);r=NULL;unsigned long count=0;
        if(!alive(cancelled))goto done;
        mutation_attempted=true;
        if(!changed_count(tx,"UPDATE subtitle_jobs s SET status='succeeded',progress=100,error_message=NULL,"
            " request_json=jsonb_set(s.request_json,'{artifacts}',COALESCE(s.request_json->'artifacts','{}'::jsonb)"
            " || CASE WHEN $2::jsonb->'result'->'no_speech'='true'::jsonb THEN '{\"no_speech_detected\":true}'::jsonb ELSE '{}'::jsonb END),"
            " lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now()"
            " FROM vr2_jobs j WHERE s.id=j.id AND j.id=$1::uuid AND s.operation_key=j.operation_key",
            2,(const char *const[]){i->job,result},&count,e)||count!=expected)goto done;
        if(expected&&!query_true(tx,"SELECT EXISTS(SELECT 1 FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id"
            " WHERE j.id=$1::uuid AND s.operation_key=j.operation_key AND s.status::text='succeeded'"
            " AND s.progress=100 AND s.error_message IS NULL AND s.lease_owner IS NULL AND s.lease_until IS NULL AND s.heartbeat_at IS NULL"
            " AND s.request_json=$3::jsonb"
            " AND (NOT COALESCE($2::jsonb->'result'->'no_speech'='true'::jsonb,false)"
            " OR s.request_json->'artifacts'->'no_speech_detected'='true'::jsonb))",
            3,(const char *const[]){i->job,result,compat_expected},e))goto done;
    }
    if(!alive(cancelled))goto done;
    mutation_attempted=true;
    if(!changed(tx,
        "UPDATE vr2_jobs SET state='succeeded',result=$2::jsonb->'result',last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
        " WHERE id=$1::uuid AND (($3::text IS NOT NULL AND state='awaiting' AND external_ticket=$3 AND lease_token IS NULL AND lease_until IS NULL)"
        " OR ($3::text IS NULL AND state='running' AND lease_token=$4::uuid AND lease_until>clock_timestamp()))",
        4,(const char *const[]){i->job,result,ticket,i->lease},e)||
       !changed(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.succeeded',jsonb_build_object('stage',stage,'result',result) FROM vr2_jobs WHERE id=$1::uuid",
        1,(const char *const[]){i->job},e))goto done;
    unsigned long inserted=0;const char *attempts=i->stage==VR_GATEWAY_SUBTITLE?"5":"1";
    if(!changed_count(tx,"INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$3,$4::int,'vr2:'||$1::text||':'||$3||':'||$4::text,'{}'::jsonb,$5::int,'rust-v2')"
        " ON CONFLICT(operation_key) DO NOTHING",5,(const char *const[]){i->workflow,i->task,next,gen,attempts},&inserted,e)||inserted>1||
       !query_true(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE workflow_id=$1::uuid AND task_id=$2::uuid"
        " AND stage=$3 AND generation=$4::int AND operation_key='vr2:'||$1::text||':'||$3||':'||$4::text"
        " AND runtime_engine='rust-v2' AND status='pending' AND request_json='{}'::jsonb AND max_attempts=$5::int"
        " AND attempt_count=0 AND lease_token IS NULL AND lease_until IS NULL AND lease_owner IS NULL AND result_json IS NULL AND external_ticket IS NULL)",
        5,(const char *const[]){i->workflow,i->task,next,gen,attempts},e)||
       !changed(tx,"UPDATE vr2_workflows SET current_stage=$2,updated_at=now() WHERE id=$1::uuid AND state='running'",
        2,(const char *const[]){i->workflow,next},e))goto done;
    if(!alive(cancelled)||!query_true(tx,
        "SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
        " WHERE j.id=$1::uuid AND w.id=$2::uuid AND t.id=$3::uuid AND w.task_id=t.id AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status"
        " AND j.generation=$4::int AND w.generation=j.generation AND j.stage=$5 AND w.state='running' AND w.current_stage=$6"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)"
        " AND j.state='succeeded' AND j.result=($7::jsonb->'result') AND j.last_error IS NULL AND j.finished_at IS NOT NULL"
        " AND j.lease_token IS NULL AND j.lease_until IS NULL AND j.external_ticket IS NOT DISTINCT FROM $8::text"
        " AND " ITEM_DTO "=$10::jsonb"
        " AND EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id AND e.kind='job.succeeded'"
        " AND e.details=jsonb_build_object('stage',j.stage,'result',j.result))"
        " AND EXISTS(SELECT 1 FROM operation_inbox next WHERE next.workflow_id=w.id AND next.task_id=t.id AND next.stage=$6"
        " AND next.generation=w.generation AND next.runtime_engine='rust-v2' AND next.status='pending' AND next.operation_key='vr2:'||w.id::text||':'||$6||':'||w.generation::text"
        " AND next.request_json='{}'::jsonb AND next.max_attempts=$9::int AND next.attempt_count=0 AND next.lease_token IS NULL AND next.lease_until IS NULL AND next.lease_owner IS NULL AND next.result_json IS NULL AND next.external_ticket IS NULL"
        " AND next.last_error IS NULL AND next.started_at IS NULL AND next.finished_at IS NULL AND next.heartbeat_at IS NULL))",
        10,(const char *const[]){i->job,i->workflow,i->task,gen,stage,next,result,old_ticket,attempts,old_dto},e))goto done;
    /* Recheck the exact optional compat row after every remaining mutation.
     * A trigger or noncompliant writer creating/removing/changing it is held
     * as uncertain settlement, not a known rollback. */
    if(i->stage==VR_GATEWAY_SUBTITLE&&!query_true(tx,
        "SELECT CASE WHEN $3::boolean THEN EXISTS(SELECT 1 FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id"
        " WHERE j.id=$1::uuid AND s.operation_key=j.operation_key AND s.status::text='succeeded' AND s.progress=100"
        " AND s.error_message IS NULL AND s.lease_owner IS NULL AND s.lease_until IS NULL AND s.heartbeat_at IS NULL"
        " AND s.request_json=$2::jsonb) ELSE NOT EXISTS(SELECT 1 FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id"
        " WHERE j.id=$1::uuid AND s.operation_key=j.operation_key) END",
        3,(const char *const[]){i->job,compat_expected,compat_present?"true":"false"},e))goto done;
    state=vr_db_transaction_commit(tx,e)?SETTLE_COMMITTED:SETTLE_UNKNOWN;tx=NULL;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    /* Rollback has no receipt; after any mutation was attempted, even an
     * affected-row failure does not prove a known no-effect outcome. */
    if(state==SETTLE_HELD&&mutation_attempted)state=SETTLE_UNKNOWN;
    if(compat_expected){wipe(compat_expected,compat_len);free(compat_expected);}
    if(old_ticket){wipe(old_ticket,ticket_len);free(old_ticket);}
    if(old_dto){wipe(old_dto,dto_len);free(old_dto);}
    return state;
}
struct vr_gateway_callback_owner {
    vr_db_pool *db;
    vr_gateway_item exact;
    const char *ticket,*frame;
    size_t frame_length;
    atomic_bool consumed;
};
/* Separate from outbound gateway owner, raw authenticated callback still
 * has no mint or route. Never treat a public receipt or caller frame as one. */
static bool callback_authority(const vr_gateway_callback_owner *owner){(void)owner;return false;}
bool vr_gateway_callback_run(vr_gateway_callback_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_gateway_callback_result *out,vr_error *e){
    if(!callback_authority(o)){vr_error_set(e,VR_ERROR_UNAVAILABLE,"native callback owner not qualified");return false;}
    if(!o||!db||db!=o->db||!valid_item(&o->exact)||o->exact.stage==VR_GATEWAY_PUBLISH||!out||
       *out!=VR_GATEWAY_CALLBACK_HELD||!e||!alive(cancelled)||!o->ticket||!o->frame||!o->frame_length||
       o->frame_length>BODY_CAP){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid callback owner");return false;}
    bool unused=false;if(!atomic_compare_exchange_strong(&o->consumed,&unused,true))return false;
    size_t ticket_len=strlen(o->ticket),n=0,result_len=0;const char *ticket=NULL;
    vr_json_document *d=NULL;char *result=NULL;bool ok=false;
    if(!ticket_len||ticket_len>1024||!strncmp(o->ticket,"native-batch:",13)||!depth_ok(o->frame,o->frame_length)||
       !vr_json_parse(o->frame,o->frame_length,BODY_CAP,&d,e)||!vr_json_root_is_object(d)||
       vr_json_object_key_count(d,"ticket")!=1||vr_json_object_key_count(d,"result")!=1||
       !vr_json_object_string(d,"ticket",&ticket,&n)||n!=ticket_len||memcmp(ticket,o->ticket,n)||
       !result_wrapper(d,true,VR_GATEWAY_COMPLETED_HELD,&result,&result_len,e))goto done;
    switch(settle_simple(db,&o->exact,NULL,o->ticket,result,cancelled,e)){
        case SETTLE_COMMITTED:*out=VR_GATEWAY_CALLBACK_COMMITTED;ok=true;break;
        case SETTLE_REPLAY:*out=VR_GATEWAY_CALLBACK_REPLAY;ok=true;break;
        case SETTLE_UNKNOWN:*out=VR_GATEWAY_CALLBACK_SETTLEMENT_UNKNOWN;break;
        default:break;
    }
done:
    if(result){wipe(result,result_len);free(result);}vr_json_document_free(d);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_CONFLICT,"gateway callback settlement held");
    return ok;
}

bool vr_gateway_stage_run(vr_stage_gateway_owner *o,vr_db_pool *db,const vr_gateway_item *i,const atomic_bool *cancelled,
    vr_gateway_receipt *r,vr_error *e){
    if(!authority(o)){vr_error_set(e,VR_ERROR_UNAVAILABLE,"native stage gateway owner not qualified");return false;}
    if(!o||!db||db!=o->db||!valid_item(i)||!same(i,&o->exact)||!empty(r)||!e||!alive(cancelled)||
       o->lease_seconds<30||o->lease_seconds>3600){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid stage gateway owner");return false;}
    bool unused=false;
    if(!atomic_compare_exchange_strong(&o->started,&unused,true)){
        vr_error_set(e,VR_ERROR_CONFLICT,"stage gateway owner already consumed");return false;
    } /* sole immutable attempt; no alternate target or retry */
    char *request=NULL,*body=NULL,url[2048],resolve[512],ticket[1025]={0};size_t length=0;bool ok=false;
    transport t={.owner=o,.db=db,.item=i,.cancelled=cancelled};
    if(!vr_curl_runtime_init(e)||!safe_base(o,url,resolve,&t)||!snapshot(db,i,&request,&length,e))goto done;
    body=calloc(BODY_CAP+1,1);if(!body)goto done;t.request=request;t.body=body;
    if(!renew(&t,e)||!wire(&t,url,resolve,length,r))goto done;
    /* Preserve complete transport response before interpreting any status,
     * including a rejected response. Never expose this private buffer via UI. */
    r->private_response=body;r->response_length=t.used;body=NULL;
    vr_gateway_state state=VR_GATEWAY_HELD;
    if(!parse_response(&t,r->http_status,&state,ticket,e))goto done;
    if(!alive(cancelled))goto done;
    if(state==VR_GATEWAY_AWAITING)ok=await_ticket(&t,ticket,r,e);
    else if(renew(&t,e)){
        r->state=state;
        if(i->stage==VR_GATEWAY_PUBLISH){ok=true;goto done;}
        vr_json_document *d=NULL;char *result=NULL;size_t result_len=0;
        if(vr_json_parse(t.body,t.used,BODY_CAP,&d,e)&&result_wrapper(d,false,state,&result,&result_len,e)){
            settle_state settled=settle_simple(db,i,request,NULL,result,cancelled,e);
            if(settled==SETTLE_COMMITTED){r->state=VR_GATEWAY_SETTLED;ok=true;}
            else if(settled==SETTLE_UNKNOWN){
                r->state=VR_GATEWAY_SETTLEMENT_UNKNOWN;
                r->private_request=request;r->request_length=length;request=NULL;
            }
            /* Keep original held response on unsupported branch or rollback. */
        }
        if(result){wipe(result,result_len);free(result);}vr_json_document_free(d);
    }
done:
    if(body){wipe(body,BODY_CAP+1);free(body);}
    if(request){wipe(request,length);free(request);}
    wipe(ticket,sizeof(ticket));if(!ok&&e&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"stage gateway held; reconcile attempted request");
    return ok;
}
