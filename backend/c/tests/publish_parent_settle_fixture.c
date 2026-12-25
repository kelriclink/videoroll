/* Test-only transaction helper mirroring Rust settle_auto_parent. No caller in
 * production, no publication/batch admission or network operations. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/db.h"
#include "videoroll/agent_verification.h"
#include "videoroll/publish_batch_aggregate_fixture.h"
#include "yyjson.h"
#include <ifaddrs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
extern char **environ;

static bool uuid_text(const char *v,size_t n,char out[37]){
    unsigned char bytes[16];
    if(!vr_agent_uuid_parse(v,n,bytes))return false;
    static const char hex[]="0123456789abcdef";size_t at=0;
    for(size_t i=0;i<16U;i++){
        if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';
        out[at++]=hex[bytes[i]>>4U];out[at++]=hex[bytes[i]&15U];
    }
    out[at]=0;return true;
}
static bool text_col(vr_db_result *r,const char *wanted){
    size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);
    return v&&n==strlen(wanted)&&!memcmp(v,wanted,n);
}
static bool exec(vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,args,&r,e);
    vr_db_result_free(r);return ok;
}
/* Caller holds task/batch locks and owns commit/rollback. No partial commit. */
static bool settle(vr_db_transaction *tx,const char *task,const char *batch,yyjson_val *request,
                   const char *target,vr_error *e){
    yyjson_val *parent=yyjson_obj_get(request,"auto_parent");
    if(!parent||yyjson_is_null(parent))return true;
    char flow[37],job[37],generation[16],ticket[64];
    yyjson_val *a=yyjson_obj_get(parent,"workflow_id"),*b=yyjson_obj_get(parent,"job_id");
    if(!yyjson_is_str(a)||!yyjson_is_str(b)||
       !uuid_text(yyjson_get_str(a),yyjson_get_len(a),flow)||
       !uuid_text(yyjson_get_str(b),yyjson_get_len(b),job)){
        vr_error_set(e,VR_ERROR_CONFLICT,"invalid automatic batch parent identity");return false;
    }
    yyjson_val *g=yyjson_obj_get(parent,"generation");int64_t gen;
    if(yyjson_is_sint(g))gen=yyjson_get_sint(g);
    else if(yyjson_is_uint(g)&&yyjson_get_uint(g)<=(uint64_t)INT64_MAX)gen=(int64_t)yyjson_get_uint(g);
    else gen=INT64_MAX;
    if(gen<INT32_MIN||gen>INT32_MAX){
        vr_error_set(e,VR_ERROR_CONFLICT,"invalid automatic batch generation");return false;
    }
    (void)snprintf(generation,sizeof(generation),"%lld",(long long)gen);
    (void)snprintf(ticket,sizeof(ticket),"native-batch:%s",batch);
    vr_db_result *r=NULL;
    const char *p[]={flow,task,generation};
    if(!vr_db_transaction_query(tx,"SELECT state FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer FOR UPDATE",3,p,&r,e))return false;
    bool parent_ok=vr_db_result_rows(r)==1&&(text_col(r,"running")||text_col(r,"unknown"));
    vr_db_result_free(r);r=NULL;
    const char *q[]={job,flow,task,generation,ticket};
    if(!vr_db_transaction_query(tx,"SELECT state FROM vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid AND generation=$4::integer AND stage='publish' AND external_ticket=$5 FOR UPDATE",5,q,&r,e))return false;
    bool awaiting=vr_db_result_rows(r)==1&&text_col(r,"awaiting");
    bool unknown=vr_db_result_rows(r)==1&&text_col(r,"unknown");
    vr_db_result_free(r);
    if(!strcmp(target,"active")||!parent_ok||(!awaiting&&!unknown))return true;
    bool success=!strcmp(target,"succeeded");
    if(!success&&unknown)return true;
    const char *next=success?"succeeded":"unknown";
    const char *error=success?NULL:"native batch contains failed or unverified target receipts";
    const char *confirmed=success?"true":"false";
    const char *update[]={job,next,batch,confirmed,target,error};
    if(!exec(tx,"UPDATE vr2_jobs SET state=$2,result=jsonb_build_object('batch_id',$3::uuid,'confirmed',$4::boolean,'batch_state',$5::text),last_error=$6,finished_at=now(),updated_at=now() WHERE id=$1::uuid",6,update,e))return false;
    const char *wf[]={flow,next,error};
    if(!exec(tx,"UPDATE vr2_workflows SET state=$2,last_error=$3,updated_at=now() WHERE id=$1::uuid",3,wf,e))return false;
    const char *event[]={flow,job,success?"workflow.succeeded":"job.unknown",batch,confirmed,target};
    return exec(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$3,jsonb_build_object('batch_id',$4::uuid,'confirmed',$5::boolean,'batch_state',$6::text))",6,event,e);
}
/* Test-only native_events=false reducer. Bounds outside the synthetic
 * domain are held, never treated as a successful aggregate. */
