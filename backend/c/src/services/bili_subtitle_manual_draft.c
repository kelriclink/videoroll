#define _POSIX_C_SOURCE 200809L
#include "videoroll/bili_subtitle_manual_draft.h"
#include "videoroll/crypto.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <yyjson.h>
#define BODY_MAX 65536U
#define LIST_MAX (8U*1024U*1024U)
#define DETAIL_MAX (2U*1024U*1024U)
#define UTC_TS "(to_char(next_attempt_at AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||CASE WHEN to_char(next_attempt_at AT TIME ZONE 'UTC','US')='000000' THEN '' WHEN right(to_char(next_attempt_at AT TIME ZONE 'UTC','US'),3)='000' THEN '.'||left(to_char(next_attempt_at AT TIME ZONE 'UTC','US'),3) ELSE '.'||to_char(next_attempt_at AT TIME ZONE 'UTC','US') END||'Z')"
#define VALID_TS "(isfinite(next_attempt_at) AND extract(year FROM next_attempt_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999)"
#define ROW_BOUNDED "(COALESCE(octet_length(submitted::text),0)::bigint+COALESCE(octet_length(source_key),0)+COALESCE(octet_length(source_checksum),0)+COALESCE(octet_length(bvid),0)+COALESCE(octet_length(state),0)+COALESCE(octet_length(inflight_lan),0)+COALESCE(octet_length(inflight_checksum),0)+COALESCE(octet_length(last_error),0)<=2097152)"
/* Original SyncRecord only, no lease/ownership, raw credential or other job
 * fields. Chrono format conservative ordinary year and microsecond subset. */
