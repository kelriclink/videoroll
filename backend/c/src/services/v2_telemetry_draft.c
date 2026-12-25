#define _POSIX_C_SOURCE 200809L
#include "videoroll/v2_telemetry_draft.h"
#include <stdlib.h>
static bool authority_available(void){return false;}
#if defined(VR_WITH_V2_TELEMETRY_DRAFT) && VR_WITH_V2_TELEMETRY_DRAFT == 1
#include "videoroll/v2_workflow_read.h"
#include "videoroll/v2_workflow_jobs_read.h"
#include "videoroll/workflow_event_read.h"
#include "yyjson.h"
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#define FRAME_MAX (4U*1024U*1024U)
#define MAX_STAGES 256U
#define MAX_RUNS 64U
typedef struct {
    const unsigned char *marker;
    vr_db_pool *db;const vr_config *cfg;
    const vr_v2_telemetry_request *request;
    pid_t pid;pthread_t thread;
    dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],db_marker[128];
    bool private_db,sole_client,private_namespaces,tainted;
} telemetry_owner;
struct vr_v2_telemetry_request {
    const unsigned char *marker;
    telemetry_owner *owner;
    const char *method,*target;size_t method_len,target_len;
    /* Future listener has already proven exact raw H1 path + outer API
     * browser cookie/internal token auth; no header can mint this. */
    bool complete_raw,protected_authenticated,bodyless;
    const atomic_bool *cancel,*stopping;
    int64_t deadline_ms;
    atomic_bool consumed;
};
static unsigned char owner_marker,request_marker;
static telemetry_owner *registered=NULL; /* no constructor or registration */
static bool bound(const telemetry_owner *o,vr_db_pool *db,const vr_config *cfg,const vr_v2_telemetry_request *r){
    struct stat m,n;
    return o&&o==registered&&o->marker==&owner_marker&&!o->tainted&&r&&r->marker==&request_marker&&
        o->request==r&&r->owner==o&&db&&cfg&&o->db==db&&o->cfg==cfg&&o->pid==getpid()&&
        pthread_equal(o->thread,pthread_self())&&o->private_db&&o->sole_client&&o->private_namespaces&&
        o->system_id[0]&&memchr(o->system_id,0,sizeof(o->system_id))&&o->db_marker[0]&&memchr(o->db_marker,0,sizeof(o->db_marker))&&
        !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&m.st_dev==o->mnt_dev&&m.st_ino==o->mnt_ino&&
        n.st_dev==o->net_dev&&n.st_ino==o->net_ino;
}
static bool alive(const telemetry_owner *o,vr_db_pool *db,const vr_config *cfg,const vr_v2_telemetry_request *r){
    struct timespec t;
    if(!bound(o,db,cfg,r)||!r->cancel||!r->stopping||atomic_load(r->cancel)||atomic_load(r->stopping)||
       clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return false;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000<r->deadline_ms;
}
static bool uuid(const char *s,size_t n){
    if(!s||n!=36U)return false;
    for(size_t i=0;i<n;i++){
        char c=s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }
    return true;
}
static bool rows(vr_db_result *r,size_t cols,size_t count){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_columns(r)==cols&&vr_db_result_rows(r)==count;
}
static bool cell(vr_db_result *r,size_t row,size_t col,const char *s){
    size_t n=0;const char *v=vr_db_result_value(r,row,col,&n);
    return v&&n==strlen(s)&&!memcmp(v,s,n);
}
static bool cmd(vr_db_transaction *tx,const char *s,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,s,0,NULL,&r,e);vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const telemetry_owner *o,vr_error *e){
    const char *const p[]={o->system_id,o->db_marker};vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,
        "SELECT (current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b212.synthetic.telemetry' AND value_json=to_jsonb($2::text))"
        " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
        " AND backend_type='client backend' AND pid<>pg_backend_pid()))::text",2,p,&r,e)&&rows(r,1,1)&&cell(r,0,0,"true");
    vr_db_result_free(r);return ok;
}
/* Each original read is its own snapshot; all directly issued queries
 * are read-only and checked against the same private DB owner in their tx. */