#define B66_TARGETS 64U
#define B66_BATCHES 64U
#define B66_KEY 512U
static bool conflict(vr_error *e,const char *message){
    vr_error_set(e,VR_ERROR_CONFLICT,"%s",message);return false;
}
static bool hold(vr_error *e){
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic batch reduction outside qualified bounds");return false;
}
static bool eqstr(yyjson_val *v,const char *s){
    size_t n=strlen(s);return yyjson_is_str(v)&&yyjson_get_len(v)==n&&!memcmp(yyjson_get_str(v),s,n);
}
static bool target_keys(yyjson_val *expected,char out[B66_TARGETS][B66_KEY],size_t *count,vr_error *e){
    if(!yyjson_is_arr(expected))return conflict(e,"publish batch expected_targets must be a list");
    *count=yyjson_arr_size(expected);
    if(!*count||*count>B66_TARGETS)return conflict(e,"publish batch target count outside 1..64");
    size_t i,n;yyjson_val *row;
    yyjson_arr_foreach(expected,i,n,row){
        yyjson_val *p=yyjson_obj_get(row,"platform"),*a=yyjson_obj_get(row,"account_id"),*k=yyjson_obj_get(row,"key");
        if(!eqstr(p,"bilibili")&&!eqstr(p,"douyin")&&!eqstr(p,"xiaohongshu")&&!eqstr(p,"kuaishou"))
            return conflict(e,"invalid original publish target platform");
        const char *account=yyjson_is_str(a)&&yyjson_get_len(a)?yyjson_get_str(a):"default";
        size_t an=yyjson_is_str(a)&&yyjson_get_len(a)?yyjson_get_len(a):7U;
        size_t pn=yyjson_get_len(p);
        if(an+pn+1U>=B66_KEY||memchr(account,0,an))return hold(e);
        memcpy(out[i],yyjson_get_str(p),pn);out[i][pn]=':';
        memcpy(out[i]+pn+1U,account,an);out[i][pn+1U+an]=0;
        if(yyjson_is_str(k)&&yyjson_get_len(k)&&!eqstr(k,out[i]))
            return conflict(e,"publish target key does not match its platform/account");
        for(size_t j=0;j<i;j++)if(!strcmp(out[i],out[j]))return conflict(e,"duplicate publish target in batch");
    }
    return true;
}
static yyjson_doc *parse_col(vr_db_result *r,size_t row,size_t column){
    size_t n=0;const char *s=vr_db_result_value(r,row,column,&n);
    return s&&n<=2U*1024U*1024U?yyjson_read(s,n,0):NULL;
}
static bool fetch_label(yyjson_doc *expected,yyjson_doc *latest,yyjson_doc *outcomes,char target[16],vr_error *e){
    char keys[B66_TARGETS][B66_KEY];size_t n=0;
    if(!target_keys(yyjson_doc_get_root(expected),keys,&n,e))return false;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return hold(e);
    yyjson_mut_val *obj=yyjson_mut_obj(d),*arr=yyjson_mut_arr(d);
    bool ok=obj&&arr;
    for(size_t i=0;ok&&i<n;i++)ok=yyjson_mut_arr_append(arr,yyjson_mut_strcpy(d,keys[i]));
    if(ok)ok=yyjson_mut_obj_add_val(d,obj,"targets",arr)&&
        yyjson_mut_obj_add_val(d,obj,"latest",yyjson_val_mut_copy(d,yyjson_doc_get_root(latest)))&&
        yyjson_mut_obj_add_val(d,obj,"outcomes",yyjson_val_mut_copy(d,yyjson_doc_get_root(outcomes)));
    char *raw=NULL,*label=NULL;const char *detail=NULL;
    if(ok){yyjson_mut_doc_set_root(d,obj);raw=yyjson_mut_write(d,0,NULL);}
    yyjson_mut_doc_free(d);
    if(raw)ok=vr_publish_batch_aggregate_label((vr_publish_batch_aggregate_text){raw,strlen(raw)},&label,&detail)==200;
    else ok=false;
    yyjson_doc *parsed=ok?yyjson_read(label,strlen(label),0):NULL;
    yyjson_val *v=parsed?yyjson_doc_get_root(parsed):NULL;
    ok=ok&&yyjson_is_str(v)&&yyjson_get_len(v)<16U;
    if(ok){size_t len=yyjson_get_len(v);memcpy(target,yyjson_get_str(v),len);target[len]=0;}
    yyjson_doc_free(parsed);free(raw);free(label);
    return ok||hold(e);
}
static bool current_task(vr_db_transaction *tx,const char *task,const char *batch,yyjson_doc **aggregate,bool *is_current,vr_error *e){
    vr_db_result *r=NULL;yyjson_doc *expected=NULL;yyjson_mut_doc *d=NULL;char *raw=NULL,*label=NULL;
    char (*seen)[B66_KEY]=calloc(B66_TARGETS*B66_BATCHES,B66_KEY);
    bool ok=false;size_t used=0;const char *p[]={task};*is_current=false;*aggregate=NULL;
    if(!seen)return hold(e);
    if(!vr_db_transaction_query(tx,"SELECT id::text,state,expected_targets::text FROM publish_batches WHERE task_id=$1::uuid ORDER BY created_at DESC,id DESC LIMIT 65",1,p,&r,e))goto done;
    if(vr_db_result_rows(r)>B66_BATCHES){hold(e);goto done;}
    d=yyjson_mut_doc_new(NULL);yyjson_mut_val *states=d?yyjson_mut_arr(d):NULL;
    if(!states){hold(e);goto done;}
    yyjson_mut_doc_set_root(d,states);
    for(size_t i=0;i<vr_db_result_rows(r);i++){
        expected=parse_col(r,i,2);if(!expected){hold(e);goto done;}
        yyjson_val *v=yyjson_doc_get_root(expected);
        if(yyjson_is_arr(v)&&!yyjson_arr_size(v)){yyjson_doc_free(expected);expected=NULL;continue;}
        size_t n=0;char keys[B66_TARGETS][B66_KEY];
        if(!target_keys(v,keys,&n,e))goto done;
        yyjson_doc_free(expected);expected=NULL;
        bool current=false;
        for(size_t k=0;k<n;k++){
            size_t j=0;while(j<used&&strcmp(seen[j],keys[k]))j++;
            if(j==used){memcpy(seen[used++],keys[k],strlen(keys[k])+1U);current=true;}
        }
        if(!current)continue;
        size_t len=0;const char *id=vr_db_result_value(r,i,0,&len);
        if(id&&len==36U&&!memcmp(id,batch,36U))*is_current=true;
        const char *state=vr_db_result_value(r,i,1,&len);
        if(!state){hold(e);goto done;}
        const char *label_state=!strcmp(state,"succeeded")?"succeeded":!strcmp(state,"partial_failed")?"partial_failed":!strcmp(state,"failed")?"failed":"active";
        if(!yyjson_mut_arr_append(states,yyjson_mut_str(d,label_state))){hold(e);goto done;}
    }
    if(!*is_current){ok=true;goto done;}
    raw=yyjson_mut_write(d,0,NULL);const char *detail=NULL;
    if(!raw||vr_publish_task_aggregate_label((vr_publish_batch_aggregate_text){raw,strlen(raw)},&label,&detail)!=200){hold(e);goto done;}
    *aggregate=yyjson_read(label,strlen(label),0);ok=*aggregate!=NULL;
    if(!ok)hold(e);
done:
    free(seen);free(raw);free(label);yyjson_doc_free(expected);yyjson_mut_doc_free(d);vr_db_result_free(r);return ok;
}
/* Caller owns task lock and fixed receipt mutation in same transaction.
 * Actual native event admission and dispatcher are deliberately absent. */