#define DTO "jsonb_build_object('publish_job_id',publish_job_id,'task_id',task_id,'workflow_id',workflow_id,'source_key',source_key,'source_checksum',source_checksum,'aid',aid,'bvid',bvid,'expected_parts',expected_parts,'state',state,'submitted',submitted,'attempts',attempts,'next_attempt_at'," UTC_TS ",'inflight_cid',inflight_cid,'inflight_lan',inflight_lan,'inflight_checksum',inflight_checksum,'last_error',last_error)"
#define KEEP "encode(sha256(convert_to((to_jsonb(i)-ARRAY['bili_sync_submitted','bili_sync_state','bili_sync_inflight_cid','bili_sync_inflight_lan','bili_sync_inflight_checksum','bili_sync_last_error','bili_sync_next_attempt_at','updated_at']::text[])::text,'UTF8')),'hex')"
#define SUBMITTED_SHA "encode(sha256(convert_to(i.bili_sync_submitted::text,'UTF8')),'hex')"
typedef enum {MANUAL_LIST,MANUAL_DETAIL,MANUAL_RESOLVE} manual_kind;
struct vr_bili_subtitle_manual_ticket {
    vr_db_pool *db;const vr_bili_subtitle_manual_operator *op;char marker[37],publish[37],system_id[32];
    unsigned char body_sha[32];size_t length;atomic_bool consumed,tainted;manual_kind kind;bool has_limit;int64_t limit;
    /* No constructor; future issuer refuses same unknown request until
     * independently reconciled. No re-mint after uncertain commit. */
};
typedef struct {vr_db_pool *db;const char *marker;const vr_bili_subtitle_manual_operator *op;const atomic_bool *cancel;vr_bili_subtitle_manual_ticket *ticket;bool write;vr_db_transaction *tx;} scope;
typedef struct {int64_t cid;bool submitted;char *lan,*location,*evidence;} request;
static bool authority(void){
#if defined(VR_ENABLE_QUALIFIED_BILI_SUBTITLE_MANUAL_DRAFT) && VR_ENABLE_QUALIFIED_BILI_SUBTITLE_MANUAL_DRAFT == 1
    return false; /* independent protected V2 registry issuer absent */
#else
    return false;
#endif
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool eq(const char *a,const char *b){return a&&b&&!strcmp(a,b);}
static bool uuid(const char *s){if(!s||strlen(s)!=36)return false;for(size_t i=0;i<36;i++){char c=s[i];if(i==8||i==13||i==18||i==23){if(c!='-')return false;}else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}return true;}
static bool distinct(const char *a,const char *b){char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));}
static bool copy(char *d,size_t cap,const char *s){if(!s||strlen(s)>=cap)return false;memcpy(d,s,strlen(s)+1);return true;}
static bool digest(const char *s){if(!s||strlen(s)!=64)return false;for(size_t i=0;i<64;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;return true;}
static bool system_id(const char *s){
    if(!s||!*s||strlen(s)>=32U)return false;
    for(size_t i=0;s[i];i++)if(s[i]<'0'||s[i]>'9')return false;return true;
}
static bool private_ticket(const vr_bili_subtitle_manual_ticket *t){
    return t&&memchr(t->system_id,0,sizeof(t->system_id))&&system_id(t->system_id)&&!atomic_load(&t->tainted);
}
static bool consume(const scope *s,const char *pub,const char *body,size_t n){
    vr_bili_subtitle_manual_ticket *t=s->ticket;
    if(!authority()||!private_ticket(t)||!s->db||!s->op||!s->write||t->kind!=MANUAL_RESOLVE||t->has_limit||t->limit||!active(s->cancel)||!uuid(s->marker)||!uuid(pub)||!body||!n||n>BODY_MAX||
       !memchr(t->marker,0,sizeof(t->marker))||!memchr(t->publish,0,sizeof(t->publish))||t->db!=s->db||t->op!=s->op||
       !eq(t->marker,s->marker)||!eq(t->publish,pub)||t->length!=n)return false;
    unsigned char hash[32];bool match=vr_crypto_sha256((const unsigned char*)body,n,hash)&&vr_crypto_constant_time_equal(hash,t->body_sha,sizeof(hash));
    vr_crypto_clear(hash,sizeof(hash));return match&&!atomic_exchange(&t->consumed,true);
}
static bool consume_read(const scope *s,manual_kind kind,bool has_limit,int64_t limit,const char *pub){
    vr_bili_subtitle_manual_ticket *t=s->ticket;
    if(!authority()||!private_ticket(t)||!s->db||!s->op||s->write||!active(s->cancel)||!uuid(s->marker)||
       t->kind!=kind||t->db!=s->db||t->op!=s->op||t->length||
       !memchr(t->marker,0,sizeof(t->marker))||!memchr(t->publish,0,sizeof(t->publish))||!eq(t->marker,s->marker))return false;
    if(kind==MANUAL_LIST){if(pub||*t->publish||t->has_limit!=has_limit||t->limit!=limit||(!has_limit&&limit))return false;}
    else if(kind==MANUAL_DETAIL){if(has_limit||limit||t->has_limit||t->limit||!uuid(pub)||!eq(t->publish,pub))return false;}
    else return false;
    return !atomic_exchange(&t->consumed,true);
}
static bool own(const scope *s,vr_error *e){
    return authority()&&private_ticket(s->ticket)&&atomic_load(&s->ticket->consumed)&&s->ticket->db==s->db&&s->ticket->op==s->op&&
        s->write==(s->ticket->kind==MANUAL_RESOLVE)&&eq(s->ticket->marker,s->marker)&&s->db&&active(s->cancel)&&uuid(s->marker)&&s->op&&s->op->current_actor&&
        distinct("/proc/self/ns/net","/proc/1/ns/net")&&distinct("/proc/self/ns/mnt","/proc/1/ns/mnt")&&s->op->current_actor(s->op->context,s->db,s->tx,s->marker,s->write,e);
}
static const char *v(vr_db_result *r,size_t c){return vr_db_result_value(r,0,c,NULL);}
/* Fixed independent private DB proof, not merely callback acceptance.
 * Refresh local statistics snapshot before checking exact sole client. */
static bool identity(const scope *s,vr_db_transaction *tx,vr_error *e){
    if(!tx||s->tx!=tx||!own(s,e))return false;
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,"SELECT pg_stat_clear_snapshot()",0,NULL,&r,e);
    vr_db_result_free(r);r=NULL;
    if(ok&&own(s,e))ok=vr_db_transaction_query(tx,"SELECT current_database()='postgres' AND current_user='postgres'"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$1::text"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b213.synthetic.bili-subtitle-manual' AND value_json=to_jsonb($2::text))"
        " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE backend_type='client backend' AND pid<>pg_backend_pid())"
        " AND EXISTS(SELECT 1 FROM pg_stat_activity WHERE pid=pg_backend_pid() AND backend_type='client backend'"
        " AND datid=(SELECT oid FROM pg_database WHERE datname=current_database()))",
        2,(const char *const[]){s->ticket->system_id,s->ticket->marker},&r,e)&&vr_db_result_rows(r)==1&&eq(v(r,0),"t");
    else ok=false;
    vr_db_result_free(r);return ok;
}
static bool q(const scope *s,vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return identity(s,tx,e)&&own(s,e)&&vr_db_transaction_query(tx,sql,n,args,r,e);
}
static bool setup(const scope *s,vr_db_transaction *tx,const char *fixed,vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return tx&&s->tx==tx&&own(s,e)&&vr_db_transaction_query(tx,fixed,0,NULL,r,e);
}
static bool begin(scope *s,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    if(s->tx||!own(s,e)||!vr_db_transaction_begin(s->db,tx,e))return false;
    s->tx=*tx;
    if(!s->write&&!setup(s,*tx,"SET TRANSACTION READ ONLY",r,e))return false;
    return setup(s,*tx,"SET LOCAL statement_timeout='3s'",r,e)&&identity(s,*tx,e);
}
static bool commit(scope *s,vr_db_transaction **tx,vr_error *e){
    if(!*tx||s->tx!=*tx||!identity(s,*tx,e)||!own(s,e))return false;
    vr_db_transaction *t=*tx;*tx=NULL;s->tx=NULL;bool ok=vr_db_transaction_commit(t,e);if(!ok)atomic_store(&s->ticket->tainted,true);return ok;
}
static bool one(vr_db_result *r){unsigned long n=0;return vr_db_result_affected_rows(r,&n)&&n==1;}
static bool result_copy(vr_db_result *r,size_t cap,char **body){size_t n=0;const char *p=vr_db_result_value(r,0,0,&n);if(!p||!n||n>cap)return false;*body=malloc(n+1);if(!*body)return false;memcpy(*body,p,n);(*body)[n]=0;return true;}
vr_bili_subtitle_manual_result vr_bili_subtitle_list_draft(vr_db_pool *db,const char *marker,const vr_bili_subtitle_manual_operator *op,vr_bili_subtitle_manual_ticket *ticket,bool has_limit,
    int64_t limit,const atomic_bool *cancel,char **body,vr_error *e){
    scope s={db,marker,op,cancel,ticket,false,NULL};vr_error hidden={0};if(e)vr_error_set(e,VR_ERROR_CONFLICT,"Bilibili subtitle read private authority held");e=&hidden;
    if(!body||*body||!consume_read(&s,MANUAL_LIST,has_limit,limit,NULL)||!own(&s,e))return VR_BILI_SUBTITLE_MANUAL_HELD;
    s.marker=ticket->marker;has_limit=ticket->has_limit;limit=ticket->limit;
    int64_t count=has_limit?(limit<1?1:limit>200?200:limit):50;char cap[8];snprintf(cap,sizeof(cap),"%d",(int)count);
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *candidate=NULL;vr_bili_subtitle_manual_result result=VR_BILI_SUBTITLE_MANUAL_HELD;
    /* Read-only tx mode set BEFORE statement timeout; no writes. Bound exact
     * whole result before transport, never return a truncated subset. */
    if(!begin(&s,&tx,&r,e)||
       !q(&s,tx,"WITH rows AS MATERIALIZED (SELECT publish_job_id,task_id,workflow_id,source_key,source_checksum,aid,bvid,expected_parts,state,submitted,attempts,next_attempt_at,inflight_cid,inflight_lan,inflight_checksum,last_error,created_at FROM vr2_bilibili_subtitle_syncs ORDER BY created_at DESC LIMIT $1::bigint),"
        " projected AS MATERIALIZED (SELECT created_at,CASE WHEN " VALID_TS " AND " ROW_BOUNDED " THEN " DTO " END AS body FROM rows),"
        " sizes AS (SELECT COALESCE(bool_and(body IS NOT NULL AND octet_length(body::text)<=2097152),true) AS valid,"
        " COALESCE(sum(octet_length(body::text)::bigint+2),0)+2 AS bytes FROM projected)"
        " SELECT CASE WHEN valid AND bytes<=8388608 THEN (SELECT COALESCE(jsonb_agg(body ORDER BY created_at DESC),'[]'::jsonb)::text FROM projected) END FROM sizes",
        1,(const char *const[]){cap},&r,e)||vr_db_result_rows(r)!=1||!result_copy(r,LIST_MAX,&candidate)||!commit(&s,&tx,e)||!own(&s,e))goto out;
    *body=candidate;candidate=NULL;result=VR_BILI_SUBTITLE_MANUAL_OK;
out:vr_db_result_free(r);if(tx){vr_db_transaction_rollback(tx);atomic_store(&ticket->tainted,true);}free(candidate);return result;
}
vr_bili_subtitle_manual_result vr_bili_subtitle_detail_draft(vr_db_pool *db,const char *marker,const vr_bili_subtitle_manual_operator *op,vr_bili_subtitle_manual_ticket *ticket,const char *pub,
    const atomic_bool *cancel,char **body,vr_error *e){
    scope s={db,marker,op,cancel,ticket,false,NULL};vr_error hidden={0};if(e)vr_error_set(e,VR_ERROR_CONFLICT,"Bilibili subtitle read private authority held");e=&hidden;
    if(!body||*body||!authority())return VR_BILI_SUBTITLE_MANUAL_HELD;if(!uuid(pub))return VR_BILI_SUBTITLE_MANUAL_INVALID;
    if(!consume_read(&s,MANUAL_DETAIL,false,0,pub)||!own(&s,e))return VR_BILI_SUBTITLE_MANUAL_HELD;
    s.marker=ticket->marker;pub=ticket->publish;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *candidate=NULL;vr_bili_subtitle_manual_result result=VR_BILI_SUBTITLE_MANUAL_HELD;
    if(!begin(&s,&tx,&r,e)||
        !q(&s,tx,"WITH picked AS (SELECT CASE WHEN " VALID_TS " AND " ROW_BOUNDED " THEN " DTO "::text END AS body FROM vr2_bilibili_subtitle_syncs WHERE publish_job_id=$1::uuid)"
        " SELECT CASE WHEN octet_length(body)<=2097152 THEN body END FROM picked",1,&pub,&r,e))goto out;
    if(!vr_db_result_rows(r)){if(commit(&s,&tx,e)&&own(&s,e))result=VR_BILI_SUBTITLE_MANUAL_NOT_FOUND;goto out;}
    if(vr_db_result_rows(r)!=1||!result_copy(r,DETAIL_MAX,&candidate)||!commit(&s,&tx,e)||!own(&s,e))goto out;
    *body=candidate;candidate=NULL;result=VR_BILI_SUBTITLE_MANUAL_OK;
out:vr_db_result_free(r);if(tx){vr_db_transaction_rollback(tx);atomic_store(&ticket->tainted,true);}free(candidate);return result;
}
static bool keyeq(yyjson_val *v,const char *s){return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));}
static bool i64(yyjson_val *v,int64_t *out){if(yyjson_is_sint(v)){*out=yyjson_get_sint(v);return true;}if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX){*out=(int64_t)yyjson_get_uint(v);return true;}return false;}
static bool string(yyjson_val *v,char **out,size_t cap,bool optional){
    if(!v||yyjson_is_null(v))return optional;
    if(!yyjson_is_str(v))return false;const char *p=yyjson_get_str(v);size_t n=yyjson_get_len(v);if(!p||n>cap||memchr(p,0,n))return false;*out=strndup(p,n);return *out!=NULL;
}
static bool trim_evidence(char *s){
    if(!s)return false;size_t n=strlen(s),start=0,end=0,count=0,first=0,last=0;bool seen=false;
    for(int32_t i=0;i<(int32_t)n;){int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return false;count++;
        if(!u_isUWhiteSpace(cp)){if(!seen){start=(size_t)at;first=count;seen=true;}end=(size_t)i;last=count;}}
    if(!seen||last-first+1<12||last-first+1>1000)return false;
    memmove(s,s+start,end-start);s[end-start]=0;return true;
}
static bool parse(const char *body,size_t n,request *r){
    yyjson_doc *d=yyjson_read(body,n,0);yyjson_val *root=d?yyjson_doc_get_root(d):NULL,*k,*v,*fields[5]={0};
    size_t idx,max;unsigned mask=0;bool ok=false;static const char *const names[]={"cid","lan","submitted","evidence","location"};
    if(!yyjson_is_obj(root))goto out;
    /* Serde ResolveRequest does not deny unknown fields. Ignore them,
     * reject duplicate known fields, preserve null Option semantics. */
    yyjson_obj_foreach(root,idx,max,k,v){size_t i=0;for(;i<5;i++)if(keyeq(k,names[i]))break;if(i==5)continue;if(mask&(1U<<i))goto out;mask|=1U<<i;fields[i]=v;}
    if((mask&13U)!=13U||!i64(fields[0],&r->cid)||!yyjson_is_bool(fields[2])||
       !string(fields[1],&r->lan,1024U,true)||!string(fields[3],&r->evidence,BODY_MAX,false)||!string(fields[4],&r->location,16384U,true))goto out;
    r->submitted=yyjson_get_bool(fields[2]);ok=trim_evidence(r->evidence);
out:yyjson_doc_free(d);return ok;
}
static void free_request(request *r){if(r->evidence){vr_crypto_clear(r->evidence,strlen(r->evidence));free(r->evidence);}if(r->lan){vr_crypto_clear(r->lan,strlen(r->lan));free(r->lan);}if(r->location){vr_crypto_clear(r->location,strlen(r->location));free(r->location);}}
static bool empty(vr_bili_subtitle_manual_receipt *r){return r&&!r->publish[0]&&!r->task[0]&&!r->workflow[0]&&!r->request_sha256[0]&&!r->event[0]&&!r->committed&&!r->body;}
static void retain(vr_bili_subtitle_manual_receipt *r,const vr_bili_subtitle_manual_ticket *t,const char *task,const char *workflow,const char *event){
    memcpy(r->publish,t->publish,37);memcpy(r->task,task,37);memcpy(r->workflow,workflow,37);
    if(event&&*event)memcpy(r->event,event,37);static const char hex[]="0123456789abcdef";
    for(size_t i=0;i<32;i++){r->request_sha256[2*i]=hex[t->body_sha[i]>>4];r->request_sha256[2*i+1]=hex[t->body_sha[i]&15];}r->request_sha256[64]=0;
}
vr_bili_subtitle_manual_result vr_bili_subtitle_resolve_draft(vr_db_pool *db,const char *marker,const vr_bili_subtitle_manual_operator *op,
    vr_bili_subtitle_manual_ticket *ticket,const char *pub,const char *json,size_t n,const atomic_bool *cancel,vr_bili_subtitle_manual_receipt *out,vr_error *e){
    scope s={db,marker,op,cancel,ticket,true,NULL};vr_error hidden={0};if(e)vr_error_set(e,VR_ERROR_CONFLICT,"Bilibili subtitle manual reconciliation private authority held");e=&hidden;
    if(!empty(out)||!authority())return VR_BILI_SUBTITLE_MANUAL_HELD;
    if(!uuid(pub)||!json||!n||n>BODY_MAX)return VR_BILI_SUBTITLE_MANUAL_INVALID;
    char *body=malloc(n);if(!body)return VR_BILI_SUBTITLE_MANUAL_HELD;memcpy(body,json,n);
    if(!consume(&s,pub,body,n)||!own(&s,e)){vr_crypto_clear(body,n);free(body);return VR_BILI_SUBTITLE_MANUAL_HELD;}
    s.marker=ticket->marker;pub=ticket->publish;request req={0};bool parsed=parse(body,n,&req);vr_crypto_clear(body,n);free(body);
    if(!parsed){free_request(&req);return VR_BILI_SUBTITLE_MANUAL_INVALID;}
    const char *lan=req.lan?req.lan:"zh",*location=req.location?req.location:"";
    char cid[24],task[37]={0},workflow[37]={0},event[37]={0},hash[1025],token[2100],kept[65],expected_submitted[65];
    snprintf(cid,sizeof(cid),"%" PRId64,req.cid);
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool attempted=false;char *reply=NULL;
    vr_bili_subtitle_manual_result result=VR_BILI_SUBTITLE_MANUAL_HELD;
    if(!begin(&s,&tx,&r,e)||!q(&s,tx,"SELECT i.task_id::text,i.workflow_id::text,i.bili_sync_state,i.bili_sync_inflight_cid::text,"
        " CASE WHEN octet_length(COALESCE(i.bili_sync_inflight_lan,'zh'))<=1024 THEN COALESCE(i.bili_sync_inflight_lan,'zh') END,"
        " CASE WHEN octet_length(COALESCE(i.bili_sync_inflight_checksum,i.bili_sync_source_checksum))<=1024 THEN COALESCE(i.bili_sync_inflight_checksum,i.bili_sync_source_checksum) END,"
        " " KEEP "," SUBMITTED_SHA " FROM operation_inbox i WHERE i.id=$1::uuid AND i.runtime_engine='rust-v2' AND i.stage='publish' AND i.bili_sync_state IS NOT NULL FOR UPDATE",
        1,&pub,&r,e))goto done;
    if(vr_db_result_rows(r)==0){result=VR_BILI_SUBTITLE_MANUAL_NOT_FOUND;goto done;}
    if(vr_db_result_rows(r)!=1||!uuid(v(r,0))||!uuid(v(r,1))||!copy(task,sizeof(task),v(r,0))||!copy(workflow,sizeof(workflow),v(r,1))||
        !eq(v(r,2),"unknown")||!eq(v(r,3),cid)||!eq(v(r,4),lan)||!digest(v(r,6))||!copy(kept,sizeof(kept),v(r,6))||
        !digest(v(r,7))||!copy(expected_submitted,sizeof(expected_submitted),v(r,7))){result=VR_BILI_SUBTITLE_MANUAL_CONFLICT;goto done;}
    if(req.submitted){
        if(!v(r,5)||!copy(hash,sizeof(hash),v(r,5))){result=VR_BILI_SUBTITLE_MANUAL_CONFLICT;goto done;}
        /* Track SHA preferred, legacy source SHA fallback; empty exact
         * checksum is preserved where original Some("") would accept it. */
        int k=snprintf(token,sizeof(token),"%s:%s:%s",cid,lan,hash);if(k<0||(size_t)k>=sizeof(token))goto done;
        if(!q(&s,tx,"SELECT encode(sha256(convert_to(jsonb_set(bili_sync_submitted,ARRAY[$2::text],jsonb_build_object('cid',$3::bigint,'lan',$4::text,"
            " 'sha256',$5::text,'location',$6::text,'reconciled',true,'evidence',$7::text),true)::text,'UTF8')),'hex') FROM operation_inbox WHERE id=$1::uuid FOR UPDATE",
            7,(const char *const[]){pub,token,cid,lan,hash,location,req.evidence},&r,e)||vr_db_result_rows(r)!=1||!digest(v(r,0))||!copy(expected_submitted,sizeof(expected_submitted),v(r,0)))goto done;
    }
    reply=strdup("{\"status\":\"retry\",\"reconciled\":true}");if(!reply)goto done;
    attempted=true;
    if(req.submitted){
        if(!q(&s,tx,"UPDATE operation_inbox SET bili_sync_submitted=jsonb_set(bili_sync_submitted,ARRAY[$2::text],jsonb_build_object('cid',$3::bigint,'lan',$4::text,"
            " 'sha256',$5::text,'location',$6::text,'reconciled',true,'evidence',$7::text),true),bili_sync_state='retry',bili_sync_inflight_cid=NULL,"
            " bili_sync_inflight_lan=NULL,bili_sync_inflight_checksum=NULL,bili_sync_last_error=NULL,bili_sync_next_attempt_at=now(),updated_at=now() WHERE id=$1::uuid",
            7,(const char *const[]){pub,token,cid,lan,hash,location,req.evidence},&r,e)||!one(r))goto done;
    }else if(!q(&s,tx,"UPDATE operation_inbox SET bili_sync_state='retry',bili_sync_inflight_cid=NULL,bili_sync_inflight_lan=NULL,bili_sync_inflight_checksum=NULL,"
        " bili_sync_last_error=NULL,bili_sync_next_attempt_at=now(),updated_at=now() WHERE id=$1::uuid",1,&pub,&r,e)||!one(r))goto done;
    if(!q(&s,tx,"INSERT INTO workflow_events(id,workflow_id,kind,details) SELECT gen_random_uuid(),workflow_id,'bilibili.subtitle_reconciled',"
        " jsonb_build_object('cid',$2::bigint,'lan',$3::text,'submitted',$4::boolean,'evidence',$5::text) FROM operation_inbox WHERE id=$1::uuid RETURNING id::text",
        5,(const char *const[]){pub,cid,lan,req.submitted?"true":"false",req.evidence},&r,e)||vr_db_result_rows(r)!=1||!uuid(v(r,0))||!copy(event,sizeof(event),v(r,0)))goto done;
    /* Original exact P1/P2 and all other op fields + map projection must
     * survive update and inserted event; no hidden lease/ref/attempt edit. */
    if(!q(&s,tx,"SELECT " KEEP "," SUBMITTED_SHA ",i.bili_sync_state='retry' AND i.bili_sync_inflight_cid IS NULL AND i.bili_sync_inflight_lan IS NULL"
        " AND i.bili_sync_inflight_checksum IS NULL AND i.bili_sync_last_error IS NULL AND i.bili_sync_next_attempt_at=now() AND i.updated_at=now()"
        " FROM operation_inbox i WHERE i.id=$1::uuid AND i.task_id=$2::uuid AND i.workflow_id=$3::uuid AND i.runtime_engine='rust-v2' AND i.stage='publish' FOR UPDATE",
        3,(const char *const[]){pub,task,workflow},&r,e)||vr_db_result_rows(r)!=1||!eq(v(r,0),kept)||!eq(v(r,1),expected_submitted)||!eq(v(r,2),"t")||
        !q(&s,tx,"SELECT 1 FROM workflow_events WHERE id=$1::uuid AND workflow_id=$2::uuid AND job_id IS NULL AND kind='bilibili.subtitle_reconciled'"
        " AND details=jsonb_build_object('cid',$3::bigint,'lan',$4::text,'submitted',$5::boolean,'evidence',$6::text)",
        6,(const char *const[]){event,workflow,cid,lan,req.submitted?"true":"false",req.evidence},&r,e)||vr_db_result_rows(r)!=1||!commit(&s,&tx,e))goto done;
    retain(out,ticket,task,workflow,event);out->committed=true;
    if(!own(&s,e)){atomic_store(&ticket->tainted,true);result=VR_BILI_SUBTITLE_MANUAL_COMMITTED_RETAINED;goto done;}
    out->body=reply;reply=NULL;result=VR_BILI_SUBTITLE_MANUAL_OK;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(attempted&&!out->committed){atomic_store(&ticket->tainted,true);retain(out,ticket,task,workflow,event);result=VR_BILI_SUBTITLE_MANUAL_UNKNOWN_RETAINED;}
    free(reply);free_request(&req);return result;
}