static bool read_owned(telemetry_owner *o,vr_db_pool *db,const vr_config *cfg,const vr_v2_telemetry_request *req,
    const char *sql,int n,const char *const *p,vr_db_result **result,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!alive(o,db,cfg,req)||!vr_db_transaction_begin(db,&tx,e)||
       !cmd(tx,"SET TRANSACTION READ ONLY",e)||!cmd(tx,"SET LOCAL statement_timeout='3000ms'",e)||
       !identity(tx,o,e)||!alive(o,db,cfg,req))goto done;
    if(sql&&!vr_db_transaction_query(tx,sql,n,p,&r,e))goto done;
    if(!alive(o,db,cfg,req)||!identity(tx,o,e))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok){o->tainted=true;goto done;}
    ok=alive(o,db,cfg,req);
    if(ok&&result){*result=r;r=NULL;}
done:
    vr_db_result_free(r);
    if(tx){vr_db_transaction_rollback(tx);o->tainted=true;} /* void rollback, retain */
    return ok;
}
/* Exact aggregate semantics from telemetry::snapshot. No task-status
 * estimates, current-stage/generation filter, or implicit age clamping. */
static const char totals_sql[]=
    "SELECT COUNT(*) FILTER(WHERE state='pending')::bigint AS pending,"
    " COUNT(*) FILTER(WHERE state='pending' AND available_at<=now())::bigint AS runnable,"
    " COUNT(*) FILTER(WHERE state='running' AND lease_until>now())::bigint AS active,"
    " COUNT(*) FILTER(WHERE state='running' AND lease_until<=now())::bigint AS expired_leases,"
    " COUNT(*) FILTER(WHERE state='awaiting')::bigint AS awaiting_external,"
    " COUNT(*) FILTER(WHERE state='unknown')::bigint AS unknown_outcome,"
    " COUNT(*) FILTER(WHERE state='failed')::bigint AS failed,"
    " COUNT(*) FILTER(WHERE state='succeeded')::bigint AS succeeded,"
    " MAX(EXTRACT(EPOCH FROM (now()-created_at))) FILTER(WHERE state='pending')::float8 AS oldest_pending_seconds,"
    " MAX(EXTRACT(EPOCH FROM (now()-started_at))) FILTER(WHERE state='running')::float8 AS oldest_active_seconds FROM vr2_jobs";
static const char stages_sql[]=
    "SELECT CASE WHEN octet_length(stage)<=65536 THEN stage END,"
    " COUNT(*) FILTER(WHERE state='pending')::bigint AS pending,"
    " COUNT(*) FILTER(WHERE state='running')::bigint AS running,"
    " COUNT(*) FILTER(WHERE state='awaiting')::bigint AS awaiting,"
    " COUNT(*) FILTER(WHERE state='succeeded')::bigint AS succeeded,"
    " COUNT(*) FILTER(WHERE state='failed')::bigint AS failed,"
    " COUNT(*) FILTER(WHERE state='unknown')::bigint AS unknown,"
    " MAX(EXTRACT(EPOCH FROM (now()-created_at))) FILTER(WHERE state='pending')::float8 AS oldest_pending_seconds,"
    " MAX(EXTRACT(EPOCH FROM (now()-started_at))) FILTER(WHERE state='running')::float8 AS longest_running_seconds"
    " FROM vr2_jobs GROUP BY stage ORDER BY stage LIMIT 257";
