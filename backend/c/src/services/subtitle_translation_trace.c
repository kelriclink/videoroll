#define _POSIX_C_SOURCE 200809L
#include "subtitle_translation_trace.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TRACE_LIMIT 16000U
struct vr_translation_trace {
    vr_db_pool *db;
    const vr_native_subtitle_lease *lease;
    char id[37],pending[4*TRACE_LIMIT+1];
    size_t seen,saved,chars,bytes;
    struct timespec last;
    bool flushed,done,agent;
};

/* Keep telemetry errors local: never poison the worker's error or transaction. */
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const *args,bool one,char *id){
    vr_error ignored={0};
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,sql,n,args,&r,&ignored);
    if(ok&&one)ok=vr_db_result_rows(r)==1;
    if(ok&&id){
        const char *s=vr_db_result_value(r,0,0,NULL);
        ok=s&&strlen(s)==36;
        if(ok)memcpy(id,s,37);
    }
    vr_db_result_free(r);
    return ok;
}

static vr_db_transaction *fenced(vr_translation_trace *t){
    const vr_native_subtitle_lease *l=t->lease;
    const char *p[]={l->workflow_id,l->task_id,l->job_id,l->lease_token};
    vr_error ignored={0};
    vr_db_transaction *tx=NULL;
    if(!vr_db_transaction_begin(t->db,&tx,&ignored))return NULL;
    if(query(tx,"SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','1s',true)",0,NULL,false,NULL)&&
       query(tx,"SELECT id FROM pipeline_runs WHERE id=$1::uuid AND task_id=$2::uuid"
            " AND engine='rust-v2' AND state='running' FOR UPDATE",2,p,true,NULL)&&
       query(tx,"SELECT id FROM operation_inbox WHERE workflow_id=$1::uuid AND task_id=$2::uuid"
            " AND id=$3::uuid AND runtime_engine='rust-v2' AND stage='subtitle' AND status='running'"
            " AND lease_token=$4::uuid AND lease_until>clock_timestamp() FOR UPDATE",4,p,true,NULL))return tx;
    vr_db_transaction_rollback(tx);
    return NULL;
}

static bool event(vr_translation_trace *t,vr_db_transaction *tx,const char *kind,const char *action,
    const char *status,const char *delta){
    const char *args[]={t->id,action,status,t->seen>TRACE_LIMIT?"true":"false",
        t->agent?"output_delta":"thinking_delta",delta,t->lease->workflow_id,t->lease->job_id,kind};
    return query(tx,"WITH appended AS (INSERT INTO translation_agent_events(id,run_id,kind,action,status,event)"
        " SELECT gen_random_uuid(),id,'llm',$2::text,$3::text,jsonb_build_object('kind','llm','action',$2::text,"
        " 'status',$3::text,'model',query,'metadata',jsonb_build_object('thinking',true,'stream',true,'truncated',$4::boolean),"
        " 'output',CASE WHEN $6::text IS NULL THEN '{}'::jsonb ELSE jsonb_build_object($5::text,$6::text) END)"
        " FROM translation_agent_runs WHERE id=$1::uuid RETURNING run_id)"
        " INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) SELECT gen_random_uuid(),$7::uuid,$8::uuid,"
        " $9::text,jsonb_build_object('run_id',run_id,'status',$3::text) FROM appended RETURNING id",9,args,true,NULL);
}

vr_translation_trace *vr_translation_trace_start(vr_db_pool *db,const vr_native_subtitle_lease *lease,
    const char *model,const char *operation){
    vr_translation_trace *t=calloc(1,sizeof(*t));
    if(!t)return NULL;
    t->db=db;t->lease=lease;t->agent=!strcmp(operation,"rag_agent");
    const char *p[]={lease->job_id,lease->lease_token,lease->task_id,model,operation,
        t->agent?"Agent 实时输出":"字幕翻译 Think"};
    vr_error ignored={0};
    vr_db_transaction *tx=fenced(t);
    /* Parallel siblings share a lease. Interrupt only a previous owner's runs. */
    if(tx&&query(tx,"UPDATE translation_agent_runs SET status='interrupted',finished_at=now(),updated_at=now(),"
            " error='worker interrupted' WHERE agent_type='subtitle_translation_thinking' AND status='running'"
            " AND checkpoint->>'native_job_id'=$1 AND checkpoint->>'native_lease' IS DISTINCT FROM $2",2,p,false,NULL)&&
       query(tx,"INSERT INTO translation_agent_runs(id,agent_type,status,task_id,term,domain,query,checkpoint,lease_owner)"
            " VALUES(gen_random_uuid(),'subtitle_translation_thinking','running',$3::uuid,$6,'subtitle_translation',"
            " left($4::text,255),jsonb_build_object('native_job_id',$1::text,'native_lease',$2::text,'operation',$5::text),"
            " $2::text) RETURNING id",6,p,true,t->id)&&
       event(t,tx,"agent_run.started","translation_thinking.started","running",NULL)){
        if(vr_db_transaction_commit(tx,&ignored))return t;
    }else if(tx)vr_db_transaction_rollback(tx);
    free(t);return NULL;
}

