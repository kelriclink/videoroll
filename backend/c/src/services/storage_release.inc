/* Private transaction body shared by terminal reconciliation and the dormant
 * Cleanup stage. Call only after locking the task and workflow and proving
 * eligibility. This file contains no claim, commit or filesystem authority. */
#include "videoroll/storage.h"
#include "videoroll/terminal_native.h"
#include <signal.h>
#include <stdatomic.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static bool releasing(const atomic_bool *cancelled, const volatile sig_atomic_t *stop) {
    return (!cancelled || !atomic_load(cancelled)) && (!stop || !*stop);
}

static bool row_shape(vr_db_result *r,size_t n,size_t cols){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==n&&vr_db_result_columns(r)==cols;
}
static bool bit(vr_db_result *r,size_t c,bool *out){
    const char *v=vr_db_result_value(r,0,c,NULL);
    if(!v||(strcmp(v,"t")&&strcmp(v,"f")))return false;
    *out=*v=='t';return true;
}
static bool scalar(vr_db_transaction *tx,const char *sql,int n,const char *const p[],bool *out,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&row_shape(r,1,1)&&bit(r,0,out);
    vr_db_result_free(r);return ok;
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const p[],unsigned long *count,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&vr_db_result_affected_rows(r,count);
    vr_db_result_free(r);return ok;
}
static bool changed(vr_db_transaction *tx,const char *sql,int n,const char *const p[],unsigned long expected,vr_error *e){
    unsigned long c=0;return command(tx,sql,n,p,&c,e)&&c==expected;
}

static const char guarded_sql[]=
    "SELECT EXISTS(SELECT 1 FROM tasks t WHERE t.id=$1::uuid AND (t.status::text IN ('published','failed')"
    " OR ($3::boolean AND t.status::text='canceled' AND t.stopped_status IS NULL)))"
    " AND NOT EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND stage<>'cleanup' AND state IN ('pending','running','awaiting','unknown'))"
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND id<>$2::uuid AND state IN ('running','paused','unknown'))"
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=$1::uuid"
    " AND w.generation=(SELECT MAX(generation) FROM vr2_workflows WHERE task_id=$1::uuid)"
    " AND w.state<>'canceled' AND jsonb_typeof(w.configuration->'post_publish_p2')='string'"
    " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends p WHERE p.publish_job_id::text=w.configuration->>'post_publish_p2' AND p.state='published'))"
    " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends p WHERE p.task_id=$1::uuid AND p.state<>'published')"
    " AND NOT EXISTS(SELECT 1 FROM vr2_social_publish_intents s WHERE s.task_id=$1::uuid AND s.state<>'published')"
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=$1::uuid AND"
    " (j.state::text IN ('submitting','unknown') OR (j.state::text='submitted' AND j.response_json->>'runtime'='rust'"
    " AND j.response_json->>'receipt_verified'='false' AND NULLIF(j.external_id,'') IS NULL AND NULLIF(j.external_url,'') IS NULL)))"
    " AND NOT EXISTS(SELECT 1 FROM dubbing_jobs d WHERE d.task_id=$1::uuid AND"
    " (d.status IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')"
    " OR (d.status IN ('paused','preview_ready','needs_review') AND d.updated_at>now()-interval '7 days')))";

/* Rust current_batches: validate ALL nonempty historical target arrays;
 * newest batch covering every not-yet-seen target is current. Empty arrays
 * ignored; typed string account defaults to default, optional key matches. */
static const char batches_sql[]=
    "WITH batches AS MATERIALIZED (SELECT id,state,expected_targets,finished_at,created_at"
    " FROM publish_batches WHERE task_id=$1::uuid ORDER BY created_at DESC,id DESC LIMIT 4097),"
    " safe AS MATERIALIZED (SELECT *,CASE WHEN jsonb_typeof(expected_targets)='array'"
    " AND octet_length(expected_targets::text)<=262144 THEN expected_targets ELSE '[]'::jsonb END AS arr"
    " FROM batches),"
    " targets AS MATERIALIZED (SELECT b.id,b.state,b.finished_at,b.created_at,"
    " CASE WHEN jsonb_typeof(t.v->'platform')='string' THEN t.v->>'platform' ELSE '' END COLLATE \"C\" AS platform,"
    " CASE WHEN jsonb_typeof(t.v->'account_id')='string' AND t.v->>'account_id'<>'' THEN t.v->>'account_id' ELSE 'default' END COLLATE \"C\" AS account,"
    " CASE WHEN jsonb_typeof(t.v->'key')='string' THEN t.v->>'key' ELSE '' END AS key"
    " FROM safe b CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN jsonb_array_length(b.arr)<=64 THEN b.arr ELSE '[]'::jsonb END) t(v)),"
    " latest AS (SELECT DISTINCT ON (platform,account) id,state,finished_at FROM targets ORDER BY platform,account,created_at DESC,id DESC)"
    " SELECT (SELECT count(*) FROM batches)<=4096"
    " AND NOT EXISTS(SELECT 1 FROM safe WHERE jsonb_typeof(expected_targets) IS DISTINCT FROM 'array'"
    " OR octet_length(expected_targets::text)>262144 OR jsonb_array_length(arr)>64)"
    " AND NOT EXISTS(SELECT 1 FROM targets WHERE platform NOT IN ('bilibili','douyin','xiaohongshu','kuaishou')"
    " OR octet_length(account)>1024 OR (key<>'' AND key<>platform||':'||account))"
    " AND NOT EXISTS(SELECT 1 FROM targets GROUP BY id,platform,account HAVING count(*)>1)"
    " AND NOT EXISTS(SELECT 1 FROM latest WHERE state<>'succeeded' OR finished_at IS NULL"
    " OR NOT isfinite(finished_at) OR finished_at>clock_timestamp()-interval '24 hours')";

