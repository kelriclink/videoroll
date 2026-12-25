#define _POSIX_C_SOURCE 200809L
#include "videoroll/publish_cancel_reconcile.h"
#include "videoroll/agent_verification.h"
#include <yyjson.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* This module only records uncertainty and admits database outbox receipts.
 * Caller owns the original Task -> Workflow -> Job locks and transaction. */
typedef enum { ACTIVE, SUCCEEDED, PARTIAL_FAILED, FAILED } batch_state;
static const char *state_name(batch_state s){
    switch(s){case SUCCEEDED:return "succeeded";case PARTIAL_FAILED:return "partial_failed";case FAILED:return "failed";default:return "active";}
}
static batch_state parse_state(const char *s){
    if(s&&!strcmp(s,"succeeded"))return SUCCEEDED;
    if(s&&!strcmp(s,"partial_failed"))return PARTIAL_FAILED;
    if(s&&!strcmp(s,"failed"))return FAILED;
    return ACTIVE;
}
static bool fail(vr_error *e,vr_error_code code,const char *message){vr_error_set(e,code,"%s",message);return false;}
static bool conflict(vr_error *e,const char *message){return fail(e,VR_ERROR_CONFLICT,message);}
static bool internal(vr_error *e){return fail(e,VR_ERROR_INTERNAL,"publish cancellation reconciliation failed");}
static bool execute(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);vr_db_result_free(r);return ok;
}
static bool col_eq(vr_db_result *r,size_t row,size_t col,const char *s){
    const char *p=vr_db_result_value(r,row,col,NULL);return p&&!strcmp(p,s);
}
static yyjson_doc *doc_col(vr_db_result *r,size_t row,size_t col){
    size_t len=0;const char *p=vr_db_result_value(r,row,col,&len);
    return p?yyjson_read(p,len,0):NULL;
}
static bool val_eq(yyjson_val *v,const char *s){
    size_t n=strlen(s);return yyjson_is_str(v)&&yyjson_get_len(v)==n&&!memcmp(yyjson_get_str(v),s,n);
}
static bool uuid_text(yyjson_val *v,char out[37]){
    unsigned char b[16];if(!yyjson_is_str(v)||!vr_agent_uuid_parse(yyjson_get_str(v),yyjson_get_len(v),b))return false;
    const char hex[]="0123456789abcdef";size_t at=0;
    for(size_t i=0;i<16;i++){if(i==4||i==6||i==8||i==10)out[at++]='-';out[at++]=hex[b[i]>>4];out[at++]=hex[b[i]&15];}
    out[at]='\0';return true;
}
enum { MAX_TARGETS=64 };
typedef struct {char *key[MAX_TARGETS];size_t count;} target_list;
static void free_targets(target_list *t){for(size_t i=0;i<t->count;i++)free(t->key[i]);*t=(target_list){0};}
static bool target_keys(yyjson_val *v,target_list *t,vr_error *e){
    if(!yyjson_is_arr(v))return conflict(e,"publish batch expected_targets must be a list");
    size_t n=yyjson_arr_size(v);
    if(!n||n>MAX_TARGETS)return conflict(e,"publish batch target count outside 1..64");
    for(size_t i=0;i<n;i++){
        yyjson_val *item=yyjson_arr_get(v,i),*p=yyjson_obj_get(item,"platform"),
                   *a=yyjson_obj_get(item,"account_id"),*k=yyjson_obj_get(item,"key");
        if(!val_eq(p,"bilibili")&&!val_eq(p,"douyin")&&!val_eq(p,"xiaohongshu")&&!val_eq(p,"kuaishou"))
            return conflict(e,"invalid original publish target platform");
        size_t pl=yyjson_get_len(p),al=yyjson_is_str(a)&&yyjson_get_len(a)?yyjson_get_len(a):7;
        const char *account=yyjson_is_str(a)&&yyjson_get_len(a)?yyjson_get_str(a):"default";
        if(al>SIZE_MAX-pl-2)return internal(e);
        char *key=malloc(pl+al+2);if(!key)return internal(e);
        memcpy(key,yyjson_get_str(p),pl);key[pl]=':';memcpy(key+pl+1,account,al);key[pl+al+1]='\0';
        if(yyjson_is_str(k)&&yyjson_get_len(k)&&!val_eq(k,key)){free(key);return conflict(e,"publish target key does not match its platform/account");}
        for(size_t j=0;j<t->count;j++)if(!strcmp(t->key[j],key)){free(key);return conflict(e,"duplicate publish target in batch");}
        t->key[t->count++]=key;
    }
    return true;
}
/* Dynamic exact strings, bounded only by allocation and Rust's per-batch 64 targets.
 * All historical batches must be examined, including malformed non-current ones. */
