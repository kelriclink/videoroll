/* Test-only fixed native SAU admission; never run a publisher. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/db.h"
#include "videoroll/sau_direct_admission.h"
#include "videoroll/crypto.h"
#include "videoroll/storage.h"
#include "videoroll/agent_verification.h"
#include "videoroll/publish_all_guard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <fcntl.h>
extern char **environ;

static bool uuid4(char out[37]){
    unsigned char b[16];if(!vr_crypto_random_bytes(b,sizeof(b)))return false;
    b[6]=(unsigned char)((b[6]&15U)|64U);b[8]=(unsigned char)((b[8]&63U)|128U);
    return snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15])==36;
}
static bool col(vr_db_result *r,size_t i,const char *s){
    size_t n=0;const char *v=vr_db_result_value(r,0,i,&n);return v&&n==strlen(s)&&!memcmp(v,s,n);
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *err){bool ok=vr_db_transaction_query(tx,sql,n,p,r,err);if(!ok)fprintf(stderr,"synthetic failed query: %.400s\n",sql);return ok;}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const p[],bool row,vr_error *err){
    vr_db_result *r=NULL;unsigned long changed=0;
    bool ok=query(tx,sql,n,p,&r,err)&&(!row||(vr_db_result_affected_rows(r,&changed)&&changed==1));vr_db_result_free(r);return ok;
}
static bool pred(vr_db_transaction *tx,const char *sql,int n,const char *const p[],bool *v,vr_error *err){
    vr_db_result *r=NULL;bool ok=query(tx,sql,n,p,&r,err)&&vr_db_result_rows(r)==1&&(col(r,0,"t")||col(r,0,"f"));
    if(ok)*v=col(r,0,"t");
    vr_db_result_free(r);return ok;
}

#define A "11111111-1111-4111-8111-000000000073"
#define EXPECTED "[{\"platform\":\"xiaohongshu\",\"account_id\":\"" A "\",\"key\":\"xiaohongshu:" A "\"}]"
#define OTHER "[{\"platform\":\"douyin\",\"account_id\":\"" A "\"}]"
#define NAME "fixture-direct-xhs"
#define META "{\"title\":\"Fixed fixture direct SAU\",\"desc\":\"Fixture description\",\"tags\":[\"fixture\"]}"
static bool receipt(vr_db_transaction *tx,const char *job,char **body,vr_error *e){
    const char *p[]={job};vr_db_result *r=NULL;size_t n=0;
    bool ok=query(tx,"SELECT jsonb_build_object('job_id',id,'platform',platform::text,'state',state::text,'external_id',external_id,'external_url',external_url,'response',response_json)::text FROM publish_jobs WHERE id=$1::uuid",1,p,&r,e)&&vr_db_result_rows(r)==1;
    const char *s=ok?vr_db_result_value(r,0,0,&n):NULL;
    *body=s?strndup(s,n):NULL;vr_db_result_free(r);return *body!=NULL;
}
static unsigned enqueue(vr_db_transaction *tx,const char *job,vr_error *e,const char **detail){
    char key[64],event[37],op[37];vr_db_result *r=NULL;size_t n=0;
    bool found=false;unsigned status=500;char *actual=NULL;
    snprintf(key,sizeof(key),"publish-job:%s",job);
    if(!uuid4(event)||!uuid4(op))goto done;
    const char *p[]={job,key};
    if(!query(tx,"UPDATE publish_jobs SET operation_key=COALESCE(NULLIF(operation_key,''),$2) WHERE id=$1::uuid RETURNING operation_key",2,p,&r,e)||vr_db_result_rows(r)!=1)goto done;
    const char *s=vr_db_result_value(r,0,0,&n);if(!s||!(actual=strndup(s,n)))goto done;
    const char *ev[]={event,job,actual};
    if(!command(tx,"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status) SELECT $1::uuid,'publish.dispatch','publish_job',$2::text,'social_publisher.process_job',jsonb_build_object('args',jsonb_build_array($2::text),'queue','social_publish'),$3::text,'native_pending' WHERE NOT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key=$3::text)",3,ev,false,e))goto done;
    const char *keyp[]={actual};
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key=$1 AND status IN('native_pending','native_running','native_completed'))",1,keyp,&found,e))goto done;
    if(!found){status=409;*detail="conflict: legacy SAU dispatch exists; drain or reconcile it before native cutover";goto done;}
    const char *oq[]={op,actual,job};
    if(!command(tx,"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) VALUES($1::uuid,$2,'rust-sau-publish','pending',jsonb_build_object('job_id',$3::uuid)) ON CONFLICT(operation_key) DO NOTHING",3,oq,false,e))goto done;
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key=$1 AND runtime_engine='rust-sau-publish')",1,keyp,&found,e))goto done;
    if(!found){status=409;*detail="conflict: legacy operation owns SAU dispatch";goto done;}
    status=200;
done: free(actual);vr_db_result_free(r);return status;
}
static void run(vr_db_pool *db,const char *task,const char *batch){
    char video[128],job[37],result_job[37],*body=NULL;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    vr_error e;vr_error_clear(&e);bool found=false,published=false,repair=false;
    unsigned status=500;const char *detail="internal server error";
    snprintf(video,sizeof(video),"v2/render/%s/fixture.mp4",task);
    const char *p[]={task};
    if(!vr_db_transaction_begin(db,&tx,&e)||!command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,&e))goto done;
    if(!query(tx,"SELECT status::text,runtime_owner,source_license::text FROM tasks WHERE id=$1::uuid FOR UPDATE",1,p,&r,&e))goto done;
    if(!vr_db_result_rows(r)){status=404;detail="resource not found: task not found";goto done;}
    if(!col(r,1,"rust")||col(r,2,"unknown")){status=409;detail="conflict: native SAU publication requires a Rust-owned licensed task";goto done;}
    published=col(r,0,"published");bool canceled=col(r,0,"canceled");
    vr_db_result_free(r);r=NULL;
    /* Exact synthetic canonical list or a fixed known other-target list.
     * All broader expected_targets validation remains outside this fixture. */
    if(batch){
        const char *bp[]={batch,task,EXPECTED,OTHER};
        if(!query(tx,"SELECT expected_targets=$3::jsonb,expected_targets=$4::jsonb FROM publish_batches WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE",4,bp,&r,&e))goto done;
        if(!vr_db_result_rows(r)){status=400;detail="invalid input: publish batch does not belong to this task";goto done;}
        if(!col(r,0,"t")){if(col(r,1,"t")){status=400;detail="invalid input: publish target is not part of this batch";}
            else{status=501;detail="fixed synthetic batch targets required";}goto done;}
        vr_db_result_free(r);r=NULL;
    }
    const char *ap[]={A};
    if(!query(tx,"SELECT platform::text,is_active,check_state,name,secrets_encrypted='' FROM accounts WHERE id=$1::uuid FOR UPDATE",1,ap,&r,&e))goto done;
    if(!vr_db_result_rows(r)||!col(r,0,"xiaohongshu")||!col(r,1,"t")){status=400;detail="invalid input: active account for platform not found";goto done;}
    if(!col(r,2,"valid")){status=400;detail="invalid input: social account must be validated before publishing";goto done;}
    if(!col(r,3,NAME)||!col(r,4,"t")){status=501;detail="fixed synthetic account required";goto done;}
    vr_db_result_free(r);r=NULL;
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status IN('pending','processing') AND request_json->>'platform'='xiaohongshu' AND request_json->>'account_name'='" NAME "')",0,NULL,&found,&e))goto done;
    if(found){status=409;detail="conflict: account is busy; wait for browser login";goto done;}
    const char *prior[]={task,A,batch};
    if(!query(tx,"SELECT id::text,(state::text='submitting' AND started_at IS NULL AND lease_until IS NULL),batch_id::text,state::text FROM publish_jobs WHERE task_id=$1::uuid AND platform::text='xiaohongshu' AND account_id=$2::uuid AND state::text IN('submitting','submitted','unknown','published') ORDER BY CASE WHEN $3::uuid IS NULL OR batch_id IS NOT DISTINCT FROM $3::uuid THEN 0 ELSE 1 END,created_at DESC,id DESC LIMIT 1 FOR UPDATE",3,prior,&r,&e))goto done;
    if(vr_db_result_rows(r)){
        size_t n=0;const char *s=vr_db_result_value(r,0,0,&n);if(!s||n!=36)goto done;memcpy(job,s,36);job[36]=0;memcpy(result_job,job,sizeof job);repair=col(r,1,"t");
        size_t bn=0;bool same=batch&&col(r,2,batch),unbound=vr_db_result_value(r,0,2,&bn)==NULL;
        bool copyable=col(r,3,"submitted")||col(r,3,"published");
        vr_db_result_free(r);r=NULL;
        if(batch&&!same){
            if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid AND request_json->>'runtime'='rust-mixed-v1')",1,p,&found,&e))goto done;
            if(found){status=409;detail="conflict: mixed publication receipt cannot be rebound";goto done;}
            if(copyable){
                if(!uuid4(result_job))goto done;
                const char *cp[]={result_job,batch,job};
                if(!command(tx,"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,bili_account_id,cover_key,meta_json,state,external_id,external_url,bvid,aid,response_json,started_at,finished_at) SELECT $1::uuid,task_id,$2::uuid,platform,account_id,bili_account_id,cover_key,meta_json || jsonb_build_object('reused_from_job_id',id::text),state,external_id,external_url,bvid,aid,response_json,started_at,finished_at FROM publish_jobs WHERE id=$3::uuid",3,cp,true,&e))goto done;
            }else if(unbound){
                const char *bp[]={job,batch};
                if(!command(tx,"UPDATE publish_jobs SET batch_id=$2::uuid,updated_at=now() WHERE id=$1::uuid",2,bp,true,&e))goto done;
            }else{status=409;detail="conflict: prior batch has unresolved submission; reconcile before publishing";goto done;}
        }
        if(repair){status=enqueue(tx,job,&e,&detail);if(status!=200)goto done;status=500;}
    }else{
        vr_db_result_free(r);r=NULL;
        if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid AND request_json->>'runtime'='rust-mixed-v1')",1,p,&found,&e))goto done;
        if(found){status=409;detail="conflict: mixed batch owns all admission; use publish_all";goto done;}
        if(canceled){status=409;detail="conflict: canceled task cannot be submitted";goto done;}
        const char *vp[]={task,video};
        if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND storage_key=$2 AND kind::text IN('video_raw','video_final','video_dubbed'))",2,vp,&found,&e))goto done;
        if(!found){status=400;detail="invalid input: video asset does not belong to task";goto done;}
        if(!uuid4(job))goto done;
        memcpy(result_job,job,sizeof job);
        const char *pj[]={job,task,A,video,META,batch};
        if(!command(tx,"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,meta_json,state) SELECT $1::uuid,$2::uuid,$6::uuid,platform,id,jsonb_build_object('platform','xiaohongshu','account_id',id,'account_name','" NAME "','video',jsonb_build_object('type','storage','key',$4::text),'cover',NULL,'meta',$5::jsonb,'platform_options','{}'::jsonb),'submitting' FROM accounts WHERE id=$3::uuid",6,pj,true,&e))goto done;
        status=enqueue(tx,job,&e,&detail);if(status!=200)goto done;status=500;
        if(!batch&&!published&&!command(tx,"UPDATE tasks SET status='publishing',error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid",1,p,true,&e))goto done;
    }
    if(!receipt(tx,result_job,&body,&e))goto done;
    if(!vr_db_transaction_commit(tx,&e)){tx=NULL;goto done;}tx=NULL;status=200;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(status==500)fprintf(stderr,"fixture SQL failure: %.200s\n",e.message);
    if(status==200)printf("{\"status\":200,\"body\":%s}\n",body);
    else printf("{\"status\":%u,\"body\":{\"detail\":\"%s\"}}\n",status,detail);
    free(body);
}
static bool hex32(const char *s){
    if(!s)return false;
    for(size_t i=0;i<32;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
static bool fixture_root(const char *root){
    static const char prefix[]="/tmp/vr-sau-intake-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U))return false;
    const char *p=root+sizeof(prefix)-1U;size_t n=strlen(p);
    if(n<8U||n>32U)return false;
    for(size_t i=0;i<n;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",p[i]))return false;
    return true;
}
static bool exact_fixture_url(const char *url,const char *root){
    static const char prefix[]="postgresql://postgres:",suffix[]="@localhost/postgres?host=";
    if(!url||strncmp(url,prefix,sizeof(prefix)-1U))return false;
    const char *p=url+sizeof(prefix)-1U;
    if(!hex32(p)||strncmp(p+32,suffix,sizeof(suffix)-1U))return false;
    p+=32+sizeof(suffix)-1U;
    char path[256];size_t n=0;
    for(size_t i=0;root[i];i++){
        if(root[i]=='/'){if(n+3U>=sizeof(path))return false;memcpy(path+n,"%2F",3);n+=3U;}
        else{if(n+1U>=sizeof(path))return false;path[n++]=root[i];}
    }
    if(n+6U>=sizeof(path))return false;
    memcpy(path+n,"%2Fpg",6U);return !strcmp(p,path);
}
/* libpq environment may alter an otherwise explicit URI (PGHOSTADDR,
 * PGPORT, service and related defaults). Reject all PG* before DB open. */
static bool clean_pg_env(void){
    for(char **e=environ;e&&*e;e++)if(!strncmp(*e,"PG",2))return false;
    return true;
}
static bool private_socket(const char *root){
    int fd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return false;
    int pg=openat(fd,"pg",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    struct stat st;bool ok=pg>=0&&!fstatat(pg,".s.PGSQL.5432",&st,AT_SYMLINK_NOFOLLOW)&&S_ISSOCK(st.st_mode);
    if(pg>=0)close(pg);
    close(fd);return ok;
}
static bool private_net(void){
    struct ifaddrs *head=NULL;if(getifaddrs(&head))return false;bool ok=head!=NULL;
    for(struct ifaddrs *i=head;i;i=i->ifa_next)if(!i->ifa_name||strcmp(i->ifa_name,"lo")){ok=false;break;}
    freeifaddrs(head);return ok;
}
int main(int argc,char **argv){
    const char *url=getenv("VR_SAU_INTAKE_FIXTURE_DATABASE_URL"),*root=getenv("VR_SAU_INTAKE_FIXTURE_ROOT"),*marker=getenv("VR_SAU_INTAKE_FIXTURE_MARKER");
    struct stat st;vr_db_pool *db=NULL;vr_db_result *r=NULL;vr_error err;unsigned char id[16];
    bool typed=argc==4&&!strcmp(argv[1],"--typed");
    if((!typed&&((argc!=2&&argc!=3)||(argc==3&&(strlen(argv[2])!=36U||!vr_agent_uuid_parse(argv[2],36U,id)))||strlen(argv[1])!=36U||!vr_agent_uuid_parse(argv[1],36U,id)))||!fixture_root(root)||
       lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&077U)||
       !marker||strlen(marker)!=32||!hex32(marker)||!exact_fixture_url(url,root)||!clean_pg_env()||!private_net()||!private_socket(root)||
       !vr_db_pool_open(url,2,3,&db,&err))return 2;
    const char *p[]={marker};
    bool guard=vr_db_query_params(db,"SELECT 1 FROM sau_direct_intake_fixture_marker WHERE marker=$1",1,p,&r,&err)&&vr_db_result_rows(r)==1;
    vr_db_result_free(r);
    if(!guard){vr_db_pool_close(db);return 2;}
    if(typed){
        char *body=NULL;int code=vr_sau_direct_admission(db,argv[2],argv[3],strlen(argv[3]),&body,&err);
        if(code==200)printf("{\"status\":200,\"body\":%s}\n",body);
        else printf("{\"status\":%d,\"body\":{\"detail\":\"%s\"}}\n",code,err.message);
        free(body);
    }else run(db,argv[1],argc==3?argv[2]:NULL);vr_db_pool_close(db);return 0;
}
