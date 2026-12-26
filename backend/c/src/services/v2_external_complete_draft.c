#include "videoroll/v2_external_complete_draft.h"
#include <yyjson.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define BODY_MAX (1024U*1024U)
#define SNAP_MAX (4U*1024U*1024U)

struct vr_v2_external_complete_owner {
    vr_db_pool *db;const atomic_bool *cancel;
    char job_id[37],system_id[32],marker[128];
    const char *ticket,*result;size_t ticket_len,result_len;
    bool private_db,sole_client,used,attempt_active,commit_acknowledged;
    char task_id[37],flow_id[37],job_event[37],flow_event[37],attempted_stage[16];
    char *retained_ticket,*retained_result,*job_before,*flow_before,*task_before,*siblings_before;
};
static vr_v2_external_complete_owner *registered=NULL;

static unsigned int fail(vr_error *e,unsigned int status,vr_error_code code,const char *message){
    vr_error_set(e,code,"%s",message);return status;
}
static bool uuid(const char *s,char out[37]){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;++i){char c=s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(c>='A'&&c<='F')c=(char)(c+'a'-'A');
        else if(!((c>='a'&&c<='f')||(c>='0'&&c<='9')))return false;
        out[i]=c;
    }out[36]='\0';return true;
}
static bool auth(vr_db_pool *db,const vr_v2_external_complete_owner *a,const char *id,const atomic_bool *cancel){
    return a&&a==registered&&db&&a->db==db&&cancel&&a->cancel==cancel&&!atomic_load(cancel)&&
        a->private_db&&a->sole_client&&memchr(a->job_id,0,sizeof(a->job_id))&&!strcmp(a->job_id,id)&&
        memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&memchr(a->marker,0,sizeof(a->marker))&&a->marker[0];
}
static bool rows(vr_db_result *r,size_t n,size_t cols){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==n&&vr_db_result_columns(r)==cols;
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,bool one,vr_error *e){
    vr_db_result *r=NULL;unsigned long changed=0;
    bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&r&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND&&
        (!one||(vr_db_result_affected_rows(r,&changed)&&changed==1UL));vr_db_result_free(r);return ok;
}
static bool predicate(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);
    const char *v=ok&&rows(r,1,1)?vr_db_result_value(r,0,0,NULL):NULL;
    ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_v2_external_complete_owner *a,vr_error *e){
    return predicate(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b234.synthetic.external_complete' AND value_json=to_jsonb($2::text))"
        " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
        " AND backend_type='client backend' AND pid<>pg_backend_pid())",
        2,(const char *const[]){a->system_id,a->marker},e);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,const vr_v2_external_complete_owner *a,
                  const char *id,const atomic_bool *cancel,vr_error *e){
    return auth(db,a,id,cancel)&&vr_db_transaction_begin(db,tx,e)&&
        command(*tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,false,e)&&
        command(*tx,"SET LOCAL lock_timeout='250ms'",0,NULL,false,e)&&identity(*tx,a,e)&&auth(db,a,id,cancel);
}
static char *copy(const char *v,size_t n){if(!v)return NULL;char *s=malloc(n+1U);if(s){memcpy(s,v,n);s[n]=0;}return s;}
static char *snapshot(vr_db_result *r,size_t col){size_t n=0;const char *v=vr_db_result_value(r,0,col,&n);return v&&n&&n<=SNAP_MAX?copy(v,n):NULL;}
static void release(vr_v2_external_complete_owner *a){
    free(a->retained_ticket);a->retained_ticket=NULL;free(a->retained_result);a->retained_result=NULL;
    free(a->job_before);a->job_before=NULL;free(a->flow_before);a->flow_before=NULL;
    free(a->task_before);a->task_before=NULL;free(a->siblings_before);a->siblings_before=NULL;
}
static bool exact(const char *a,size_t n,const char *b,size_t m){return a&&b&&n==m&&!memcmp(a,b,n);}
static bool known_stage(const char *v){
    return v&&(!strcmp(v,"download")||!strcmp(v,"subtitle")||!strcmp(v,"render")||!strcmp(v,"dubbing")||!strcmp(v,"publish")||!strcmp(v,"cleanup"));
}