static bool add_count(yyjson_mut_doc *d,yyjson_mut_val *v,const char *key,vr_db_result *r,size_t row,size_t col){
    size_t n=0;const char *s=vr_db_result_value(r,row,col,&n);int64_t count=0;
    if(!s||!n||n>19U||(n>1U&&s[0]=='0'))return false;
    for(size_t i=0;i<n;i++){
        if(s[i]<'0'||s[i]>'9'||count>(INT64_MAX-(s[i]-'0'))/10)return false;
        count=count*10+(s[i]-'0');
    }
    return yyjson_mut_obj_add_int(d,v,key,count);
}
static bool add_age(yyjson_mut_doc *d,yyjson_mut_val *v,const char *key,vr_db_result *r,size_t row,size_t col){
    if(vr_db_result_is_null(r,row,col)||cell(r,row,col,"NaN")||cell(r,row,col,"Infinity")||cell(r,row,col,"-Infinity"))
        return yyjson_mut_obj_add_null(d,v,key); /* serde_json nonfinite f64 */
    size_t n=0;const char *s=vr_db_result_value(r,row,col,&n);
    if(!s||!n||n>64U)return false;
    yyjson_doc *parsed=yyjson_read(s,n,0);yyjson_val *node=parsed?yyjson_doc_get_root(parsed):NULL;
    bool ok=yyjson_is_num(node);double age=ok?yyjson_get_num(node):0.0;
    if(ok&&age==0.0&&s[0]=='-')age=-0.0;
    ok=ok&&isfinite(age)&&yyjson_mut_obj_add_real(d,v,key,age);
    yyjson_doc_free(parsed);return ok;
}
static unsigned encode(yyjson_mut_doc *d,yyjson_mut_val *root,char **out,size_t *len){
    yyjson_mut_doc_set_root(d,root);
    size_t n=0;char *raw=yyjson_mut_write(d,0,&n);
    if(!raw)return 500U;
    if(n>FRAME_MAX){free(raw);return 503U;}
    *out=raw;*len=n;return 200U;
}
static unsigned queue(telemetry_owner *o,vr_db_pool *db,const vr_config *cfg,const vr_v2_telemetry_request *req,
    char **out,size_t *len,vr_error *e){
    static const char *const totals[]={"pending","runnable","active","expired_leases","awaiting_external","unknown_outcome","failed","succeeded"};
    static const char *const stages[]={"pending","running","awaiting","succeeded","failed","unknown"};
    vr_db_result *r=NULL;yyjson_mut_doc *d=NULL;unsigned status=500U;
    if(!read_owned(o,db,cfg,req,totals_sql,0,NULL,&r,e)||!rows(r,10,1))goto done;
    d=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL;
    yyjson_mut_val *arr=d?yyjson_mut_arr(d):NULL;
    if(!root||!arr)goto done;
    for(size_t i=0;i<8U;i++)if(!add_count(d,root,totals[i],r,0,i))goto done;
    if(!add_age(d,root,"oldest_pending_seconds",r,0,8)||!add_age(d,root,"oldest_active_seconds",r,0,9))goto done;
    vr_db_result_free(r);r=NULL;
    if(!read_owned(o,db,cfg,req,stages_sql,0,NULL,&r,e)||!r||vr_db_result_type(r)!=VR_DB_RESULT_ROWS||vr_db_result_columns(r)!=9U)goto done;
    if(vr_db_result_rows(r)>MAX_STAGES){status=503U;goto done;}
    size_t bytes=0;
    for(size_t i=0;i<vr_db_result_rows(r);i++){
        size_t n=0;const char *stage=vr_db_result_value(r,i,0,&n);
        if(!stage||n>65536U||n>FRAME_MAX-bytes){status=503U;goto done;}bytes+=n;
        yyjson_mut_val *v=yyjson_mut_obj(d);
        if(!v||!yyjson_mut_obj_add_strncpy(d,v,"stage",stage,n))goto done;
        for(size_t j=0;j<6U;j++)if(!add_count(d,v,stages[j],r,i,j+1))goto done;
        if(!add_age(d,v,"oldest_pending_seconds",r,i,7)||!add_age(d,v,"longest_running_seconds",r,i,8)||!yyjson_mut_arr_append(arr,v))goto done;
    }
    if(!yyjson_mut_obj_add_val(d,root,"per_stage",arr))goto done;
    status=encode(d,root,out,len);
done:vr_db_result_free(r);yyjson_mut_doc_free(d);return status;
}
/* Database::task() decodes TaskInfo even though timeline discards it.
 * Qualify required columns and Chrono range without exporting metadata. */