static void flush(vr_translation_trace *t){
    if(!t->bytes)return;
    const char *p[]={t->id,t->lease->lease_token};
    vr_error ignored={0};
    /* PostgreSQL text cannot represent U+0000; don't silently persist a prefix. */
    vr_db_transaction *tx=memchr(t->pending,0,t->bytes)?NULL:fenced(t);
    t->pending[t->bytes]=0;
    if(tx&&query(tx,"UPDATE translation_agent_runs SET updated_at=now() WHERE id=$1::uuid"
            " AND status='running' AND lease_owner=$2 RETURNING id",2,p,true,NULL)&&
       event(t,tx,"agent_run.step_appended",t->agent?"agent_output.delta":"translation_thinking.delta","running",t->pending)){
        if(vr_db_transaction_commit(tx,&ignored))t->saved+=t->chars;
    }else if(tx)vr_db_transaction_rollback(tx);
    t->bytes=t->chars=0;
    t->flushed=clock_gettime(CLOCK_MONOTONIC,&t->last)==0;
}

static void append(vr_translation_trace *t,const char *text,size_t n){
    /* yyjson validated UTF-8. Count leading bytes, including those beyond the cap. */
    size_t take=n;
    for(size_t i=0;i<n;i++)if(((unsigned char)text[i]&0xc0U)!=0x80U){
        t->seen++;
        if(t->saved+t->chars<TRACE_LIMIT)t->chars++;
        else if(take==n)take=i;
    }
    memcpy(t->pending+t->bytes,text,take);t->bytes+=take;
    struct timespec now;
    /* Rust evaluates the deadline on a visible delta, not on an idle timer. */
    if(!t->flushed||t->bytes>=4096||clock_gettime(CLOCK_MONOTONIC,&now)!=0||
       now.tv_sec-t->last.tv_sec>1||(now.tv_sec-t->last.tv_sec==1&&now.tv_nsec>=t->last.tv_nsec))flush(t);
}

void vr_translation_trace_line(vr_translation_trace *t,const char *line,size_t n){
    if(!t||t->done)return;
    while(n&&strchr(" \r\t",*line)&&*line){line++;n--;}
    if(n<5||memcmp(line,"data:",5))return;
    line+=5;n-=5;
    while(n&&strchr(" \r\t",*line)&&*line){line++;n--;}
    while(n&&line[n-1]&&strchr(" \r\t",line[n-1]))n--;
    if(n==6&&!memcmp(line,"[DONE]",6)){t->done=true;return;}
    yyjson_doc *doc=yyjson_read(line,n,0);
    yyjson_val *root=yyjson_doc_get_root(doc),*error=yyjson_obj_get(root,"error");
    if(!error||yyjson_is_null(error)){
        yyjson_val *choice=yyjson_arr_get_first(yyjson_obj_get(root,"choices"));
        yyjson_val *delta=yyjson_obj_get(choice,"delta");
        if(!delta)delta=yyjson_obj_get(choice,"message");
        yyjson_val *v=yyjson_obj_get(delta,t->agent?"content":"reasoning_content");
        if(!t->agent&&!yyjson_is_str(v))v=yyjson_obj_get(delta,"reasoning");
        if(yyjson_is_str(v))append(t,yyjson_get_str(v),yyjson_get_len(v));
    }
    yyjson_doc_free(doc);
}

void vr_translation_trace_finish(vr_translation_trace *t,bool success){
    if(!t)return;
    flush(t);
    char seen[32],saved[32];
    snprintf(seen,sizeof(seen),"%zu",t->seen);snprintf(saved,sizeof(saved),"%zu",t->saved);
    const char *status=success?"succeeded":"failed";
    const char *p[]={t->id,t->lease->lease_token,status,seen,saved,t->seen>TRACE_LIMIT?"true":"false",
        success?"":"provider request failed"};
    vr_error ignored={0};
    vr_db_transaction *tx=fenced(t);
    if(tx&&query(tx,"UPDATE translation_agent_runs SET status=$3,result=jsonb_build_object('thinking',true,"
            " 'thought_characters',$4::bigint,'stored_characters',$5::bigint,'truncated',$6::boolean),"
            " error=$7,finished_at=now(),updated_at=now() WHERE id=$1::uuid AND status='running'"
            " AND lease_owner=$2 RETURNING id",7,p,true,NULL)&&
       event(t,tx,"agent_run.finished","translation_thinking.finished",status,NULL))
        (void)vr_db_transaction_commit(tx,&ignored);
    else if(tx)vr_db_transaction_rollback(tx);
    free(t);
}