/* Original-layout writer naming. Conservative canonical UUID/ASCII suffix
 * only; unknown original key stays retained, never gives unlink authority. */
static bool original_name(const char *task,const char *key,const char **kind,char digest[17]){
    const char *slash=strchr(key,'/');if(!slash)return false;
    const char *p=slash+1;if(strlen(p)<38||memcmp(p,task,36)||p[36]!='/')return false;
    const char *name=p+37;if(!*name||strchr(name,'/'))return false;
    size_t category=(size_t)(slash-key),n=strlen(name);
    const char *prefix=NULL,*suffix=NULL;
    if(category==4&&!memcmp(key,"work",4)){*kind="audio_wav";prefix="audio_";suffix=".wav";}
    else if(category==3&&!memcmp(key,"raw",3)){
        if(!strncmp(name,"video_",6)){*kind="video_raw";prefix="video_";suffix=strrchr(name,'.');if(!suffix)return false;}
        else {*kind="metadata_json";prefix="metadata_";suffix=".json";}
    } else if(category==3&&!memcmp(key,"sub",3)){
        if(n>=4&&!strcmp(name+n-4,".srt")){*kind="subtitle_srt";prefix="subtitle_zh_";suffix=".srt";}
        else if(n>=4&&!strcmp(name+n-4,".ass")){*kind="subtitle_ass";prefix="subtitle_zh_";suffix=".ass";}
        else {*kind="segments_json";prefix=!strncmp(name,"subtitle_segments_",18)?"subtitle_segments_":"segments_";suffix=".json";}
    } else if(category==5&&!memcmp(key,"final",5)){*kind="cover_image";prefix="cover_youtube_";suffix=".jpg";}
    else return false;
    size_t a=strlen(prefix),b=strlen(suffix);
    if(n!=a+29+b||memcmp(name,prefix,a)||strcmp(name+n-b,suffix)||name[a+16]!='_')return false;
    for(size_t i=0;i<29;i++)if(i!=16&&!strchr("0123456789abcdefABCDEF",name[a+i]))return false;
    memcpy(digest,name+a,16);digest[16]='\0';return true;
}
static bool owned(vr_db_transaction *tx,const char *task,const char *key,bool *allow,vr_error *e){
    *allow=false;size_t n=strlen(key);
    if(!vr_storage_key_valid(key,n))return true;
    if(n>=3&&!memcmp(key,"v2/",3)){
        char owner[37];*allow=vr_terminal_native_key_task(key,n,owner)&&!strcmp(task,owner);return true;
    }
    const char *kind=NULL;char digest[17];
    if(!original_name(task,key,&kind,digest))return true;
    return scalar(tx,
        "SELECT EXISTS(SELECT 1 FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key"
        " JOIN tasks t ON t.id=a.task_id WHERE a.task_id=$1::uuid AND a.storage_key=$2 AND a.kind::text=$3"
        " AND t.runtime_owner='rust' AND o.state IN ('live','deleting') AND a.sha256=o.checksum_sha256"
        " AND length(a.sha256)=64 AND left(a.sha256,16)=$4 AND a.size_bytes=o.size_bytes AND a.size_bytes>0"
        " AND NOT EXISTS(SELECT 1 FROM assets other WHERE other.storage_key=$2 AND other.task_id<>$1::uuid)"
        " AND NOT EXISTS(SELECT 1 FROM subtitles other WHERE other.storage_key=$2 AND other.task_id<>$1::uuid))",
        4,(const char *const[]){task,key,kind,digest},allow,e);
}
static bool schedule(vr_db_transaction *tx,const char *task,const char *workflow,int64_t grace,
    bool allow_canceled,const atomic_bool *cancelled,const volatile sig_atomic_t *stop,
    uint64_t *released,uint64_t *retained,vr_error *e){
    vr_db_result *r=NULL,*refs=NULL;bool ok=false,allow=false;
    char seconds[32];snprintf(seconds,sizeof(seconds),"%" PRId64,grace);
    const char *guard[]={task,workflow,allow_canceled?"true":"false"};
    if(!scalar(tx,guarded_sql,3,guard,&allow,e)||!allow)goto done;
    bool published=false;
    if(!scalar(tx,"SELECT status::text='published' FROM tasks WHERE id=$1::uuid",1,&(const char *){task},&published,e))goto done;
    if(published&&(!scalar(tx,batches_sql,1,&(const char *){task},&allow,e)||!allow))goto done;
    if(!vr_db_transaction_query(tx,
        "SELECT storage_key FROM storage_object_refs WHERE (owner_type='workflow' AND owner_id=$1::uuid)"
        " OR (owner_type='task' AND owner_id=$2::uuid) ORDER BY storage_key COLLATE \"C\",owner_type,owner_id,role LIMIT 4097 FOR UPDATE",
        2,(const char *const[]){workflow,task},&refs,e)||
        vr_db_result_type(refs)!=VR_DB_RESULT_ROWS||vr_db_result_columns(refs)!=1||vr_db_result_rows(refs)>4096)goto done;
    size_t len=vr_db_result_rows(refs);
    for(size_t i=0;i<len;){
        if(!releasing(cancelled,stop))goto done;
        const char *key=vr_db_result_value(refs,i,0,NULL);if(!key)goto done;
        size_t j=i+1;for(;j<len;j++){const char *next=vr_db_result_value(refs,j,0,NULL);if(!next)goto done;if(strcmp(key,next))break;}
        if(!owned(tx,task,key,&allow,e))goto done;
        if(!allow){++*retained;i=j;continue;}
        /* Pin existing object row against competing collector before removing
         * owner references. Only live objects get retain_until extended. */
        if(!vr_db_transaction_query(tx,"SELECT state FROM storage_objects WHERE storage_key=$1 FOR UPDATE",1,&key,&r,e)||
           !row_shape(r,1,1))goto done;
        const char *state=vr_db_result_value(r,0,0,NULL);if(!state||strcmp(state,"live"))goto done;
        vr_db_result_free(r);r=NULL;
        /* The earlier classification was discovery only. Re-evaluate the
         * immutable writer ledger under the exact object lock; a stale
         * proof aborts the whole release, not just this object's update. */
        if(!owned(tx,task,key,&allow,e)||!allow)goto done;
        if(!changed(tx,
            "DELETE FROM storage_object_refs WHERE storage_key=$3 AND ((owner_type='workflow' AND owner_id=$1::uuid)"
            " OR (owner_type='task' AND owner_id=$2::uuid))",
            3,(const char *const[]){workflow,task,key},(unsigned long)(j-i),e)||
           !changed(tx,"UPDATE storage_objects SET retain_until=GREATEST(retain_until,now()+($1::bigint*interval '1 second'),manual_hold_until),"
             "updated_at=now() WHERE storage_key=$2 AND state='live'",2,(const char *const[]){seconds,key},1,e))goto done;
        if(!scalar(tx,"SELECT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$1 AND state='live'"
            " AND retain_until>=now()+($4::bigint*interval '1 second') AND (manual_hold_until IS NULL OR retain_until>=manual_hold_until))"
            " AND NOT EXISTS(SELECT 1 FROM storage_object_refs WHERE storage_key=$1 AND"
            " ((owner_type='workflow' AND owner_id=$2::uuid) OR (owner_type='task' AND owner_id=$3::uuid)))",
            4,(const char *const[]){key,workflow,task,seconds},&allow,e)||!allow)goto done;
        *released+=(uint64_t)(j-i);i=j;
    }
    static const char *const categories[]={"raw","sub","render","dubbing"};
    for(size_t i=0;i<4;i++){
        char key[80];snprintf(key,sizeof(key),"v2/%s/%s",categories[i],task);
        if(!releasing(cancelled,stop)||!changed(tx,
            "INSERT INTO storage_workdirs(path_key,task_id,workflow_id,due_at) VALUES($1,$2::uuid,$3::uuid,now()+($4::bigint*interval '1 second'))"
            " ON CONFLICT(path_key) DO UPDATE SET due_at=GREATEST(storage_workdirs.due_at,EXCLUDED.due_at),state='retained',lease_until=NULL,"
            " workflow_id=EXCLUDED.workflow_id,updated_at=now() WHERE storage_workdirs.task_id=EXCLUDED.task_id AND storage_workdirs.state<>'deleting'",
            4,(const char *const[]){key,task,workflow,seconds},1,e))goto done;
        if(!scalar(tx,"SELECT EXISTS(SELECT 1 FROM storage_workdirs WHERE path_key=$1 AND task_id=$2::uuid"
            " AND workflow_id=$3::uuid AND state='retained' AND lease_until IS NULL AND due_at>=now()+($4::bigint*interval '1 second'))",
            4,(const char *const[]){key,task,workflow,seconds},&allow,e)||!allow)goto done;
    }
    char removed[32],kept[32];snprintf(removed,sizeof(removed),"%" PRIu64,*released);snprintf(kept,sizeof(kept),"%" PRIu64,*retained);
    if(!changed(tx,"INSERT INTO workflow_events(id,workflow_id,kind,details) VALUES(gen_random_uuid(),$1::uuid,'storage.cleanup_scheduled',"
        "jsonb_build_object('task_id',$2::uuid,'grace_seconds',$3::bigint,'released_refs',$4::bigint,'unverified_keys_retained',$5::bigint))",
        5,(const char *const[]){workflow,task,seconds,removed,kept},1,e))goto done;
    ok=true;
done:
    vr_db_result_free(r);vr_db_result_free(refs);return ok;
}
