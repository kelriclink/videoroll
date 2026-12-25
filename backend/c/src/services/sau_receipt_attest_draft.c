#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_receipt_attest_draft.h"
#include "videoroll/crypto.h"
#include "sau_receipt_attest_internal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <yyjson.h>
#define MAX_BODY 65536U
#define ROW_SHA(alias) "encode(sha256(convert_to(to_jsonb(" alias ")::text,'UTF8')),'hex')"
#define BATCH_KEEP "encode(sha256(convert_to((to_jsonb(b)-ARRAY['state','finished_at','updated_at']::text[])::text,'UTF8')),'hex')"
#define JOB_KEEP "encode(sha256(convert_to((to_jsonb(p)-ARRAY['state','external_id','response_json','finished_at','updated_at']::text[])::text,'UTF8')),'hex')"
#define RESPONSE_KEEP "CASE WHEN jsonb_typeof(p.response_json)='object' THEN encode(sha256(convert_to((p.response_json-ARRAY['operator_receipt','operator_confirmed_at']::text[])::text,'UTF8')),'hex') END"
struct vr_sau_attest_ticket {
    vr_db_pool *db;const vr_sau_attest_operator *op;char marker[37],task[37],job[37],batch[37];
    unsigned char body_sha[32];size_t body_length;atomic_bool consumed;
    vr_db_transaction *tx;const atomic_bool *cancel;
};
typedef struct {vr_sau_attest_ticket *ticket;vr_db_pool *db;const char *marker;const vr_sau_attest_operator *op;const atomic_bool *cancel;} scope;
typedef struct {char platform[16],account[37],external[65];char *evidence,*attest;bool confirmed;} input;
static bool authority(void){
#if defined(VR_ENABLE_QUALIFIED_SAU_RECEIPT_ATTEST_DRAFT) && VR_ENABLE_QUALIFIED_SAU_RECEIPT_ATTEST_DRAFT == 1
    return false; /* private operator registry issuer absent */
#else
    return false;
#endif
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char *s){if(!s||strlen(s)!=36)return false;for(size_t i=0;i<36;i++){char c=s[i];if(i==8||i==13||i==18||i==23){if(c!='-')return false;}else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}return true;}
static bool distinct(const char *a,const char *b){char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));}
static bool eq(const char *a,const char *b){return a&&b&&!strcmp(a,b);}
static bool copy(char *d,size_t cap,const char *s){if(!s||!*s||strlen(s)>=cap)return false;memcpy(d,s,strlen(s)+1);return true;}
static bool digest(const char *s){if(!s||strlen(s)!=64)return false;for(size_t i=0;i<64;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;return true;}
static bool consume(const scope *s,const char *task,const char *job,const char *body,size_t n){
    vr_sau_attest_ticket *t=s->ticket;
    if(!authority()||!t||!s->db||!s->op||!active(s->cancel)||!uuid(s->marker)||!uuid(task)||!uuid(job)||!body||!n||n>MAX_BODY||
        !memchr(t->marker,0,sizeof(t->marker))||!memchr(t->task,0,sizeof(t->task))||!memchr(t->job,0,sizeof(t->job))||
        t->db!=s->db||t->op!=s->op||!eq(t->marker,s->marker)||!eq(t->task,task)||!eq(t->job,job)||t->body_length!=n)return false;
    unsigned char hash[32];bool match=vr_crypto_sha256((const unsigned char*)body,n,hash)&&vr_crypto_constant_time_equal(hash,t->body_sha,sizeof(hash));
    vr_crypto_clear(hash,sizeof(hash));if(!match||atomic_exchange(&t->consumed,true))return false;
    if(t->tx||t->batch[0]||t->cancel)return false; /* exclusive consumed owner only */
    t->cancel=s->cancel;return true;
}
static bool own(const scope *s,vr_error *e){
    return authority()&&s->ticket&&atomic_load(&s->ticket->consumed)&&s->ticket->db==s->db&&s->ticket->op==s->op&&eq(s->marker,s->ticket->marker)&&
        s->ticket->cancel==s->cancel&&active(s->cancel)&&s->op&&s->op->current_actor&&
        distinct("/proc/self/ns/net","/proc/1/ns/net")&&distinct("/proc/self/ns/mnt","/proc/1/ns/mnt")&&s->op->current_actor(s->op->context,s->db,s->marker,e);
}
static bool env_true(const char *key){return eq(getenv(key),"true");}
static bool mixed(void){return env_true("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY")&&env_true("VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH")&&env_true("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH");}
bool vr_sau_attest_tx_scope_private(const vr_sau_attest_ticket *t,vr_db_transaction *tx,const char *task,const char *job,const char *batch,vr_error *e){
    if(!authority()||!t||!tx||t->tx!=tx||!eq(t->task,task)||!eq(t->job,job)||!eq(t->batch,batch))return false;
    scope s={(vr_sau_attest_ticket*)t,t->db,t->marker,t->op,t->cancel};return own(&s,e)&&mixed();
}
static bool span(const char *s,size_t n,size_t *start,size_t *end,size_t *chars,bool controls){
    if(!s||n>MAX_BODY||memchr(s,0,n))return false;
    *start=*end=*chars=0;size_t count=0,first=0,last=0;bool seen=false,bad=false;
    for(int32_t i=0;i<(int32_t)n;){int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return false;count++;
        if(!u_isUWhiteSpace(cp)){if(!seen){*start=(size_t)at;first=count;seen=true;}*end=(size_t)i;last=count;}}
    if(!seen)return false;*chars=last-first+1;
    if(controls)for(int32_t i=(int32_t)*start;i<(int32_t)*end;){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)*end,cp);bad|=(cp<32||(cp>=127&&cp<=159))&&cp!='\n';}
    return !bad;
}
static bool target_id(input *p,const char *s,size_t n){
    size_t a,b,count;if(!span(s,n,&a,&b,&count,false))return false;size_t m=b-a;
    bool dy=eq(p->platform,"douyin"),xhs=eq(p->platform,"xiaohongshu"),ks=eq(p->platform,"kuaishou");
    if((dy&&(m<12||m>32))||(xhs&&m!=24)||(ks&&(m<6||m>64))||(!dy&&!xhs&&!ks))return false;
    for(size_t i=0;i<m;i++){unsigned char c=(unsigned char)s[a+i];bool digit=c>='0'&&c<='9',alpha=(c>='A'&&c<='Z')||(c>='a'&&c<='z');
        if(dy&&!digit)return false;
        if(xhs&&!digit&&!((c>='a'&&c<='f')||(c>='A'&&c<='F')))return false;
        if(ks&&!digit&&!alpha&&c!='_'&&c!='-')return false;
        p->external[i]=(char)(xhs&&c>='A'&&c<='F'?c+('a'-'A'):c);
    }p->external[m]=0;return true;
}
static bool keyeq(yyjson_val *v,const char *s){return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));}
static bool parse(const char *body,size_t n,input *p){
    yyjson_doc *d=yyjson_read(body,n,0);yyjson_val *r=d?yyjson_doc_get_root(d):NULL,*k,*v,*fields[5]={0};
    size_t idx,max;unsigned mask=0;bool ok=false;
    static const char *const names[]={"platform","account_id","external_id","evidence","confirmed_in_creator_center"};
    if(!yyjson_is_obj(r)||yyjson_obj_size(r)!=5)goto out;
    yyjson_obj_foreach(r,idx,max,k,v){size_t i=0;for(;i<5;i++)if(keyeq(k,names[i]))break;if(i==5||(mask&(1U<<i)))goto out;mask|=1U<<i;fields[i]=v;}
    if(mask!=31||!yyjson_is_str(fields[0])||!yyjson_is_str(fields[1])||!yyjson_is_str(fields[2])||!yyjson_is_str(fields[3])||!yyjson_is_bool(fields[4]))goto out;
    /* Typed fields only: semantic checks occur after mixed_enabled. */
    if(yyjson_get_len(fields[1])!=36U||!uuid(yyjson_get_str(fields[1]))||!copy(p->account,sizeof(p->account),yyjson_get_str(fields[1])))goto out;
    p->confirmed=yyjson_get_bool(fields[4]);
    /* Original invalid platform/external ID and evidence are semantic
     * validation, not extraction. Preserve precedence via separate return. */
    if(!mixed()){ok=true;goto out;}
    if(yyjson_get_len(fields[0])>=sizeof(p->platform)||!copy(p->platform,sizeof(p->platform),yyjson_get_str(fields[0]))||strlen(p->platform)!=yyjson_get_len(fields[0]))goto out;
    size_t a,b,chars;if(!p->confirmed||!target_id(p,yyjson_get_str(fields[2]),yyjson_get_len(fields[2]))||
        !span(yyjson_get_str(fields[3]),yyjson_get_len(fields[3]),&a,&b,&chars,true)||chars<12||chars>2000)goto out;
    p->evidence=strndup(yyjson_get_str(fields[3])+a,b-a);if(!p->evidence)goto out;
    yyjson_mut_doc *m=yyjson_mut_doc_new(NULL);if(!m)goto out;yyjson_mut_val *obj=yyjson_mut_obj(m);if(obj)yyjson_mut_doc_set_root(m,obj);
    if(obj&&yyjson_mut_obj_add_str(m,obj,"source","operator_creator_center")&&yyjson_mut_obj_add_str(m,obj,"platform",p->platform)&&
        yyjson_mut_obj_add_str(m,obj,"account_id",p->account)&&yyjson_mut_obj_add_str(m,obj,"external_id",p->external)&&
        yyjson_mut_obj_add_str(m,obj,"evidence",p->evidence)&&yyjson_mut_obj_add_bool(m,obj,"confirmed_in_creator_center",true))
        p->attest=yyjson_mut_write(m,0,NULL);
    yyjson_mut_doc_free(m);ok=p->attest!=NULL;
out:yyjson_doc_free(d);return ok;
}
static void wipe(input *p){if(p->evidence){vr_crypto_clear(p->evidence,strlen(p->evidence));free(p->evidence);}if(p->attest){vr_crypto_clear(p->attest,strlen(p->attest));free(p->attest);}}
static const char *v(vr_db_result *r,size_t c){return vr_db_result_value(r,0,c,NULL);}
static bool q(const scope *s,vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return own(s,e)&&mixed()&&vr_db_transaction_query(tx,sql,n,args,r,e);
}
static bool flag(vr_db_result *r){return vr_db_result_rows(r)==1&&eq(v(r,0),"t");}
static bool one(vr_db_result *r){unsigned long n=0;return vr_db_result_affected_rows(r,&n)&&n==1;}
static bool commit(const scope *s,vr_db_transaction **tx,vr_error *e){if(!own(s,e)||!mixed())return false;vr_db_transaction *t=*tx;*tx=NULL;s->ticket->tx=NULL;return vr_db_transaction_commit(t,e);}
static bool empty(vr_sau_attest_receipt *r){return r&&!r->task[0]&&!r->job[0]&&!r->batch[0]&&!r->request_sha256[0]&&!r->committed&&!r->replayed&&!r->body;}
static void ids(vr_sau_attest_receipt *r,const vr_sau_attest_ticket *t){
    memcpy(r->task,t->task,37);memcpy(r->job,t->job,37);memcpy(r->batch,t->batch,37);
    static const char hex[]="0123456789abcdef";
    for(size_t i=0;i<32;i++){r->request_sha256[2*i]=hex[t->body_sha[i]>>4];r->request_sha256[2*i+1]=hex[t->body_sha[i]&15];}r->request_sha256[64]=0;
}
static bool ledger(const scope *s,vr_db_transaction *tx,const char *key,const char *job,char inbox[65],char event[65],vr_db_result **r,vr_error *e){
    if(!q(s,tx,"SELECT " ROW_SHA("i") " FROM operation_inbox i WHERE i.operation_key=$1 AND i.runtime_engine='rust-sau-publish'"
        " AND i.status='completed' AND i.lease_owner IS NULL AND i.lease_until IS NULL AND i.request_json->>'job_id'=$2 AND i.result_json->>'job_id'=$2"
        " AND i.result_json->>'status' IN ('submitted','unknown') FOR UPDATE",2,(const char *const[]){key,job},r,e)||
        vr_db_result_rows(*r)!=1||!digest(v(*r,0))||!copy(inbox,65,v(*r,0)))return false;
    if(!q(s,tx,"SELECT " ROW_SHA("o") " FROM outbox_events o WHERE o.operation_key=$1 AND o.aggregate_id=$2 AND o.task_name='social_publisher.process_job'"
        " AND o.status='native_completed' AND o.lease_owner IS NULL AND o.lease_until IS NULL FOR UPDATE",2,(const char *const[]){key,job},r,e)||
        vr_db_result_rows(*r)!=1||!digest(v(*r,0))||!copy(event,65,v(*r,0)))return false;
    return q(s,tx,"SELECT (SELECT count(*) FROM outbox_events WHERE operation_key=$1)=1",1,(const char *const[]){key},r,e)&&flag(*r);
}
static bool targets(const scope *s,vr_db_transaction *tx,const char *batch,const char *task,const input *p,vr_db_result **r,vr_error *e){
    /* Batch is already locked. Rust keys(): account string nonempty or
     * default, key nonempty string must match; expected 1..64 unique, exact
     * same task jobs' identities with no omissions or duplicates. */
    return q(s,tx,"WITH b AS (SELECT expected_targets FROM publish_batches WHERE id=$1::uuid AND task_id=$2::uuid AND request_json->>'runtime'='rust-mixed-v1'),"
        " raw AS (SELECT x FROM b,LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(expected_targets)='array' THEN expected_targets ELSE '[]'::jsonb END) AS e(x)),"
        " k AS (SELECT x,(CASE WHEN jsonb_typeof(x->'platform')='string' AND x->>'platform' IN ('bilibili','douyin','xiaohongshu','kuaishou')"
        " THEN (x->>'platform')||':'||(CASE WHEN jsonb_typeof(x->'account_id')='string' AND x->>'account_id'<>'' THEN x->>'account_id' ELSE 'default' END) END) AS key FROM raw),"
        " j AS (SELECT platform::text||':'||COALESCE(account_id::text,'default') AS key FROM publish_jobs WHERE task_id=$2::uuid AND batch_id=$1::uuid)"
        " SELECT (SELECT count(*) FROM k) BETWEEN 1 AND 64 AND (SELECT count(DISTINCT key) FROM k)=(SELECT count(*) FROM k)"
        " AND NOT EXISTS(SELECT 1 FROM k WHERE key IS NULL OR (jsonb_typeof(x->'key')='string' AND x->>'key'<>'' AND x->>'key'<>key))"
        " AND EXISTS(SELECT 1 FROM k WHERE key=$3::text||':'||($4::uuid)::text)"
        " AND (SELECT count(*) FROM j)=(SELECT count(*) FROM k) AND (SELECT count(DISTINCT key) FROM j)=(SELECT count(*) FROM k)"
        " AND NOT EXISTS(SELECT 1 FROM k WHERE NOT EXISTS(SELECT 1 FROM j WHERE j.key=k.key))"
        " AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE batch_id=$1::uuid AND task_id<>$2::uuid)",
        4,(const char *const[]){batch,task,p->platform,p->account},r,e)&&flag(*r);
}
vr_sau_attest_result vr_sau_receipt_attest_draft(vr_db_pool *db,const char *marker,const vr_sau_attest_operator *op,vr_sau_attest_ticket *ticket,
    const char *task,const char *job,const char *json,size_t n,const atomic_bool *cancel,vr_sau_attest_receipt *out,vr_error *e){
    scope s={ticket,db,marker,op,cancel};vr_error hidden={0};if(e)vr_error_set(e,VR_ERROR_CONFLICT,"SAU operator receipt private verification held");e=&hidden;
    if(!empty(out)||!authority())return VR_SAU_ATTEST_HELD;
    if(!uuid(task)||!uuid(job)||!json||!n||n>MAX_BODY)return VR_SAU_ATTEST_INVALID;
    char *body=malloc(n);if(!body)return VR_SAU_ATTEST_HELD;memcpy(body,json,n);
    if(!consume(&s,task,job,body,n)||!own(&s,e)){vr_crypto_clear(body,n);free(body);return VR_SAU_ATTEST_HELD;}
    s.marker=ticket->marker;task=ticket->task;job=ticket->job;input p={0};
    bool parsed=parse(body,n,&p);vr_crypto_clear(body,n);free(body);
    if(!parsed){wipe(&p);return VR_SAU_ATTEST_INVALID;}
    if(!mixed()){wipe(&p);return VR_SAU_ATTEST_CONFLICT;}
    if(!p.attest){wipe(&p);return VR_SAU_ATTEST_HELD;}
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char batch[37],active_batch[37],key[64],state[16],batch_keep[65],job_keep[65],response_keep[65],inbox[65],event[65],post_inbox[65],post_event[65],confirmed_at[64];
    vr_sau_attest_result result=VR_SAU_ATTEST_HELD;bool write_attempted=false,replay=false;char *response=NULL;
    if(!own(&s,e)||!mixed()||!vr_db_transaction_begin(db,&tx,e))goto done;ticket->tx=tx;
    if(!q(&s,tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,e)||!q(&s,tx,"SELECT status::text,runtime_owner,active_publish_batch_id::text FROM tasks WHERE id=$1::uuid FOR UPDATE",1,&task,&r,e))goto done;
    if(vr_db_result_rows(r)==0){result=VR_SAU_ATTEST_NOT_FOUND;goto done;}
    if(vr_db_result_rows(r)!=1||!v(r,0)||eq(v(r,0),"canceled")||!eq(v(r,1),"rust")||!uuid(v(r,2))||!copy(active_batch,sizeof(active_batch),v(r,2))){result=VR_SAU_ATTEST_CONFLICT;goto done;}
    if(!q(&s,tx,"SELECT id FROM accounts WHERE id=$1::uuid AND platform::text=$2 FOR UPDATE",2,(const char *const[]){p.account,p.platform},&r,e))goto done;
    if(vr_db_result_rows(r)!=1){result=VR_SAU_ATTEST_CONFLICT;goto done;}
    snprintf(key,sizeof(key),"publish-job:%s",job);
    if(!q(&s,tx,"SELECT p.batch_id::text,p.platform::text,p.account_id::text,p.state::text,p.operation_key,p.started_at IS NOT NULL AND isfinite(p.started_at),"
        " p.lease_owner IS NULL AND p.lease_until IS NULL,p.external_id IS NULL OR p.external_id='',p.external_url IS NULL OR p.external_url='',"
        " p.response_json->'runtime'='\"rust\"'::jsonb AND p.response_json->'driver'='\"sau\"'::jsonb AND p.response_json->'receipt_verified'='false'::jsonb AND NOT (p.response_json ? 'operator_receipt'),"
        " p.response_json->'operator_receipt'=$3::jsonb AND p.external_id=$4::text," JOB_KEEP "," RESPONSE_KEEP
        " FROM publish_jobs p WHERE p.id=$1::uuid AND p.task_id=$2::uuid FOR UPDATE",
        4,(const char *const[]){job,task,p.attest,p.external},&r,e))goto done;
    if(vr_db_result_rows(r)==0){result=VR_SAU_ATTEST_NOT_FOUND;goto done;}
    if(vr_db_result_rows(r)!=1||!uuid(v(r,0))||!copy(batch,sizeof(batch),v(r,0))||!eq(active_batch,batch)||!eq(v(r,1),p.platform)||!eq(v(r,2),p.account)||
        !copy(state,sizeof(state),v(r,3))||!eq(v(r,4),key)||!eq(v(r,5),"t")||!eq(v(r,6),"t")||!digest(v(r,11))||!copy(job_keep,sizeof(job_keep),v(r,11))){result=VR_SAU_ATTEST_CONFLICT;goto done;}
    memcpy(ticket->batch,batch,37);
    replay=eq(state,"published")&&eq(v(r,10),"t");
    bool eligible=(eq(state,"submitted")||eq(state,"unknown"))&&eq(v(r,7),"t")&&eq(v(r,8),"t")&&eq(v(r,9),"t")&&digest(v(r,12))&&copy(response_keep,sizeof(response_keep),v(r,12));
    if(!ledger(&s,tx,key,job,inbox,event,&r,e)){result=VR_SAU_ATTEST_CONFLICT;goto done;}
    if(!q(&s,tx,"SELECT " BATCH_KEEP " FROM publish_batches b WHERE b.id=$1::uuid AND b.task_id=$2::uuid FOR UPDATE",2,(const char *const[]){batch,task},&r,e)||vr_db_result_rows(r)!=1||!digest(v(r,0))||!copy(batch_keep,sizeof(batch_keep),v(r,0))||
        !targets(&s,tx,batch,task,&p,&r,e)){result=VR_SAU_ATTEST_CONFLICT;goto done;}
    char buf[300];int length=snprintf(buf,sizeof(buf),"{\"job_id\":\"%s\",\"batch_id\":\"%s\",\"state\":\"published\",\"external_id\":\"%s\",\"verification\":\"operator_creator_center\"}",job,batch,p.external);
    if(length<0||(size_t)length>=sizeof(buf)||!(response=strdup(buf)))goto done;
    if(replay){if(!commit(&s,&tx,e))goto done;ids(out,ticket);out->committed=true;out->replayed=true;out->body=response;response=NULL;result=VR_SAU_ATTEST_OK;goto done;}
    if(!eligible){result=VR_SAU_ATTEST_CONFLICT;goto done;}
    char advisory[128];int k=snprintf(advisory,sizeof(advisory),"videoroll:sau-receipt:%s:%s",p.platform,p.external);if(k<0||(size_t)k>=sizeof(advisory))goto done;
    if(!q(&s,tx,"SELECT pg_advisory_xact_lock(hashtextextended($1,0))",1,(const char *const[]){advisory},&r,e)||
        !q(&s,tx,"SELECT NOT EXISTS(SELECT 1 FROM publish_jobs WHERE platform::text=$1 AND external_id=$2 AND id<>$3::uuid)",
        3,(const char *const[]){p.platform,p.external,job},&r,e)||!flag(r)){result=VR_SAU_ATTEST_CONFLICT;goto done;}
    if(!q(&s,tx,"SELECT to_char(clock_timestamp() AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')",0,NULL,&r,e)||
        vr_db_result_rows(r)!=1||!copy(confirmed_at,sizeof(confirmed_at),v(r,0)))goto done;
    write_attempted=true;
    if(!q(&s,tx,"UPDATE publish_jobs SET state='published',external_id=$2::text,response_json=jsonb_set(jsonb_set(response_json,'{operator_receipt}',$3::jsonb,true),"
        " '{operator_confirmed_at}',to_jsonb($4::text),true),finished_at=now(),updated_at=now() WHERE id=$1::uuid",
        4,(const char *const[]){job,p.external,p.attest,confirmed_at},&r,e)||!one(r))goto done;
    if(!vr_publish_sau_attested_reconcile_private(tx,ticket,task,job,batch,p.account,p.platform,p.external,p.attest,e))goto done;
    if(!q(&s,tx,"SELECT " JOB_KEEP "," RESPONSE_KEEP ",p.state='published' AND p.external_id=$2 AND p.response_json->'operator_receipt'=$3::jsonb"
        " AND p.response_json->'receipt_verified'='false'::jsonb AND p.response_json->'operator_confirmed_at'=to_jsonb($4::text)"
        " AND p.finished_at=now() AND p.updated_at=now() FROM publish_jobs p WHERE p.id=$1::uuid FOR UPDATE",
        4,(const char *const[]){job,p.external,p.attest,confirmed_at},&r,e)||vr_db_result_rows(r)!=1||!eq(v(r,0),job_keep)||!eq(v(r,1),response_keep)||!eq(v(r,2),"t")||
        !ledger(&s,tx,key,job,post_inbox,post_event,&r,e)||!eq(post_inbox,inbox)||!eq(post_event,event))goto done;
    /* Recheck full original batch identity and complete target set AFTER
     * shared reducer, preserving every batch field outside its documented
     * state/finished/updated mutation. Actual aggregate/current-task/event
     * parity remains an explicit later joint fixture qualification. */
    if(!q(&s,tx,"SELECT " BATCH_KEEP ",b.updated_at=now() AND ((b.state='active' AND b.finished_at IS NULL) OR"
        " (b.state IN ('succeeded','partial_failed','failed') AND b.finished_at IS NOT NULL AND isfinite(b.finished_at)))"
        " FROM publish_batches b JOIN tasks t ON t.id=b.task_id WHERE b.id=$1::uuid AND b.task_id=$2::uuid"
        " AND t.active_publish_batch_id=b.id AND t.runtime_owner='rust' AND t.status<>'canceled' AND b.request_json->>'runtime'='rust-mixed-v1' FOR UPDATE OF b,t",
        2,(const char *const[]){batch,task},&r,e)||vr_db_result_rows(r)!=1||!eq(v(r,0),batch_keep)||!eq(v(r,1),"t")||
        !targets(&s,tx,batch,task,&p,&r,e)||!commit(&s,&tx,e))goto done;
    ids(out,ticket);out->committed=true;out->body=response;response=NULL;result=VR_SAU_ATTEST_OK;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);ticket->tx=NULL;
    if(write_attempted&&!out->committed){ids(out,ticket);result=VR_SAU_ATTEST_UNKNOWN_RETAINED;}
    free(response);wipe(&p);return result;
}
