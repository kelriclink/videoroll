/* Test-only isolated two-SAU mixed-native admission, no HTTP dispatch.
 * Fixed approved review and synthetic empty-secret account rows only. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/db.h"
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

#define A "11111111-1111-4111-8111-000000000071"
#define B "11111111-1111-4111-8111-000000000072"
#define META "{\"desc\":\"Fixture description\",\"tags\":[\"fixture\"],\"title\":\"Fixture licensed video\"}"
#define RULES "{\"ai_rules\":\"fixed synthetic rule\",\"blocked_words\":[],\"enabled\":true}"
#define REVIEW "{\"enabled\":true,\"ok\":true,\"review_mode\":\"ai\",\"reviewed\":true}"
#define FINGERPRINT "{\"meta\":" META ",\"revision\":3,\"rules\":" RULES ",\"subtitle\":\"\"}"
#define ACCOUNTS "{\"kuaishou\":\"" B "\",\"xiaohongshu\":\"" A "\"}"
#define TARGETS "[\"xiaohongshu\",\"kuaishou\"]"
#define EXPECTED "[{\"platform\":\"xiaohongshu\",\"account_id\":\"" A "\",\"key\":\"xiaohongshu:" A "\"},{\"platform\":\"kuaishou\",\"account_id\":\"" B "\",\"key\":\"kuaishou:" B "\"}]"
#define VIDEO "synthetic-sau-mixed-p1\n"
static bool sha(const char *s,char out[65]){
    unsigned char b[32];if(!vr_crypto_sha256((const unsigned char*)s,strlen(s),b))return false;
    for(size_t i=0;i<32;i++)snprintf(out+i*2U,3U,"%02x",b[i]);
    return true;
}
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
static bool exact_file(const char *root,const char *key){
    char *raw=NULL;size_t n=0;vr_error err;
    bool ok=vr_storage_read_file(root,key,sizeof(VIDEO),&raw,&n,&err)&&n==sizeof(VIDEO)-1U&&!memcmp(raw,VIDEO,n);
    free(raw);return ok;
}
static void print(unsigned status,const char *detail,const char *body){
    if(body)printf("{\"status\":%u,\"body\":%s}\n",status,body);
    else printf("{\"status\":%u,\"body\":{\"detail\":\"%s\"}}\n",status,detail);
}
static unsigned replay(vr_db_pool *db,const char *task,const char *body,char **out,vr_error *e){
    vr_config c={0};bool plain=false;
    return (unsigned)vr_publish_all_guard(db,&c,task,body,strlen(body),NULL,out,&plain,e);
}
static void run(vr_db_pool *db,const char *root,const char *task){
    char video[128],request[1024],canonical[2048],fp[65],review_fp[65],video_sha[65],*receipt=NULL;
    vr_error err;vr_error_clear(&err);vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool found=false;
    unsigned status=500;const char *detail="internal server error";
    snprintf(video,sizeof(video),"v2/render/%s/fixture.mp4",task);
    snprintf(request,sizeof(request),"{\"platforms\":" TARGETS ",\"account_ids\":" ACCOUNTS ",\"video_key\":\"%s\",\"meta\":" META "}",video);
    snprintf(canonical,sizeof(canonical),"{\"account_id\":null,\"account_ids\":" ACCOUNTS ",\"cover_key\":null,\"force_retry\":false,\"fresh_batch\":false,\"meta\":" META ",\"platform_meta\":{},\"platform_options\":{},\"platforms\":" TARGETS ",\"skip_review\":false,\"typeid_mode\":null,\"video_key\":\"%s\",\"video_parts\":null}",video);
    if(!sha(canonical,fp)||!sha(FINGERPRINT,review_fp)||!sha(VIDEO,video_sha))goto done;
    status=replay(db,task,request,&receipt,&err);
    if(status!=503){detail=err.message;goto done;}
    if(strcmp(err.message,"service unavailable: SAU publishing has not been explicitly enabled")){detail=err.message;goto done;}
    status=500;
    if(!vr_db_transaction_begin(db,&tx,&err)||!command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,false,&err)||
       !command(tx,"SELECT pg_advisory_xact_lock(hashtextextended('vr2.publish.review.settings',0))",0,NULL,false,&err))goto done;
    const char *p[]={task};
    if(!query(tx,"SELECT status::text,source_license::text,runtime_owner FROM tasks WHERE id=$1::uuid FOR UPDATE",1,p,&r,&err))goto done;
    if(!vr_db_result_rows(r)||!col(r,2,"rust")){status=409;detail="conflict: mixed admission requires a licensed, ready Rust task";goto done;}
    bool ready=(col(r,0,"rendered")||col(r,0,"approved")||col(r,0,"ready_for_review")||col(r,0,"subtitle_ready"))&&!col(r,1,"unknown");
    vr_db_result_free(r);r=NULL;
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid AND request_json->>'runtime'='rust-mixed-v1')",1,p,&found,&err))goto done;
    if(found){vr_db_transaction_rollback(tx);tx=NULL;status=replay(db,task,request,&receipt,&err);detail=err.message;goto done;}
    if(!ready){status=409;detail="conflict: mixed admission requires a licensed, ready Rust task";goto done;}
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid) OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid) OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid) OR EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND state IN ('running','paused','unknown')) OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND stage='publish' AND state IN ('pending','running','awaiting','unknown','succeeded'))",1,p,&found,&err))goto done;
    if(found){status=409;detail="conflict: existing publication or active workflow requires reconciliation before mixed admission";goto done;}
    const char *proof[]={task,review_fp,REVIEW};
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid AND publish_review_fingerprint=$2 AND publish_review_approved AND publish_review_result=$3::jsonb) AND NOT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='subtitle_srt'::asset_kind)",3,proof,&found,&err))goto done;
    if(!found){status=501;detail="fixture approved review proof unavailable";goto done;}
    const char *rules[]={RULES};
    if(!query(tx,"SELECT 1 FROM app_settings WHERE key='publish.review.settings' AND value_json=$1::jsonb FOR SHARE",1,rules,&r,&err))goto done;
    if(!vr_db_result_rows(r)){status=501;detail="fixture review rules proof unavailable";goto done;}vr_db_result_free(r);r=NULL;
    if(!query(tx,"SELECT 1 FROM app_settings WHERE key='publish.platforms' AND value_json->'xiaohongshu'='true'::jsonb AND value_json->'kuaishou'='true'::jsonb FOR SHARE",0,NULL,&r,&err))goto done;
    if(!vr_db_result_rows(r)){status=409;detail="conflict: SAU target disabled";goto done;}vr_db_result_free(r);r=NULL;
    const char *asset[]={task,video,video_sha};
    if(!query(tx,"SELECT 1 FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key AND o.state='live' WHERE a.task_id=$1::uuid AND a.kind='video_final'::asset_kind AND a.storage_key=$2 AND a.sha256=$3 AND a.size_bytes=23 AND o.checksum_sha256=$3 AND o.size_bytes=23 FOR SHARE OF a,o",3,asset,&r,&err))goto done;
    if(!vr_db_result_rows(r)){status=404;detail="resource not found: task video_final asset missing for SAU publication";goto done;}
    vr_db_result_free(r);r=NULL;
    if(!exact_file(root,video)){status=501;detail="fixture media proof unavailable";goto done;}
    char batch[37];
    if(!uuid4(batch))goto done;
    const char *bp[]={batch,task,EXPECTED,fp,TARGETS};
    if(!command(tx,"INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json,outcomes_json,cleanup_delivery_version) VALUES($1::uuid,$2::uuid,'active',$3::jsonb,jsonb_build_object('runtime','rust-mixed-v1','fingerprint',$4::text,'platforms',$5::jsonb,'auto_parent',NULL),'{}'::jsonb,2)",5,bp,true,&err))goto done;
    const char *platforms[]={"xiaohongshu","kuaishou"},*accounts[]={A,B};
    for(size_t k=0;k<2;k++){
        char name[64],job[37],event[37],op[37],operation[64];snprintf(name,sizeof(name),"fixture-%s",platforms[k]);
        const char *acc[]={accounts[k],platforms[k],name};
        if(!query(tx,"SELECT 1 FROM accounts WHERE id=$1::uuid AND platform::text=$2 AND name=$3 AND is_active AND check_state='valid' AND secrets_encrypted='' FOR UPDATE",3,acc,&r,&err))goto done;
        if(!vr_db_result_rows(r)){status=409;detail="conflict: SAU account missing, inactive or unvalidated";goto done;}vr_db_result_free(r);r=NULL;
        const char *login[]={platforms[k],name};
        if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status IN ('pending','processing') AND request_json->>'platform'=$1 AND request_json->>'account_name'=$2)",2,login,&found,&err))goto done;
        if(found){status=409;detail="conflict: account is busy; wait for browser login";goto done;}
        if(!uuid4(job)||!uuid4(event)||!uuid4(op))goto done;
        snprintf(operation,sizeof(operation),"publish-job:%s",job);
        const char *pj[]={job,task,batch,accounts[k],platforms[k],name,video,META,operation};
        if(!command(tx,"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,cover_key,meta_json,state,operation_key) SELECT $1::uuid,$2::uuid,$3::uuid,platform,id,NULL,jsonb_build_object('platform',$5::text,'account_id',$4::uuid,'account_name',$6::text,'video',jsonb_build_object('type','storage','key',$7::text),'cover',NULL,'meta',$8::jsonb,'platform_options','{}'::jsonb),'submitting',$9 FROM accounts WHERE id=$4::uuid",9,pj,true,&err))goto done;
        const char *ev[]={event,job,operation};
        if(!command(tx,"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status) VALUES($1::uuid,'publish.dispatch','publish_job',$2::text,'social_publisher.process_job',jsonb_build_object('args',jsonb_build_array($2::text),'queue','social_publish'),$3::text,'native_pending')",3,ev,true,&err))goto done;
        const char *oq[]={op,operation,job};
        if(!command(tx,"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) VALUES($1::uuid,$2,'rust-sau-publish','pending',jsonb_build_object('job_id',$3::text))",3,oq,true,&err))goto done;
    }
    const char *tp[]={task,batch};
    if(!command(tx,"UPDATE tasks SET active_publish_batch_id=$2::uuid,status='publishing',error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid",2,tp,true,&err))goto done;
    if(!vr_db_transaction_commit(tx,&err)){tx=NULL;goto done;}tx=NULL;
    status=replay(db,task,request,&receipt,&err);detail=err.message;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(status==500)fprintf(stderr,"synthetic fixture SQL failure: %.200s\n",err.message);
    print(status,detail,status==200?receipt:NULL);free(receipt);
}
static bool hex32(const char *s){
    if(!s)return false;
    for(size_t i=0;i<32;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
static bool fixture_root(const char *root){
    static const char prefix[]="/tmp/vr-sau-mixed-";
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
    const char *url=getenv("VR_SAU_FIXTURE_DATABASE_URL"),*root=getenv("VR_SAU_FIXTURE_ROOT"),*marker=getenv("VR_SAU_FIXTURE_MARKER");
    struct stat st;vr_db_pool *db=NULL;vr_db_result *r=NULL;vr_error err;unsigned char id[16];
    if(argc!=2||strlen(argv[1])!=36U||!vr_agent_uuid_parse(argv[1],36U,id)||!fixture_root(root)||
       lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&077U)||
       !marker||strlen(marker)!=32||!hex32(marker)||!exact_fixture_url(url,root)||!clean_pg_env()||!private_net()||!private_socket(root)||
       !vr_db_pool_open(url,2,3,&db,&err))return 2;
    const char *p[]={marker};
    bool guard=vr_db_query_params(db,"SELECT 1 FROM sau_mixed_fixture_marker WHERE marker=$1",1,p,&r,&err)&&vr_db_result_rows(r)==1;
    vr_db_result_free(r);
    if(!guard){vr_db_pool_close(db);return 2;}
    run(db,root,argv[1]);vr_db_pool_close(db);return 0;
}
