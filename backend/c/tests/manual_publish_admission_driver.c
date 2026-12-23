/* Isolated positive-admission prototype, deliberately NOT an HTTP handler.
 * Only one hard-coded synthetic account, exact review/metadata and P1 bytes.
 * No credential decoding, model, process spawn, network or live publication. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/db.h"
#include "videoroll/crypto.h"
#include "videoroll/publish_review.h"
#include "videoroll/storage.h"
#include "videoroll/agent_verification.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ACCOUNT "11111111-1111-4111-8111-000000000099"
#define COOKIE "SESSDATA=fixture-only; bili_jct=1234567890123456"
#define ENCODED "dbplain:v1:" COOKIE
#define ROTATED "1970-01-01T00:00:00.000001Z"
#define META "{\"copyright\":1,\"cover\":\"\",\"desc\":\"Synthetic metadata\",\"desc_format_id\":9999,\"dynamic\":\"\",\"mission_id\":null,\"no_reprint\":1,\"source\":\"\",\"subtitle\":{\"lan\":\"\",\"open\":0},\"tags\":[\"fixture\"],\"title\":\"Fixture licensed video\",\"topic_id\":null,\"typeid\":171,\"web_os\":3}"
#define RULES "{\"ai_rules\":\"fixture rule\",\"blocked_words\":[],\"enabled\":true}"
#define REVIEW "{\"enabled\":true,\"ok\":true,\"review_mode\":\"ai\",\"reviewed\":true}"
#define SRT "1\n00:00:00,000 --> 00:00:01,000\nFixture subtitle\n"
#define VIDEO "synthetic-p1-content"
#define FINGERPRINT "{\"meta\":" META ",\"revision\":3,\"rules\":" RULES ",\"subtitle\":\"Fixture subtitle\"}"
static bool sha(const unsigned char *p,size_t n,char out[65]){
    unsigned char b[32];static const char h[]="0123456789abcdef";
    if(!vr_crypto_sha256(p,n,b))return false;
    for(size_t i=0;i<32;i++){out[2*i]=h[b[i]>>4];out[2*i+1]=h[b[i]&15U];}
    out[64]=0;vr_crypto_clear(b,sizeof(b));return true;
}
static bool uuid4(char out[37]){
    unsigned char b[16];if(!vr_crypto_random_bytes(b,sizeof(b)))return false;
    b[6]=(unsigned char)((b[6]&15U)|64U);b[8]=(unsigned char)((b[8]&63U)|128U);
    int n=snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
       b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
    vr_crypto_clear(b,sizeof(b));return n==36;
}
static bool col(vr_db_result *r,size_t i,const char *s){
    size_t n=0;const char *p=vr_db_result_value(r,0,i,&n);return p&&n==strlen(s)&&!memcmp(p,s,n);
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_error *e,bool row){
    vr_db_result *r=NULL;unsigned long affected=0;
    bool ok=query(tx,sql,n,p,&r,e)&&(!row||(vr_db_result_affected_rows(r,&affected)&&affected==1));
    vr_db_result_free(r);return ok;
}
static bool boolean(vr_db_transaction *tx,const char *sql,int n,const char *const p[],bool *out,vr_error *e){
    vr_db_result *r=NULL;bool ok=query(tx,sql,n,p,&r,e)&&vr_db_result_rows(r)==1&&
        (col(r,0,"t")||col(r,0,"f"));if(ok)*out=col(r,0,"t");vr_db_result_free(r);return ok;
}
static bool exact_file(const char *root,const char *key,const char *content){
    char *raw=NULL;size_t n=0;vr_error err;
    bool ok=vr_storage_read_file(root,key,1024U,&raw,&n,&err)&&n==strlen(content)&&!memcmp(raw,content,n);
    free(raw);return ok;
}
static void response(unsigned status,const char *detail,const char *body){
    if(body)printf("{\"status\":%u,\"body\":%s}\n",status,body);
    else printf("{\"status\":%u,\"body\":{\"detail\":\"%s\"}}\n",status,detail);
}
static void run(vr_db_pool *db,const char *root,const char *task){
    char video[128],subtitle[128],fingerprint[65],cookie_fp[65],*review=NULL,*result=NULL,*receipt=NULL;
    vr_error err;size_t review_n=0;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    unsigned status=500;const char *detail="internal server error";bool exists=false;
    /* Fixture-only credential binding uses known bytes and fixed rotated_at;
     * SQL checks original encrypted column equality without returning it. */
    unsigned char cookie_bytes[sizeof(COOKIE)+8U]={0};memcpy(cookie_bytes,COOKIE,sizeof(COOKIE)-1U);cookie_bytes[sizeof(cookie_bytes)-1U]=1U;
    if(!sha(cookie_bytes,sizeof(cookie_bytes),cookie_fp)||!sha((const unsigned char*)FINGERPRINT,sizeof(FINGERPRINT)-1U,fingerprint))goto done;
    snprintf(video,sizeof(video),"v2/render/%s/fixture.mp4",task);
    snprintf(subtitle,sizeof(subtitle),"v2/sub/%s/fixture.srt",task);
    if(!exact_file(root,subtitle,SRT)){status=501;detail="fixture subtitle proof unavailable";goto done;}
    if(vr_publish_review_read(db,root,task,&review,&review_n,&err)!=200||!review){status=501;detail="fixture review proof unavailable";goto done;}
    yyjson_doc *doc=yyjson_read(review,review_n,0),*expected=yyjson_read(REVIEW,sizeof(REVIEW)-1U,0);
    bool match=doc&&expected&&yyjson_equals(yyjson_doc_get_root(doc),yyjson_doc_get_root(expected));
    yyjson_doc_free(doc);yyjson_doc_free(expected);
    if(!match){status=501;detail="fixture review proof unavailable";goto done;}
    if(!vr_db_transaction_begin(db,&tx,&err)||!command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&err,false))goto done;
    const char *act[]={ACCOUNT,ENCODED,ROTATED};
    if(!query(tx,"SELECT 1 FROM accounts WHERE id=$1::uuid AND platform='bilibili' AND is_active AND secrets_encrypted=$2 AND rotated_at=$3::timestamptz FOR SHARE",3,act,&r,&err))goto done;
    if(vr_db_result_rows(r)!=1){status=501;detail="fixture account proof unavailable";goto done;}vr_db_result_free(r);r=NULL;
    const char *rules[]={RULES};
    if(!query(tx,"SELECT 1 FROM app_settings WHERE key='publish.review.settings' AND value_json=$1::jsonb FOR SHARE",1,rules,&r,&err))goto done;
    if(vr_db_result_rows(r)!=1){status=501;detail="fixture rule proof unavailable";goto done;}vr_db_result_free(r);r=NULL;
    const char *proof[]={task,META,fingerprint,REVIEW,subtitle};
    if(!query(tx,"SELECT upper(status::text),source_license::text FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' "
        "AND publish_meta_json=$2::jsonb AND publish_review_fingerprint=$3 AND publish_review_result=$4::jsonb "
        "AND publish_review_approved=true AND (SELECT storage_key FROM assets WHERE task_id=$1::uuid AND kind='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1)=$5 FOR UPDATE",5,proof,&r,&err))goto done;
    if(vr_db_result_rows(r)!=1){status=501;detail="fixture task or review proof unavailable";goto done;}
    if(col(r,1,"unknown")){status=409;detail="conflict: Bilibili publication requires a licensed source";goto done;}
    bool terminal=col(r,0,"CANCELED")||col(r,0,"PUBLISHED")||col(r,0,"PUBLISHING");
    vr_db_result_free(r);r=NULL;
    const char *p[]={task,ACCOUNT};
    if(!query(tx,"SELECT jsonb_build_object('job_id',id,'state',state::text,'aid',aid,'bvid',bvid,'response',"
      "CASE WHEN jsonb_typeof(response_json)='object' AND response_json<>'{}'::jsonb THEN response_json ELSE NULL END,'platform','bilibili')::text "
      "FROM publish_jobs WHERE task_id=$1::uuid AND platform='bilibili' AND (account_id=$2::uuid OR (account_id IS NULL AND bili_account_id=$2::uuid)) "
      "AND state::text IN ('published','submitting','submitted','unknown') ORDER BY updated_at DESC,created_at DESC,id DESC LIMIT 1",2,p,&r,&err))goto done;
    if(vr_db_result_rows(r)){
        const char *body=vr_db_result_value(r,0,0,NULL);if(!body||(receipt=strdup(body))==NULL)goto done;
        vr_db_result_free(r);r=NULL;status=200;goto commit;
    }
    vr_db_result_free(r);r=NULL;
    if(!boolean(tx,"SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid AND request_json->>'runtime'='rust-mixed-v1')",1,p,&exists,&err))goto done;
    if(exists){status=409;detail="conflict: task belongs to a native mixed publication batch";goto done;}
    if(terminal){status=409;detail="conflict: terminal or already publishing task cannot publish again";goto done;}
    if(!boolean(tx,"SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.task_id=$1::uuid AND j.stage='publish' "
        "AND j.state IN ('pending','running','awaiting','unknown','succeeded') AND (w.configuration->'bilibili_direct_v1' IS NULL OR (w.configuration->'bilibili_direct_v1'->>'account_id') IS NOT DISTINCT FROM $2::text))",2,p,&exists,&err))goto done;
    if(exists){status=409;detail="conflict: another Rust publisher already owns or completed this task";goto done;}
    if(!boolean(tx,"SELECT EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND state IN ('running','paused','unknown') AND "
        "(configuration->'bilibili_direct_v1' IS NULL OR (configuration->'bilibili_direct_v1'->>'account_id') IS NOT DISTINCT FROM $2::text))",2,p,&exists,&err))goto done;
    if(exists){status=409;detail="conflict: another workflow owns this task";goto done;}
    const char *asset[]={task,video};
    if(!boolean(tx,"SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='video_final' AND storage_key=$2)",2,asset,&exists,&err))goto done;
    if(!exists){status=409;detail="conflict: Bilibili video_final asset does not belong to the task";goto done;}
    if(!exact_file(root,video,VIDEO)){status=501;detail="fixture P1 file proof unavailable";goto done;}
    if(!boolean(tx,"SELECT EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid) OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND batch_id IS NULL)",1,p,&exists,&err))goto done;
    if(exists){status=409;detail="conflict: unbatched publication history requires reconciliation before a new target batch";goto done;}
    if(!boolean(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND platform='bilibili' AND (account_id=$2::uuid OR (account_id IS NULL AND bili_account_id=$2::uuid)))",2,p,&exists,&err))goto done;
    if(exists){status=409;detail="conflict: previous Bilibili receipt requires reconciliation";goto done;}
    if(!query(tx,"SELECT expected_targets::text FROM publish_batches WHERE task_id=$1::uuid",1,p,&r,&err))goto done;
    /* Only clean fixture or the exact one-target historical fence. Broader
     * multi-target history stays held rather than invent batch semantics. */
    if(vr_db_result_rows(r)){
        bool matching=false,other=false;
        for(size_t i=0;i<vr_db_result_rows(r);i++){
            size_t n=0;const char *s=vr_db_result_value(r,i,0,&n);
            yyjson_doc *d=s&&n<65536U?yyjson_read(s,n,0):NULL;
            yyjson_val *a=d?yyjson_doc_get_root(d):NULL;
            if(yyjson_is_arr(a)&&yyjson_arr_size(a)==0){}
            else if(yyjson_is_arr(a)&&yyjson_arr_size(a)==1){
                yyjson_val *v=yyjson_arr_get(a,0);
                if(yyjson_equals_str(yyjson_obj_get(v,"platform"),"bilibili")&&yyjson_equals_str(yyjson_obj_get(v,"account_id"),ACCOUNT)&&
                   yyjson_equals_str(yyjson_obj_get(v,"key"),"bilibili:" ACCOUNT))matching=true;
                else other=true;
            }else other=true;
            yyjson_doc_free(d);
        }
        if(matching){status=409;detail="conflict: previous Bilibili target batch requires reconciliation";goto done;}
        if(other){status=501;detail="fixture historical target shape held";goto done;}
    }
    vr_db_result_free(r);r=NULL;
    char batch[37],flow[37],job[37],stage[37],fence[37],generation[16];
    if(!uuid4(batch)||!uuid4(flow)||!uuid4(job)||!uuid4(stage)||!uuid4(fence))goto done;
    if(!query(tx,"SELECT COALESCE(MAX(generation),0)+1 FROM vr2_workflows WHERE task_id=$1::uuid",1,p,&r,&err))goto done;
    size_t gen_n=0;const char *gen=vr_db_result_value(r,0,0,&gen_n);
    if(!gen||!gen_n||gen_n>=sizeof(generation))goto done;
    memcpy(generation,gen,gen_n);generation[gen_n]=0;vr_db_result_free(r);r=NULL;
    const char *batch_p[]={batch,task,ACCOUNT,video,META};
    if(!command(tx,"INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json,outcomes_json,cleanup_delivery_version) "
        "VALUES($1::text::uuid,$2::text::uuid,'active',jsonb_build_array(jsonb_build_object('key','bilibili:'||$3::text,'platform','bilibili','account_id',$3::text)),"
        "jsonb_build_object('platforms',jsonb_build_array('bilibili'),'account_id',$3::text,'video_key',$4::text,'video_parts','[]'::jsonb,'cover_key',NULL,'meta',$5::jsonb,'typeid_mode','meta'),'{}'::jsonb,2)",5,batch_p,&err,true))goto done;
    const char *task_batch[]={task,batch};
    if(!command(tx,"UPDATE tasks SET active_publish_batch_id=$2::uuid WHERE id=$1::uuid",2,task_batch,&err,true))goto done;
    const char *flow_p[]={flow,task,generation,job,META,video,ACCOUNT,cookie_fp};
    if(!command(tx,"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES($1::text::uuid,$2::text::uuid,$3::int,'running','publish',"
       "jsonb_build_object('auto_publish',true,'auto_publish_platforms',jsonb_build_array('bilibili'),'bilibili_direct_v1',jsonb_build_object('publish_job_id',$4::text,'meta',$5::jsonb,"
       "'parts',jsonb_build_array(jsonb_build_object('key',$6::text,'title','','kind','video_final')),'cover_key',NULL,'typeid_mode','meta','account_id',$7::text,'cookie_fingerprint',$8::text)))",8,flow_p,&err,true))goto done;
    const char *stage_p[]={stage,flow,task,generation};
    if(!command(tx,"INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine) "
        "VALUES($1::text::uuid,$2::text::uuid,$3::text::uuid,'publish',$4::text::int,'vr2:'||$2::text||':publish:'||$4::text,'{}'::jsonb,1,'rust-v2')",4,stage_p,&err,true))goto done;
    const char *job_p[]={job,task,batch,ACCOUNT,META,video};
    if(!command(tx,"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,bili_account_id,meta_json,cover_key,state,operation_key,lease_owner,lease_until) "
        "VALUES($1::text::uuid,$2::text::uuid,$3::text::uuid,'bilibili',$4::text::uuid,$4::text::uuid,"
        "jsonb_build_object('meta',$5::jsonb,'video',jsonb_build_object('type','storage','key',$6::text),'video_parts','[]'::jsonb,'account_id',$4::text,'platform','bilibili','typeid_mode','meta'),"
        "NULL,'submitting','publish-job:'||$1::text,'rust-v2',now()+interval '48 hours')",6,job_p,&err,true))goto done;
    const char *fence_p[]={fence,job};
    if(!command(tx,"INSERT INTO operation_inbox(id,operation_key,status,request_json,lease_owner,lease_until,runtime_engine) "
        "VALUES($1::uuid,'publish-job:'||$2::text,'processing','{}'::jsonb,'rust-v2',now()+interval '48 hours','python')",2,fence_p,&err,true))goto done;
    if(!command(tx,"UPDATE tasks SET status='publishing'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid",1,p,&err,true))goto done;
    result=malloc(160U);if(!result)goto done;
    snprintf(result,160U,"{\"job_id\":\"%s\",\"state\":\"submitting\",\"aid\":null,\"bvid\":null,\"response\":null,\"platform\":\"bilibili\"}",job);
    status=200;
commit:
    if(!vr_db_transaction_commit(tx,&err)){status=500;detail="internal server error";}
    tx=NULL;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    response(status,detail,status==200?(receipt?receipt:result):NULL);
    free(review);free(result);free(receipt);vr_crypto_clear(cookie_bytes,sizeof(cookie_bytes));vr_crypto_clear(cookie_fp,sizeof(cookie_fp));
}
static bool hex32(const char *s){
    if(!s)return false;
    for(size_t i=0;i<32;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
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
        unsigned char c=(unsigned char)root[i];
        if(c=='/'){if(n+3U>=sizeof(path))return false;memcpy(path+n,"%2F",3);n+=3U;}
        else if((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'||c=='_'){if(n+1U>=sizeof(path))return false;path[n++]=(char)c;}
        else return false;
    }
    if(n+6U>=sizeof(path))return false;
    memcpy(path+n,"%2Fpg",6U);return !strcmp(p,path);
}
static bool fixture_root(const char *root){
    static const char prefix[]="/tmp/vr-pub-admit-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U))return false;
    const char *p=root+sizeof(prefix)-1U;
    size_t len=strlen(p);
    if(len<8U||len>32U)return false;
    for(size_t i=0;i<len;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",p[i]))return false;
    return true;
}
int main(int argc,char **argv){
    const char *url=getenv("VR_PUBLISH_FIXTURE_DATABASE_URL"),*root=getenv("VR_PUBLISH_FIXTURE_ROOT"),*marker=getenv("VR_PUBLISH_FIXTURE_MARKER");
    struct stat st;vr_db_pool *db=NULL;vr_db_result *r=NULL;vr_error err;unsigned char id[16];
    if(argc!=2||strlen(argv[1])!=36U||!vr_agent_uuid_parse(argv[1],36U,id)||!fixture_root(root)||
       lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&077U)||
       !marker||strlen(marker)!=32||!hex32(marker)||!exact_fixture_url(url,root)||!vr_db_pool_open(url,2,3,&db,&err))return 2;
    const char *p[]={marker};
    bool guard=vr_db_query_params(db,"SELECT 1 FROM manual_publish_admission_fixture WHERE marker=$1",1,p,&r,&err)&&vr_db_result_rows(r)==1;
    vr_db_result_free(r);
    if(!guard){vr_db_pool_close(db);return 2;}
    run(db,root,argv[1]);vr_db_pool_close(db);return 0;
}