static bool reconcile_inert(vr_db_transaction *tx,const char *task,const char *batch,vr_error *e){
    vr_db_result *r=NULL;yyjson_doc *expected=NULL,*outcomes=NULL,*request=NULL,*latest=NULL,*aggregate=NULL;
    bool ok=false,is_current=false;const char *p[]={task,batch};char target[16];
    if(!vr_db_transaction_query(tx,"SELECT expected_targets::text,outcomes_json::text,request_json::text FROM publish_batches WHERE id=$2::uuid AND task_id=$1::uuid FOR UPDATE",2,p,&r,e))goto done;
    if(vr_db_result_rows(r)!=1){conflict(e,"original publish batch missing during reconciliation");goto done;}
    expected=parse_col(r,0,0);outcomes=parse_col(r,0,1);request=parse_col(r,0,2);
    if(!expected||!outcomes||!request){hold(e);goto done;}
    vr_db_result_free(r);r=NULL;
    const char *b[]={batch};
    if(!vr_db_transaction_query(tx,
        "SELECT COALESCE(jsonb_object_agg(k,s),'{}'::jsonb)::text FROM (SELECT DISTINCT ON (platform,account_id) "
        "platform::text||':'||COALESCE(account_id::text,'default') AS k,"
        "CASE WHEN state::text='submitted' AND response_json->>'runtime'='rust' AND response_json->>'receipt_verified'='false' "
        "AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL THEN 'unknown' ELSE state::text END AS s "
        "FROM publish_jobs WHERE batch_id=$1::uuid ORDER BY platform,account_id,updated_at DESC,created_at DESC,id DESC) v",1,b,&r,e))goto done;
    latest=parse_col(r,0,0);if(!latest){hold(e);goto done;}
    vr_db_result_free(r);r=NULL;
    if(!fetch_label(expected,latest,outcomes,target,e))goto done;
    const char *update[]={batch,target,strcmp(target,"active")?"true":"false"};
    if(!exec(tx,"UPDATE publish_batches SET state=$2::text,finished_at=CASE WHEN $2::text='succeeded' AND state<>'succeeded' THEN now() WHEN $3::boolean THEN COALESCE(finished_at,now()) ELSE NULL END,updated_at=now() WHERE id=$1::uuid",3,update,e))goto done;
    if(!current_task(tx,task,batch,&aggregate,&is_current,e))goto done;
    if(!is_current){ok=true;goto done;}
    yyjson_val *obj=yyjson_doc_get_root(aggregate);
    const char *u[]={task,yyjson_get_str(yyjson_obj_get(obj,"status")),
      yyjson_get_str(yyjson_obj_get(obj,"error_code")),yyjson_get_str(yyjson_obj_get(obj,"error_message"))};
    if(!u[1]){hold(e);goto done;}
    if(!exec(tx,"UPDATE tasks SET status=$2::task_status,error_code=$3,error_message=$4,updated_at=now() WHERE id=$1::uuid AND status<>'canceled'::task_status",4,u,e))goto done;
    ok=settle(tx,task,batch,yyjson_doc_get_root(request),target,e);
done:
    vr_db_result_free(r);yyjson_doc_free(expected);yyjson_doc_free(outcomes);yyjson_doc_free(request);
    yyjson_doc_free(latest);yyjson_doc_free(aggregate);return ok;
}
static bool inert_receipt(vr_db_transaction *tx,const char *task,const char *batch,const char *receipt,const char *state,vr_error *e){
    const char *p[]={task,batch};vr_db_result *r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",1,p,&r,e))return false;
    bool ok=vr_db_result_rows(r)==1;vr_db_result_free(r);r=NULL;if(!ok)return hold(e);
    if(!vr_db_transaction_query(tx,"SELECT COALESCE(b.request_json->>'runtime','') IN ('','legacy-fixture') AND NOT EXISTS(SELECT 1 FROM publish_jobs p WHERE p.batch_id=b.id AND p.task_id<>b.task_id) FROM publish_batches b WHERE b.task_id=$1::uuid AND b.id=$2::uuid FOR UPDATE OF b",2,p,&r,e))return false;
    ok=vr_db_result_rows(r)==1&&text_col(r,"t");vr_db_result_free(r);r=NULL;if(!ok)return hold(e);
    const char *args[]={receipt,task,batch,state};
    if(!vr_db_transaction_query(tx,"UPDATE publish_jobs SET state=$4::text WHERE id=$1::uuid AND task_id=$2::uuid AND batch_id=$3::uuid",4,args,&r,e))return false;
    unsigned long count=0;ok=vr_db_result_affected_rows(r,&count)&&count==1;vr_db_result_free(r);if(!ok)return hold(e);
    return reconcile_inert(tx,task,batch,e);
}
static bool hex32(const char *s){
    return s&&strlen(s)==32U&&strspn(s,"0123456789abcdef")==32U;
}
static bool private_net(const char *parent){
    char ns[64],init[64];ssize_t n=readlink("/proc/self/ns/net",ns,sizeof(ns)-1U);
    ssize_t m=readlink("/proc/1/ns/net",init,sizeof(init)-1U);
    if(n<1||m<1||n>=(ssize_t)sizeof(ns)-1||m>=(ssize_t)sizeof(init)-1||!parent)return false;
    ns[n]=0;init[m]=0;if(!strcmp(ns,parent)||!strcmp(ns,init))return false;
    struct ifaddrs *head=NULL;if(getifaddrs(&head))return false;
    bool ok=head!=NULL;
    for(struct ifaddrs *p=head;p;p=p->ifa_next)if(!p->ifa_name||strcmp(p->ifa_name,"lo")){ok=false;break;}
    freeifaddrs(head);return ok;
}
int main(void){
    const char *root=getenv("VR_B65_ROOT"),*marker=getenv("VR_B65_MARKER"),*password=getenv("VR_B65_PASSWORD");
    const char *task=getenv("VR_B65_TASK"),*batch=getenv("VR_B65_BATCH"),*target=getenv("VR_B65_TARGET"),*raw=getenv("VR_B65_REQUEST");
    static const char prefix[]="/tmp/vr-b65-parent-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U)||strlen(root)!=sizeof(prefix)-1U+8U||
       strspn(root+sizeof(prefix)-1U,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_")!=8U||
       !hex32(marker)||!hex32(password)||!task||!batch||!target||!raw||strlen(raw)>4096U||
       !private_net(getenv("VR_B65_PARENT_NETNS")))return 2;
    for(char **p=environ;*p;p++)if(!strncmp(*p,"PG",2U))return 2;
    char t[37],b[37],sock[128],url[256];
    if(!uuid_text(task,strlen(task),t)||strcmp(t,task)||!uuid_text(batch,strlen(batch),b)||strcmp(b,batch)||
       (strcmp(target,"active")&&strcmp(target,"succeeded")&&strcmp(target,"partial_failed")&&strcmp(target,"failed")))return 2;
    struct stat st;
    if(lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&07777U)!=0700U)return 2;
    (void)snprintf(sock,sizeof(sock),"%s/pg",root);
    if(lstat(sock,&st)||!S_ISDIR(st.st_mode))return 2;
    (void)snprintf(sock,sizeof(sock),"%s/pg/.s.PGSQL.5432",root);
    if(lstat(sock,&st)||!S_ISSOCK(st.st_mode))return 2;
    (void)snprintf(url,sizeof(url),"host=%s/pg port=5432 dbname=postgres user=postgres password=%s connect_timeout=5",root,password);
    yyjson_doc *doc=yyjson_read(raw,strlen(raw),0);if(!doc)return 2;
    vr_db_pool *db=NULL;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e;int rc=2;
    if(!vr_db_pool_open(url,1,5,&db,&e)||!vr_db_transaction_begin(db,&tx,&e))goto done;
    const char *m[]={marker};
    if(!vr_db_transaction_query(tx,"SELECT marker FROM vr_b65_parent_fixture WHERE marker=$1",1,m,&r,&e)||vr_db_result_rows(r)!=1)goto done;
    vr_db_result_free(r);r=NULL;
    if(!exec(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&e))goto done;
    const char *receipt=getenv("VR_B66_RECEIPT_JOB"),*state=getenv("VR_B66_RECEIPT_STATE");
    bool success;
    if(receipt||state){
        char id[37];
        if(!receipt||!state||!uuid_text(receipt,strlen(receipt),id)||strcmp(id,receipt)||
           (strcmp(state,"submitted")&&strcmp(state,"published")&&strcmp(state,"failed")&&strcmp(state,"unknown")&&strcmp(state,"submitting")))goto done;
        success=inert_receipt(tx,task,batch,receipt,state,&e);
    }else{
        const char *params[]={task,batch};
        if(!vr_db_transaction_query(tx,"SELECT t.id FROM tasks t JOIN publish_batches b ON b.task_id=t.id WHERE t.id=$1::uuid AND b.id=$2::uuid FOR UPDATE OF t,b",2,params,&r,&e)||vr_db_result_rows(r)!=1)goto done;
        vr_db_result_free(r);r=NULL;
        success=settle(tx,task,batch,yyjson_doc_get_root(doc),target,&e);
    }
    if(success){
        if(!vr_db_transaction_commit(tx,&e)){tx=NULL;goto done;}tx=NULL;puts("B65_PARENT OK");
    }else{
        vr_db_transaction_rollback(tx);tx=NULL;
        if(e.code==VR_ERROR_CONFLICT)printf("B65_PARENT CONFLICT:%s\n",e.message);
        else if(e.code==VR_ERROR_UNAVAILABLE)puts("B65_PARENT HOLD");
        else puts("B65_PARENT DB_ERROR");
    }
    rc=0;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(db)vr_db_pool_close(db);
    yyjson_doc_free(doc);return rc;
}