typedef struct {char **slots;size_t cap,used;} key_set;
static size_t hash_key(const char *s){
    uint64_t h=UINT64_C(14695981039346656037);for(;*s;s++){h^=(unsigned char)*s;h*=UINT64_C(1099511628211);}return (size_t)h;
}
static void set_free(key_set *s){for(size_t i=0;i<s->cap;i++)free(s->slots[i]);free(s->slots);}
static bool set_insert(key_set *s,char **key,bool *fresh,vr_error *e){
    if(!s->cap||s->used>=s->cap/2){
        if(s->cap>SIZE_MAX/2/sizeof(char *))return internal(e);
        size_t cap=s->cap?s->cap*2:128;
        char **p=calloc(cap,sizeof(*p));if(!p)return internal(e);
        for(size_t i=0;i<s->cap;i++)if(s->slots[i]){
            size_t j=hash_key(s->slots[i])&(cap-1);while(p[j])j=(j+1)&(cap-1);
            p[j]=s->slots[i];
        }
        free(s->slots);s->slots=p;s->cap=cap;
    }
    size_t i=hash_key(*key)&(s->cap-1);
    while(s->slots[i]){if(!strcmp(s->slots[i],*key)){*fresh=false;return true;}i=(i+1)&(s->cap-1);}
    s->slots[i]=*key;*key=NULL;s->used++;*fresh=true;return true;
}
static batch_state evaluate(const target_list *t,vr_db_result *rows,yyjson_val *outcomes){
    bool success=false,failure=false,pending=false;
    for(size_t i=0;i<t->count;i++){
        const char *s=NULL;
        for(size_t j=0;j<vr_db_result_rows(rows);j++)if(col_eq(rows,j,0,t->key[i])){
            s=vr_db_result_value(rows,j,1,NULL);break;
        }
        if(!s){yyjson_val *v=yyjson_obj_get(yyjson_obj_get(outcomes,t->key[i]),"state");if(yyjson_is_str(v))s=yyjson_get_str(v);}
        if(s&&(!strcmp(s,"submitted")||!strcmp(s,"published")))success=true;
        else if(s&&(!strcmp(s,"failed")||!strcmp(s,"unknown")))failure=true;
        else pending=true;
    }
    return pending?ACTIVE:!failure?SUCCEEDED:success?PARTIAL_FAILED:FAILED;
}
static bool enqueue(vr_db_transaction *tx,const char *task,const char *batch,batch_state state,bool cleanup,
                    const char *finished,vr_error *e){
    /* Same outbox admission envelope/deduplication as publish_batch_events::enqueue.
     * No consumer or external action is invoked. */
    static const char event_sql[]=
        "INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,available_at,status)"
        " SELECT gen_random_uuid(),'workflow.publish.finished','publish_batch',$2::uuid::text,'rust.publish.batch_finished',"
        " jsonb_build_object('args',jsonb_build_array($2::uuid,$3::text,$1::uuid)),"
        " 'workflow-publish-finished:'||$2::uuid::text||':'||$3::text,now(),'native_pending'"
        " WHERE NOT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key='workflow-publish-finished:'||$2::uuid::text||':'||$3::text)";
    static const char cleanup_sql[]=
        "INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,available_at,status)"
        " SELECT gen_random_uuid(),'publish.cleanup','publish_batch',$2::uuid::text,'rust.publish.cleanup',"
        " jsonb_build_object('args',jsonb_build_array($1::uuid,$2::uuid)),"
        " 'publish-cleanup:'||$2::uuid::text,COALESCE($3::timestamptz,clock_timestamp())+interval '24 hours','native_pending'"
        " WHERE NOT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key='publish-cleanup:'||$2::uuid::text)";
    return execute(tx,cleanup?cleanup_sql:event_sql,3,(const char *const[]){task,batch,cleanup?finished:state_name(state)},e);
}
static bool settle_parent(vr_db_transaction *tx,const char *task,const char *batch,yyjson_val *request,batch_state state,vr_error *e){
    yyjson_val *parent=yyjson_obj_get(request,"auto_parent");if(!parent||yyjson_is_null(parent))return true;
    char flow[37],job[37],generation[16],ticket[64];
    if(!uuid_text(yyjson_obj_get(parent,"workflow_id"),flow)||!uuid_text(yyjson_obj_get(parent,"job_id"),job))
        return conflict(e,"invalid automatic batch parent identity");
    yyjson_val *g=yyjson_obj_get(parent,"generation");int64_t gen=INT64_MAX;
    if(yyjson_is_sint(g))gen=yyjson_get_sint(g);
    else if(yyjson_is_uint(g)&&yyjson_get_uint(g)<=(uint64_t)INT64_MAX)gen=(int64_t)yyjson_get_uint(g);
    if(gen<INT32_MIN||gen>INT32_MAX)return conflict(e,"invalid automatic batch generation");
    snprintf(generation,sizeof(generation),"%lld",(long long)gen);snprintf(ticket,sizeof(ticket),"native-batch:%s",batch);
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,"SELECT state FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer FOR UPDATE",3,(const char *const[]){flow,task,generation},&r,e);
    if(!ok){vr_db_result_free(r);return false;}
    bool parent_ok=vr_db_result_rows(r)==1&&(col_eq(r,0,0,"running")||col_eq(r,0,0,"unknown"));
    vr_db_result_free(r);r=NULL;
    ok=vr_db_transaction_query(tx,"SELECT state FROM vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid AND generation=$4::integer AND stage='publish' AND external_ticket=$5::text FOR UPDATE",5,(const char *const[]){job,flow,task,generation,ticket},&r,e);
    if(!ok){vr_db_result_free(r);return false;}
    bool awaiting=vr_db_result_rows(r)==1&&col_eq(r,0,0,"awaiting"),unknown=vr_db_result_rows(r)==1&&col_eq(r,0,0,"unknown");
    vr_db_result_free(r);
    if(state==ACTIVE||!parent_ok||(!awaiting&&!unknown))return true;
    bool success=state==SUCCEEDED;if(!success&&unknown)return true;
    const char *next=success?"succeeded":"unknown",*why=success?NULL:"native batch contains failed or unverified target receipts",*confirmed=success?"true":"false",*target=state_name(state);
    return execute(tx,"UPDATE vr2_jobs SET state=$2::text,result=jsonb_build_object('batch_id',$3::uuid,'confirmed',$4::boolean,'batch_state',$5::text),last_error=$6::text,finished_at=now(),updated_at=now() WHERE id=$1::uuid",6,(const char *const[]){job,next,batch,confirmed,target,why},e)&&
           execute(tx,"UPDATE vr2_workflows SET state=$2::text,last_error=$3::text,updated_at=now() WHERE id=$1::uuid",3,(const char *const[]){flow,next,why},e)&&
           execute(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$3::text,jsonb_build_object('batch_id',$4::uuid,'confirmed',$5::boolean,'batch_state',$6::text))",6,(const char *const[]){flow,job,success?"workflow.succeeded":"job.unknown",batch,confirmed,target},e);
}
#define CHRONO_VALID(col) "CASE WHEN " col " IS NULL THEN true WHEN NOT isfinite(" col ") THEN false WHEN extract(year FROM " col " AT TIME ZONE 'UTC')>262142 THEN false ELSE true END"
static bool reconcile(vr_db_transaction *tx,const char *task,const char *batch,vr_error *e){
    vr_db_result *b=NULL,*r=NULL;yyjson_doc *expected=NULL,*outcomes=NULL,*request=NULL,*historical=NULL;
    target_list keys={0};key_set seen={0};bool ok=false;
    const char *p[]={task,batch};
    if(!vr_db_transaction_query(tx,"SELECT state,expected_targets::text,outcomes_json::text,finished_at IS NULL," CHRONO_VALID("finished_at") ",request_json::text FROM publish_batches WHERE task_id=$1::uuid AND id=$2::uuid FOR UPDATE",2,p,&b,e))goto done;
    if(!vr_db_result_rows(b)){conflict(e,"original publish batch missing during reconciliation");goto done;}
    expected=doc_col(b,0,1);outcomes=doc_col(b,0,2);if(!expected||!outcomes){internal(e);goto done;}
    if(!target_keys(yyjson_doc_get_root(expected),&keys,e))goto done;
    if(!vr_db_transaction_query(tx,"SELECT platform::text||':'||COALESCE(account_id::text,'default'),CASE WHEN state::text='submitted' AND response_json->>'runtime'='rust' AND response_json->>'receipt_verified'='false' AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL THEN 'unknown' ELSE state::text END FROM publish_jobs WHERE batch_id=$1::uuid ORDER BY updated_at DESC,created_at DESC,id DESC",1,&batch,&r,e))goto done;
    batch_state target=evaluate(&keys,r,yyjson_doc_get_root(outcomes));const char *name=state_name(target);
    vr_db_result_free(r);r=NULL;free_targets(&keys);
    if(!execute(tx,"UPDATE publish_batches SET state=$2::text,finished_at=CASE WHEN $2::text='succeeded' AND state<>'succeeded' THEN now() WHEN $3::boolean THEN COALESCE(finished_at,now()) ELSE NULL END,updated_at=now() WHERE id=$1::uuid",3,(const char *const[]){batch,name,target==ACTIVE?"false":"true"},e))goto done;
    if(target!=ACTIVE){
        bool prior_same=col_eq(b,0,0,name);
        if(prior_same&&!col_eq(b,0,4,"t")){internal(e);goto done;}
        if((!prior_same||col_eq(b,0,3,"t"))&&!enqueue(tx,task,batch,target,false,NULL,e))goto done;
    }
    /* Keep original created_at DESC/id DESC traversal. Rank finished timestamp
     * from this same row snapshot, rather than rereading during retention. */
    if(!vr_db_transaction_query(tx,"SELECT id::text,state,expected_targets::text,finished_at::text,cleanup_enqueued_at IS NOT NULL," CHRONO_VALID("finished_at") "," CHRONO_VALID("cleanup_enqueued_at") ",row_number() OVER(ORDER BY finished_at DESC NULLS LAST,id DESC)::text FROM publish_batches WHERE task_id=$1::uuid ORDER BY created_at DESC,id DESC",1,&task,&r,e))goto done;
    bool current_batch=false,cleanup_allowed=false,active=false,good=false,all_succeeded=true;
    unsigned long long best_rank=ULLONG_MAX;const char *finished=NULL;
    for(size_t i=0;i<vr_db_result_rows(r);i++){
        historical=doc_col(r,i,2);if(!historical){internal(e);goto done;}
        yyjson_val *v=yyjson_doc_get_root(historical);
        if(yyjson_is_arr(v)&&!yyjson_arr_size(v)){yyjson_doc_free(historical);historical=NULL;continue;}
        if(!target_keys(v,&keys,e))goto done;
        bool current=false;
        for(size_t j=0;j<keys.count;j++){
            bool fresh=false;if(!set_insert(&seen,&keys.key[j],&fresh,e))goto done;current|=fresh;
        }
        free_targets(&keys);yyjson_doc_free(historical);historical=NULL;
        if(!current)continue;
        if(!col_eq(r,i,5,"t")||!col_eq(r,i,6,"t")){internal(e);goto done;}
        batch_state state=parse_state(vr_db_result_value(r,i,1,NULL));
        active|=state==ACTIVE;good|=state==SUCCEEDED||state==PARTIAL_FAILED;all_succeeded&=state==SUCCEEDED;
        if(col_eq(r,i,0,batch)){current_batch=true;cleanup_allowed=!col_eq(r,i,4,"t");}
        const char *ts=vr_db_result_value(r,i,3,NULL),*rank=vr_db_result_value(r,i,7,NULL);
        if(ts&&rank){unsigned long long n=strtoull(rank,NULL,10);if(n<best_rank){best_rank=n;finished=ts;}}
    }
    if(!current_batch){ok=true;goto done;}
    const char *status=active?"publishing":all_succeeded?"published":good?"publishing":"failed";
    const char *code=active||all_succeeded?NULL:good?"PUBLISH_PARTIAL_FAILURE":"PUBLISH_FAILED";
    const char *message=active||all_succeeded?NULL:good?"one or more publish targets failed; retry only failed targets":"all publish targets failed";
    if(!execute(tx,"UPDATE tasks SET status=$2::task_status,error_code=$3::text,error_message=$4::text,updated_at=now() WHERE id=$1::uuid AND status<>'canceled'::task_status",4,(const char *const[]){task,status,code,message},e))goto done;
    if(all_succeeded&&cleanup_allowed&&!enqueue(tx,task,batch,target,true,finished,e))goto done;
    request=doc_col(b,0,5);if(!request){internal(e);goto done;}
    ok=settle_parent(tx,task,batch,yyjson_doc_get_root(request),target,e);
done:
    free_targets(&keys);set_free(&seen);yyjson_doc_free(historical);yyjson_doc_free(expected);yyjson_doc_free(outcomes);yyjson_doc_free(request);
    vr_db_result_free(b);vr_db_result_free(r);return ok;
}
bool vr_publish_cancel_mark_uncertain(vr_db_transaction *tx,const char *flow,vr_error *e){
    static const char details[]="{\"recovery\":\"unknown\",\"error\":\"native publisher canceled while external result uncertain\",\"native_bilibili\":true,\"confirmed\":false,\"verify_platform_before_retry\":true}";
    vr_db_result *r=NULL;bool ok=false;char id[37],batch[37],task[37];
    if(!vr_db_transaction_query(tx,"SELECT COALESCE(configuration->'bilibili_direct_v1'->>'publish_job_id',configuration->>'bilibili_auto_job_id')::uuid::text FROM vr2_workflows WHERE id=$1::uuid",1,&flow,&r,e))goto done;
    const char *v=vr_db_result_value(r,0,0,NULL);
    if(!v){ok=true;goto done;}
    if(strlen(v)!=36){internal(e);goto done;}memcpy(id,v,37);
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"UPDATE publish_jobs SET state='unknown',upload_active=false,lease_owner=NULL,lease_until=NULL,heartbeat_at=now(),finished_at=COALESCE(finished_at,now()),response_json=CASE WHEN response_json IS NULL THEN $2::jsonb WHEN jsonb_typeof(response_json)='object' THEN response_json||jsonb_build_object('previous_response',response_json)||$2::jsonb ELSE jsonb_build_object('previous_response',response_json)||$2::jsonb END,updated_at=now() WHERE id=$1::uuid AND state='submitting' AND platform::text='bilibili' AND task_id=(SELECT task_id FROM vr2_workflows WHERE id=$3::uuid)",3,(const char *const[]){id,details,flow},&r,e))goto done;
    unsigned long changed=0;if(!vr_db_result_affected_rows(r,&changed)){internal(e);goto done;}
    vr_db_result_free(r);r=NULL;if(!changed){ok=true;goto done;}
    if(!execute(tx,"UPDATE operation_inbox SET status='completed',result_json=CASE WHEN result_json IS NULL THEN $2::jsonb ELSE jsonb_build_object('previous_result',result_json)||$2::jsonb END,completed_at=now(),lease_owner=NULL,lease_until=NULL,updated_at=now() WHERE operation_key='publish-job:'||$1::uuid::text AND runtime_engine='python' AND status='processing' AND lease_owner='rust-v2'",2,(const char *const[]){id,details},e))goto done;
    if(!vr_db_transaction_query(tx,"SELECT batch_id::text FROM publish_jobs WHERE id=$1::uuid",1,(const char *const[]){id},&r,e))goto done;
    if(vr_db_result_rows(r)!=1){internal(e);goto done;}
    v=vr_db_result_value(r,0,0,NULL);
    if(v){
        if(strlen(v)!=36){internal(e);goto done;}memcpy(batch,v,37);vr_db_result_free(r);r=NULL;
        if(!vr_db_transaction_query(tx,"SELECT task_id::text FROM publish_jobs WHERE id=$1::uuid",1,(const char *const[]){id},&r,e))goto done;
        v=vr_db_result_value(r,0,0,NULL);if(!v||strlen(v)!=36){internal(e);goto done;}memcpy(task,v,37);
        ok=reconcile(tx,task,batch,e);
    }else ok=execute(tx,"UPDATE tasks SET status='failed'::task_status,error_code='PUBLISH_OUTCOME_UNKNOWN',error_message='Bilibili outcome uncertain: verify the archive on the platform before retry',updated_at=now() WHERE id=(SELECT task_id FROM publish_jobs WHERE id=$1::uuid) AND runtime_owner='rust' AND status='publishing'::task_status",1,(const char *const[]){id},e);
done:vr_db_result_free(r);return ok;
}