/* Typed bounded serde Value subset. JSONB equality alone equates 1 and
 * 1.0, unlike serde_json::Number. Parse raw numbers to distinguish kinds
 * and lexical -0 (Rust real zero); finite real qualification is limited to
 * exact binary half-integers in fixed decimal syntax. Other numeric
 * forms are held, never falsely called equal or conflicting. */
typedef enum {NUM_U,NUM_I,NUM_F} number_kind;
typedef struct {number_kind kind;uint64_t mag;double real;} number;
static bool parse_number(yyjson_val *v,number *out){
    if(!yyjson_is_raw(v))return false;
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0;
    if(!s||!n)return false;bool neg=s[i]=='-';if(neg)++i;
    uint64_t mag=0;size_t digits=0;
    while(i<n&&s[i]>='0'&&s[i]<='9'){
        unsigned x=(unsigned)(s[i++]-'0');if(mag>(UINT64_MAX-x)/10U)return false;mag=mag*10U+x;++digits;
    }
    if(!digits)return false;
    if(i==n){
        if(neg&&mag==0){*out=(number){.kind=NUM_F,.real=-0.0};return true;}
        if(neg&&mag>UINT64_C(9223372036854775808))return false;
        *out=(number){.kind=neg?NUM_I:NUM_U,.mag=mag};return true;
    }
    if(s[i++]!='.'||i==n||mag>UINT64_C(2251799813685247)||(s[i]!='0'&&s[i]!='5'))return false;
    double frac=s[i++]=='5'?0.5:0.0;
    while(i<n&&s[i]=='0')++i;
    if(i!=n)return false;
    double x=(double)mag+frac;*out=(number){.kind=NUM_F,.real=neg?-x:x};return true;
}
static yyjson_val *last_key(yyjson_val *obj,yyjson_val *key){
    yyjson_val *k,*v,*result=NULL;size_t i,n;
    if(!yyjson_is_obj(obj)||!yyjson_is_str(key))return NULL;
    yyjson_obj_foreach(obj,i,n,k,v){
        if(yyjson_get_len(k)==yyjson_get_len(key)&&!memcmp(yyjson_get_str(k),yyjson_get_str(key),yyjson_get_len(k)))result=v;
    }return result;
}
static bool qualify(yyjson_val *v,size_t depth,size_t *budget){
    if(!v||depth>96U||!*budget)return false;--*budget;
    if(yyjson_is_raw(v)){number n;return parse_number(v,&n);}
    if(yyjson_is_str(v))return !memchr(yyjson_get_str(v),0,yyjson_get_len(v));
    if(yyjson_is_null(v)||yyjson_is_bool(v))return true;
    yyjson_val *k,*x;size_t i,n;
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>512U)return false;
        yyjson_obj_foreach(v,i,n,k,x)if(!qualify(k,depth+1U,budget)||!qualify(x,depth+1U,budget))return false;
        return true;
    }
    if(yyjson_is_arr(v)){yyjson_arr_foreach(v,i,n,x)if(!qualify(x,depth+1U,budget))return false;return true;}
    return false;
}
static bool value_equal(yyjson_val *a,yyjson_val *b){
    if(!a||!b||yyjson_get_type(a)!=yyjson_get_type(b))return false;
    if(yyjson_is_raw(a)){number x,y;if(!parse_number(a,&x)||!parse_number(b,&y)||x.kind!=y.kind)return false;
        return x.kind==NUM_F?x.real==y.real:x.mag==y.mag;}
    yyjson_val *k,*v;size_t i,n;
    if(yyjson_is_obj(a)){
        size_t na=0,nb=0;yyjson_obj_foreach(a,i,n,k,v){if(last_key(a,k)!=v)continue;++na;if(!value_equal(v,last_key(b,k)))return false;}
        yyjson_obj_foreach(b,i,n,k,v)if(last_key(b,k)==v)++nb;return na==nb;
    }
    if(yyjson_is_arr(a)){if(yyjson_arr_size(a)!=yyjson_arr_size(b))return false;
        yyjson_arr_foreach(a,i,n,v)if(!value_equal(v,yyjson_arr_get(b,i)))return false;return true;}
    return yyjson_equals(a,b);
}
static yyjson_doc *typed_doc(const char *s,size_t n){
    if(!s||!n||n>BODY_MAX||memchr(s,0,n))return NULL;
    yyjson_doc *d=yyjson_read(s,n,YYJSON_READ_NUMBER_AS_RAW);size_t budget=32768U;
    if(!d||!qualify(yyjson_doc_get_root(d),0,&budget)){yyjson_doc_free(d);return NULL;}
    return d;
}
static yyjson_mut_val *typed_copy(yyjson_mut_doc *d,yyjson_val *v){
    if(yyjson_is_raw(v)){
        number n;if(!parse_number(v,&n))return NULL;
        if(n.kind==NUM_U)return yyjson_mut_uint(d,n.mag);
        if(n.kind==NUM_F)return yyjson_mut_real(d,n.real);
        return yyjson_mut_sint(d,n.mag==UINT64_C(9223372036854775808)?INT64_MIN:-(int64_t)n.mag);
    }
    if(yyjson_is_null(v))return yyjson_mut_null(d);
    if(yyjson_is_bool(v))return yyjson_mut_bool(d,yyjson_get_bool(v));
    if(yyjson_is_str(v))return yyjson_mut_strncpy(d,yyjson_get_str(v),yyjson_get_len(v));
    yyjson_val *k,*x;size_t i,n;
    if(yyjson_is_obj(v)){
        yyjson_mut_val *o=yyjson_mut_obj(d);if(!o)return NULL;
        yyjson_obj_foreach(v,i,n,k,x){if(last_key(v,k)!=x)continue;
            yyjson_mut_val *key=typed_copy(d,k),*item=typed_copy(d,x);if(!key||!item||!yyjson_mut_obj_add(o,key,item))return NULL;
        }return o;
    }
    if(yyjson_is_arr(v)){yyjson_mut_val *a=yyjson_mut_arr(d);if(!a)return NULL;
        yyjson_arr_foreach(v,i,n,x){yyjson_mut_val *item=typed_copy(d,x);if(!item||!yyjson_mut_arr_append(a,item))return NULL;}return a;}
    return NULL;
}
static char *canonical(yyjson_doc *d,size_t *n){
    yyjson_mut_doc *m=yyjson_mut_doc_new(NULL);if(!m)return NULL;
    yyjson_mut_val *root=typed_copy(m,yyjson_doc_get_root(d));char *s=NULL;
    if(root){yyjson_mut_doc_set_root(m,root);s=yyjson_mut_write(m,0,n);}
    yyjson_mut_doc_free(m);if(s&&*n>BODY_MAX){free(s);return NULL;}return s;
}
#define JOB_PRE "(to_jsonb(j)-'status'-'result_json'-'last_error'-'lease_token'-'lease_until'-'finished_at'-'updated_at')"
#define FLOW_PRE "(to_jsonb(w)-'state'-'updated_at')"
#define SIBLINGS "SELECT COALESCE(jsonb_agg(data ORDER BY id),'[]'::jsonb)::text FROM" \
    " (SELECT o.id,to_jsonb(o) AS data FROM operation_inbox o WHERE o.workflow_id=$2::uuid AND o.id<>$1::uuid ORDER BY o.id LIMIT 501) AS others"

