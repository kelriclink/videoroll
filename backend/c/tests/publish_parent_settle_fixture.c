/* Test-only transaction helper mirroring Rust settle_auto_parent. No caller in
 * production, no publication/batch admission or network operations. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/db.h"
#include "videoroll/agent_verification.h"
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
    const char *params[]={task,batch};
    if(!vr_db_transaction_query(tx,"SELECT t.id FROM tasks t JOIN publish_batches b ON b.task_id=t.id WHERE t.id=$1::uuid AND b.id=$2::uuid FOR UPDATE OF t,b",2,params,&r,&e)||vr_db_result_rows(r)!=1)goto done;
    vr_db_result_free(r);r=NULL;
    if(settle(tx,task,batch,yyjson_doc_get_root(doc),target,&e)){
        if(!vr_db_transaction_commit(tx,&e)){tx=NULL;goto done;}tx=NULL;puts("B65_PARENT OK");
    }else{
        vr_db_transaction_rollback(tx);tx=NULL;
        if(e.code==VR_ERROR_CONFLICT)printf("B65_PARENT CONFLICT:%s\n",e.message);
        else puts("B65_PARENT DB_ERROR");
    }
    rc=0;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(db)vr_db_pool_close(db);
    yyjson_doc_free(doc);return rc;
}