static const char task_sql[]=
    "SELECT CASE WHEN id IS NULL OR source_type IS NULL OR status IS NULL OR priority IS NULL"
    " OR created_at IS NULL OR updated_at IS NULL OR NOT isfinite(created_at) OR NOT isfinite(updated_at)"
    " OR extract(year FROM created_at AT TIME ZONE 'UTC')>262142 OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid'"
    " WHEN extract(year FROM created_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999"
    " OR extract(year FROM updated_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 'held' ELSE 'valid' END"
    " FROM tasks WHERE id=$1::uuid";
static bool budget(size_t *used,size_t n){
    if(n>FRAME_MAX-*used)return false;*used+=n;return true;
}
static unsigned timeline(telemetry_owner *o,vr_db_pool *db,const vr_config *cfg,const vr_v2_telemetry_request *req,
    const char *id,char **out,size_t *len,vr_error *e){
    vr_db_result *r=NULL;yyjson_doc *flows=NULL,*jobs=NULL,*events=NULL;yyjson_mut_doc *d=NULL;
    char *raw=NULL;size_t n=0,used=0;unsigned status=500U,rc;
    const char *const p[]={id};
    if(!read_owned(o,db,cfg,req,task_sql,1,p,&r,e))goto done;
    if(rows(r,1,0)){status=404U;goto done;}
    if(!rows(r,1,1))goto done;
    if(cell(r,0,0,"held")){status=503U;goto done;}
    if(!cell(r,0,0,"valid"))goto done;
    vr_db_result_free(r);r=NULL;
    /* Existing canonical read cores preserve each Rust query/order/typed
     * projection. Their private pool identity is fenced before/after each
     * call. Actual same-connection lifetime remains an activation hold. */
    if(!read_owned(o,db,cfg,req,NULL,0,NULL,NULL,e))goto done;
    rc=vr_v2_workflow_read(db,id,false,&raw,&n,e);
    if(!read_owned(o,db,cfg,req,NULL,0,NULL,NULL,e))goto done;
    if(rc!=200U){status=rc;goto done;}
    if(!budget(&used,n)){status=503U;goto done;}
    flows=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);free(raw);raw=NULL;n=0;
    yyjson_val *list=flows?yyjson_doc_get_root(flows):NULL;
    if(!yyjson_is_arr(list))goto done;
    if(yyjson_arr_size(list)>MAX_RUNS){status=503U;goto done;}
    d=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL,*runs=d?yyjson_mut_arr(d):NULL;
    if(!root||!runs||!yyjson_mut_obj_add_strcpy(d,root,"task_id",id))goto done;
    yyjson_val *flow;size_t i,count;
    yyjson_arr_foreach(list,i,count,flow){
        yyjson_val *key=yyjson_obj_get(flow,"id"),*task=yyjson_obj_get(flow,"task_id");
        if(!yyjson_is_obj(flow)||!yyjson_is_str(key)||!uuid(yyjson_get_str(key),yyjson_get_len(key))||
           !yyjson_is_str(task)||yyjson_get_len(task)!=36U||memcmp(yyjson_get_str(task),id,36U))goto done;
        char fid[37];memcpy(fid,yyjson_get_str(key),36U);fid[36]=0;
        if(!read_owned(o,db,cfg,req,NULL,0,NULL,NULL,e))goto done;
        rc=vr_v2_workflow_jobs_read(db,fid,&raw,&n,e);
        if(!read_owned(o,db,cfg,req,NULL,0,NULL,NULL,e))goto done;
        if(rc!=200U){status=rc;goto done;}
        if(!budget(&used,n)){status=503U;goto done;}
        jobs=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);free(raw);raw=NULL;n=0;
        if(!jobs||!yyjson_is_arr(yyjson_doc_get_root(jobs)))goto done;
        if(!read_owned(o,db,cfg,req,NULL,0,NULL,NULL,e))goto done;
        rc=vr_workflow_events_read(db,fid,&raw,&n,e);
        if(!read_owned(o,db,cfg,req,NULL,0,NULL,NULL,e))goto done;
        if(rc!=200U){status=rc;goto done;}
        if(!budget(&used,n)){status=503U;goto done;}
        events=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);free(raw);raw=NULL;n=0;
        if(!events||!yyjson_is_arr(yyjson_doc_get_root(events)))goto done;
        yyjson_mut_val *run=yyjson_mut_obj(d),*wf=yyjson_val_mut_copy(d,flow),
            *j=yyjson_val_mut_copy(d,yyjson_doc_get_root(jobs)),*ev=yyjson_val_mut_copy(d,yyjson_doc_get_root(events));
        if(!run||!wf||!j||!ev||!yyjson_mut_obj_add_val(d,run,"workflow",wf)||
           !yyjson_mut_obj_add_val(d,run,"jobs",j)||!yyjson_mut_obj_add_val(d,run,"events",ev)||!yyjson_mut_arr_append(runs,run))goto done;
        yyjson_doc_free(jobs);jobs=NULL;yyjson_doc_free(events);events=NULL;
    }
    if(!yyjson_mut_obj_add_val(d,root,"runs",runs))goto done;
    status=encode(d,root,out,len);