unsigned int vr_v2_external_complete_draft(vr_db_pool *db,vr_v2_external_complete_owner *a,
    const char *job_id,const char *ticket,size_t ticket_len,const char *result,size_t result_len,
    const atomic_bool *cancel,vr_v2_external_complete_outcome *outcome,char **response,size_t *response_len,vr_error *e){
    char id[37],flow[37],task[37],stage[16],job_event[37],flow_event[37];
    const char *v;size_t n=0,encoded_len=0;
    yyjson_doc *incoming=NULL,*stored=NULL,*config=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    unsigned int status=500U;bool replay=false;
    if(!e)return 500U;
    if(!outcome||*outcome!=VR_V2_EXT_COMPLETE_HELD||!response||*response||!response_len||*response_len)
        return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"external complete output is not empty");
    if(!uuid(job_id,id))return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"invalid job UUID");
    if(!auth(db,a,id,cancel)||a->used||a->attempt_active||a->retained_ticket||a->retained_result||
        a->job_before||a->flow_before||a->task_before||a->siblings_before||
        !exact(ticket,ticket_len,a->ticket,a->ticket_len)||!exact(result,result_len,a->result,a->result_len))
        return fail(e,501U,VR_ERROR_UNAVAILABLE,"external complete authority held");
    a->used=true;*outcome=VR_V2_EXT_COMPLETE_PREWRITE;
    if(ticket_len>=13U&&!memcmp(ticket,"native-batch:",13U))
        return fail(e,409U,VR_ERROR_CONFLICT,"native batch settles only from original target receipts");
    if(!ticket_len||ticket_len>1024U)return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"external ticket required");
    if(memchr(ticket,0,ticket_len))goto held;
    /* DTO already decoded by trusted owner; typed unsupported holds only at
     * the point where the original callback needs result comparison/write. */
    if(!begin(db,&tx,a,id,cancel,e))goto held;
    if(!vr_db_transaction_query(tx,"SELECT workflow_id::text,task_id::text,stage,generation::text,operation_key FROM vr2_jobs WHERE id=$1::uuid",
        1,(const char *const[]){id},&r,e))goto done;
    if(rows(r,0,5)){status=fail(e,404U,VR_ERROR_NOT_FOUND,"job not found");goto done;}
    if(!rows(r,1,5)||!uuid(vr_db_result_value(r,0,0,NULL),flow)||!uuid(vr_db_result_value(r,0,1,NULL),task)||
        !(v=vr_db_result_value(r,0,2,NULL))||!vr_db_result_value(r,0,3,NULL)||!vr_db_result_value(r,0,4,NULL))goto done;
    if(!known_stage(v)){status=fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"bad stage");goto done;}
    memcpy(stage,v,strlen(v)+1U);vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){task},&r,e)||
        !rows(r,1,1)||!(v=vr_db_result_value(r,0,0,NULL)))goto done;
    bool canceled=!strcmp(v,"CANCELED");vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT state FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){flow},&r,e)||
        !rows(r,1,1)||!(v=vr_db_result_value(r,0,0,NULL)))goto done;
    bool running=!strcmp(v,"running");vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT state,external_ticket,CASE WHEN octet_length(result::text)<=1048576 THEN result::text END,result IS NULL FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){id},&r,e)||!rows(r,1,4))goto done;
    v=vr_db_result_value(r,0,1,&n);
    if(!exact(v,n,ticket,ticket_len)){status=fail(e,409U,VR_ERROR_CONFLICT,"external ticket mismatch");goto done;}
    v=vr_db_result_value(r,0,0,NULL);if(!v)goto done;
    if(!strcmp(v,"succeeded")){
        /* SQL NULL is None, JSON null is Some(Value::Null). Replay comes
         * before task canceled/flow state checks, for every valid stage. */
        const char *null_flag=vr_db_result_value(r,0,3,NULL);
        if(!null_flag)goto done;
        if(!strcmp(null_flag,"t")){status=fail(e,409U,VR_ERROR_CONFLICT,"different result was previously committed");goto done;}
        if(strcmp(null_flag,"f"))goto done;
        v=vr_db_result_value(r,0,2,&n);
        if(!(stored=typed_doc(v,n))||!(incoming=typed_doc(result,result_len)))goto held;
        if(!value_equal(yyjson_doc_get_root(stored),yyjson_doc_get_root(incoming))){
            status=fail(e,409U,VR_ERROR_CONFLICT,"different result was previously committed");goto done;
        }
        replay=true;vr_db_result_free(r);r=NULL;
        if(!identity(tx,a,e)||!auth(db,a,id,cancel))goto held;
        *outcome=VR_V2_EXT_COMPLETE_REPLAY_ACK_UNKNOWN;
        if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto held;}tx=NULL;
        a->commit_acknowledged=true;*outcome=VR_V2_EXT_COMPLETE_ACK_RETAINED;
        goto acknowledged;
    }
    if(strcmp(v,"awaiting")||!running||canceled){status=fail(e,409U,VR_ERROR_CONFLICT,"workflow not awaiting this external operation");goto done;}
    vr_db_result_free(r);r=NULL;
    /* Only the two terminal branches of Rust settle_locked. SQL NULL
     * source_recovery means absent; JSON null is Some(Value::Null),
     * enters Rust recovery parsing, and must NOT be treated as absence. */
    bool manual_download=!strcmp(stage,"download");
    if(!manual_download&&strcmp(stage,"cleanup"))goto held;
    if(manual_download&&!predicate(tx,
        "SELECT configuration->'source_recovery' IS NULL"
        " AND COALESCE(configuration->'manual_download_only'='true'::jsonb,false)"
        " FROM vr2_workflows WHERE id=$1::uuid",1,(const char *const[]){flow},e))goto held;
    if(!(incoming=typed_doc(result,result_len))||!auth(db,a,id,cancel)||!identity(tx,a,e))goto held;
    a->retained_result=canonical(incoming,&encoded_len);a->retained_ticket=copy(ticket,ticket_len);
    if(!a->retained_ticket||!a->retained_result||!encoded_len)goto held;
    /* Cleanup reads configuration before selecting the absent next stage;
     * manual-only Download exits earlier without generic config decoding.
     * Preserve all physical config fields in either case; no media/storage I/O. */
    if(!vr_db_transaction_query(tx,"SELECT CASE WHEN octet_length(w.request_json::text)<=1048576 THEN w.request_json::text END,"
        " CASE WHEN octet_length(" JOB_PRE "::text)<=4194304 THEN " JOB_PRE "::text END,"
        " CASE WHEN octet_length(" FLOW_PRE "::text)<=4194304 THEN " FLOW_PRE "::text END,"
        " CASE WHEN octet_length(to_jsonb(t)::text)<=4194304 THEN to_jsonb(t)::text END,"
        " gen_random_uuid()::text,gen_random_uuid()::text FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id"
        " JOIN tasks t ON t.id=j.task_id WHERE j.id=$1::uuid AND w.id=$2::uuid AND t.id=$3::uuid"
        " AND j.runtime_engine='rust-v2' AND w.engine='rust-v2' AND w.task_id=t.id AND j.stage=$4::text",
        4,(const char *const[]){id,flow,task,stage},&r,e)||!rows(r,1,6))goto held;
    if(!manual_download){
        v=vr_db_result_value(r,0,0,&n);config=typed_doc(v,n);
        if(!config)goto held;
    }
    if(!uuid(vr_db_result_value(r,0,4,NULL),job_event)||!uuid(vr_db_result_value(r,0,5,NULL),flow_event))goto held;
    a->job_before=snapshot(r,1);a->flow_before=snapshot(r,2);a->task_before=snapshot(r,3);
    if(!a->job_before||!a->flow_before||!a->task_before)goto held;
    vr_db_result_free(r);r=NULL;
    if(!predicate(tx,"SELECT count(*)<=500 AND COALESCE(sum(octet_length(to_jsonb(o)::text)),0)<=4194304"
        " FROM operation_inbox o WHERE o.workflow_id=$2::uuid AND o.id<>$1::uuid",2,(const char *const[]){id,flow},e)||
        !vr_db_transaction_query(tx,SIBLINGS,2,(const char *const[]){id,flow},&r,e)||!rows(r,1,1)||
        !(a->siblings_before=snapshot(r,0)))goto held;
    vr_db_result_free(r);r=NULL;
    if(!identity(tx,a,e)||!auth(db,a,id,cancel))goto held;
    memcpy(a->task_id,task,37U);memcpy(a->flow_id,flow,37U);memcpy(a->job_event,job_event,37U);memcpy(a->flow_event,flow_event,37U);
    memcpy(a->attempted_stage,stage,strlen(stage)+1U);
    a->attempt_active=true;*outcome=VR_V2_EXT_COMPLETE_WRITE_ROLLBACK_UNCONFIRMED;
    if(!command(tx,"UPDATE vr2_jobs SET state='succeeded',result=$2::jsonb,last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now() WHERE id=$1::uuid",
        2,(const char *const[]){id,a->retained_result},true,e)||!identity(tx,a,e)||!auth(db,a,id,cancel)||
        !command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES($3::uuid,$2::uuid,$1::uuid,'job.succeeded',jsonb_build_object('stage',$5::text,'result',$4::jsonb))",
        5,(const char *const[]){id,flow,job_event,a->retained_result,stage},true,e)||!identity(tx,a,e)||!auth(db,a,id,cancel)||
        !command(tx,"UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1::uuid",1,(const char *const[]){flow},true,e)||
        !identity(tx,a,e)||!auth(db,a,id,cancel)||
        !command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES($3::uuid,$2::uuid,$1::uuid,'workflow.succeeded','{}'::jsonb)",
        3,(const char *const[]){id,flow,flow_event},true,e))goto held;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox j WHERE j.id=$1::uuid AND j.workflow_id=$2::uuid AND j.task_id=$3::uuid"
        " AND j.status='succeeded' AND j.last_error IS NULL AND j.lease_token IS NULL AND j.lease_until IS NULL"
        " AND j.finished_at=now() AND j.updated_at=now() AND " JOB_PRE "=$4::jsonb)"
        " AND EXISTS(SELECT 1 FROM pipeline_runs w WHERE w.id=$2::uuid AND w.task_id=$3::uuid"
        " AND w.state='succeeded' AND w.updated_at=now() AND " FLOW_PRE "=$5::jsonb)"
        " AND EXISTS(SELECT 1 FROM tasks t WHERE t.id=$3::uuid AND to_jsonb(t)=$6::jsonb)"
        " AND EXISTS(SELECT 1 FROM workflow_events WHERE id=$7::uuid AND workflow_id=$2::uuid AND job_id=$1::uuid AND kind='job.succeeded'"
        " AND details=jsonb_build_object('stage',$11::text,'result',$9::jsonb))"
        " AND EXISTS(SELECT 1 FROM workflow_events WHERE id=$8::uuid AND workflow_id=$2::uuid AND job_id=$1::uuid AND kind='workflow.succeeded' AND details='{}'::jsonb)"
        " AND (" SIBLINGS ")::jsonb=$10::jsonb",
        11,(const char *const[]){id,flow,task,a->job_before,a->flow_before,a->task_before,job_event,flow_event,a->retained_result,a->siblings_before,stage},e))goto held;
    /* JSONB semantic comparison above is only structural ledger proof.
     * Prove both stored result and event result retain exact typed Value. */
    if(!vr_db_transaction_query(tx,"SELECT j.result::text,e.details->'result' FROM vr2_jobs j JOIN workflow_events e"
        " ON e.id=$2::uuid WHERE j.id=$1::uuid",2,(const char *const[]){id,job_event},&r,e)||!rows(r,1,2))goto held;
    for(size_t col=0;col<2U;++col){
        v=vr_db_result_value(r,0,col,&n);yyjson_doc_free(stored);stored=typed_doc(v,n);
        if(!stored||!value_equal(yyjson_doc_get_root(stored),yyjson_doc_get_root(incoming)))goto held;
    }
    vr_db_result_free(r);r=NULL;
    if(!identity(tx,a,e)||!auth(db,a,id,cancel))goto held;
    *outcome=VR_V2_EXT_COMPLETE_COMMIT_UNKNOWN;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto held;}tx=NULL;
    a->commit_acknowledged=true;*outcome=VR_V2_EXT_COMPLETE_ACK_RETAINED;
acknowledged:
    if(!auth(db,a,id,cancel))goto held;
    {
        const char body[]="{\"status\":\"committed\"}";
        char *prepared=copy(body,sizeof(body)-1U);if(!prepared)goto held;
        *response=prepared;*response_len=sizeof(body)-1U;
    }
    *outcome=replay?VR_V2_EXT_COMPLETE_REPLAY:VR_V2_EXT_COMPLETE_COMMITTED;
    a->attempt_active=false;status=200U;vr_error_clear(e);goto done;
held:
    status=fail(e,503U,VR_ERROR_UNAVAILABLE,"external completion held; inspect retained outcome");
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(incoming);yyjson_doc_free(stored);yyjson_doc_free(config);
    if(!a->attempt_active)release(a);
    return status;
}