done:
    free(raw);vr_db_result_free(r);yyjson_doc_free(flows);yyjson_doc_free(jobs);yyjson_doc_free(events);yyjson_mut_doc_free(d);
    return status;
}
#endif
void vr_v2_telemetry_read_draft(vr_db_pool *db,const vr_config *cfg,
    vr_v2_telemetry_request *req,vr_v2_telemetry_result *out,vr_error *e){
    if(!out||out->status||out->response||out->length||out->ownership_uncertain)return;
    out->status=501U;
    if(!authority_available())return; /* independent of all compile flags */
#if defined(VR_WITH_V2_TELEMETRY_DRAFT) && VR_WITH_V2_TELEMETRY_DRAFT == 1
    if(!req)return;telemetry_owner *o=req->owner;
    if(!alive(o,db,cfg,req)||!req->complete_raw||!req->protected_authenticated||!req->bodyless||
       !req->method||req->method_len!=3U||memcmp(req->method,"GET",3U)||!req->target)return;
    static const char q[]="/api/v2/queue",prefix[]="/api/v2/tasks/",suffix[]="/timeline";
    bool is_queue=req->target_len==sizeof(q)-1U&&!memcmp(req->target,q,sizeof(q)-1U);
    char id[37]={0};
    if(!is_queue){
        if(req->target_len!=sizeof(prefix)-1U+36U+sizeof(suffix)-1U||
           memcmp(req->target,prefix,sizeof(prefix)-1U)||
           memcmp(req->target+sizeof(prefix)-1U+36U,suffix,sizeof(suffix)-1U)||
           !uuid(req->target+sizeof(prefix)-1U,36U))return;
        memcpy(id,req->target+sizeof(prefix)-1U,36U);
    }
    bool unused=false;if(!atomic_compare_exchange_strong(&req->consumed,&unused,true))return;
    char *body=NULL;size_t len=0;
    unsigned status=is_queue?queue(o,db,cfg,req,&body,&len,e):timeline(o,db,cfg,req,id,&body,&len,e);
    if(!alive(o,db,cfg,req)){free(body);out->ownership_uncertain=o->tainted;return;}
    if(status!=200U||!body||!len){free(body);out->status=status==200U?500U:status;out->ownership_uncertain=o->tainted;return;}
    out->status=200U;out->response=body;out->length=len;
#else
    (void)db;(void)cfg;(void)req;(void)e;
#endif
}
