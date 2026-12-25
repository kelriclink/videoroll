#define _POSIX_C_SOURCE 200809L
#include "videoroll/download_recovery.h"
#include "videoroll/json.h"
#include "videoroll/storage.h"
#include "videoroll/task_publish_reconcile.h"
#include "videoroll/youtube_sources.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Port of Rust scheduler::recover_missing_download. Does not execute a download;
 * it only admits a proven, download-only generation for the existing worker. */
static bool query(vr_db_transaction *tx, const char *sql, int count,
                  const char *const params[], size_t columns,
                  vr_db_result **row, vr_error *error) {
    if (!vr_db_transaction_query(tx, sql, count, params, row, error)) return false;
    if (vr_db_result_type(*row) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(*row) > 1U || vr_db_result_columns(*row) != columns) {
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid source recovery query result");
        return false;
    }
    return true;
}
static bool flag(vr_db_transaction *tx, const char *sql, const char *parameter,
                 bool *value, vr_error *error) {
    vr_db_result *row = NULL;
    const char *cell;
    bool okay = query(tx, sql, 1, (const char *const[]){parameter}, 1U, &row, error);
    cell = okay && vr_db_result_rows(row) == 1U
        ? vr_db_result_value(row, 0U, 0U, NULL) : NULL;
    if (cell == NULL || (strcmp(cell, "t") != 0 && strcmp(cell, "f") != 0)) {
        if (okay) vr_error_set(error, VR_ERROR_INTERNAL, "invalid source recovery flag");
        okay = false;
    } else {
        *value = strcmp(cell, "t") == 0;
    }
    vr_db_result_free(row);
    return okay;
}

/* Full serde Value qualification before any selected-field decisions.
 * The original SQLx reads config/result as Value, even unused properties.
 * Bound transfer in PG, conservative depth/number fringe holds; known
 * impossible finite JSON magnitude is a typed decode failure. */
#define RECOVERY_VALUE_STATE(v) \
    "CASE WHEN octet_length(" v "::text)>2097152 THEN 'held'" \
    " WHEN jsonb_path_exists(" v ",'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') THEN 'held'" \
    " WHEN jsonb_path_exists(" v ",'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 'invalid'" \
    " WHEN jsonb_path_exists(" v ",'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'held' ELSE 'ok' END"
static bool decode_state(const char *state,vr_error *error){
    if(state&&!strcmp(state,"ok"))return true;
    vr_error_set(error,state&&!strcmp(state,"held")?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,
        "source recovery typed JSON/asset decode outside qualified bounds");return false;
}
static bool cell_copy(vr_db_result *r,size_t col,char *out,size_t cap){
    size_t n=0;const char *s=vr_db_result_value(r,0U,col,&n);
    if(!s||n>=cap||memchr(s,0,n))return false;
    memcpy(out,s,n);out[n]=0;return true;
}
static bool i64_parse(const char *s,int64_t *out){
    if(!s||!s[0])return false;
    errno=0;char *end=NULL;intmax_t n=strtoimax(s,&end,10);
    if(errno||!end||*end||n<INT64_MIN||n>INT64_MAX)return false;
    *out=(int64_t)n;return true;
}
static bool hex_lower(char *s){
    if(strlen(s)!=64U)return false;
    for(size_t i=0;i<64U;i++){
        unsigned char c=(unsigned char)s[i];
        if(c>='A'&&c<='F')s[i]=(char)(c+('a'-'A'));
        else if(!((c>='a'&&c<='f')||(c>='0'&&c<='9')))return false;
    }
    return true;
}
static bool required_row(vr_db_transaction *tx,const char *sql,int count,const char *const values[],vr_error *e){
    vr_db_result *r=NULL;unsigned long affected=0;
    bool ok=vr_db_transaction_query(tx,sql,count,values,&r,e)&&vr_db_result_affected_rows(r,&affected)&&affected==1UL;
    vr_db_result_free(r);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"source recovery required ledger row not written");
    return ok;
}
static bool build_proof(const char *asset,const char *key,const char *sha,int64_t size,const char *video,char **out,vr_error *e){
    vr_json_document *doc=NULL;size_t length=0;
    bool ok=vr_json_parse("{}",2U,2U,&doc,e)&&vr_json_object_set_string(doc,"asset_id",asset,strlen(asset),e)&&
        vr_json_object_set_string(doc,"storage_key",key,strlen(key),e)&&vr_json_object_set_string(doc,"sha256",sha,strlen(sha),e)&&
        vr_json_object_set_i64(doc,"size_bytes",size,e)&&vr_json_object_set_string(doc,"video_id",video,strlen(video),e)&&
        vr_json_write(doc,out,&length,e);
    vr_json_document_free(doc);return ok;
}
/* Sequential Rust scheduler::insert_job order. Strict row and final receipt
 * checks are conservative rollback holds for suppressed trigger/conflict
 * branches: never claim queued recovery without exact durable job/evidence.
 * Caller owns tx and must rollback on any false (including earlier writes).
 */
static bool admit_recovery(vr_db_transaction *tx,const char *task,const char *url,const char *license,
    const char *receipt,const char *receipt_digest,const char *asset,const char *key,const char *sha,
    const char *proof,int64_t size,bool live_object,vr_error *e){
    static const char generation_sql[]="SELECT (COALESCE(MAX(generation),0)+1)::text FROM vr2_workflows WHERE task_id=$1::uuid";
    static const char flow_insert[]="INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::integer,'running','download',jsonb_build_object('source_recovery',$3::jsonb,"
        "'auto_publish',false,'auto_publish_platforms','[]'::jsonb,'auto_dub_p2',false)) RETURNING id::text";
    static const char flow_check[]="SELECT (COALESCE(configuration->'manual_download_only'='true'::jsonb,false)"
        " AND NOT COALESCE(configuration->'manual_download_enqueued'='true'::jsonb,false))"
        " FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer"
        " AND state='running' AND current_stage='download' AND configuration->'source_recovery'=$4::jsonb"
        " AND configuration->'auto_publish'='false'::jsonb AND configuration->'auto_publish_platforms'='[]'::jsonb"
        " AND configuration->'auto_dub_p2'='false'::jsonb"
        " AND configuration-ARRAY['source_recovery','auto_publish','auto_publish_platforms','auto_dub_p2',"
        "'manual_download_only','manual_download_enqueued']::text[]='{}'::jsonb"
        " AND COALESCE(jsonb_typeof(configuration->'manual_download_only') IN ('boolean','null'),true)"
        " AND COALESCE(jsonb_typeof(configuration->'manual_download_enqueued') IN ('boolean','null'),true)";
    static const char job_insert[]="INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'download',$3::integer,'vr2:'||$1::uuid::text||':download:'||$3::integer::text,"
        "'{}'::jsonb,$4::integer,'rust-v2') ON CONFLICT(operation_key) DO NOTHING RETURNING id::text";
    static const char pin_insert[]="INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'workflow',$2::uuid,'video_raw') ON CONFLICT DO NOTHING";
    static const char update_task[]="UPDATE tasks SET status='created'::task_status,error_code=NULL,error_message=NULL,updated_at=now()"
        " WHERE id=$1::uuid";
    static const char event_insert[]="INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,NULL,'workflow.source_recovery_started',"
        " jsonb_build_object('previous_download_job',$2::uuid,'asset_id',$3::uuid,'generation',$4::integer)) RETURNING id::text";
    /* Read actual rows after every statement/trigger, not merely CTE's
     * workflow RETURNING; also pin prior immutable receipt and raw proof
     * under scheduler task/flow/raw/object/workdir locks. No new work run. */
    static const char verify[]=
        "SELECT EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=$2::uuid AND w.task_id=$1::uuid AND w.generation=$3::integer"
        " AND w.state='running' AND w.current_stage='download' AND w.configuration->'source_recovery'=$4::jsonb"
        " AND w.configuration->'auto_publish'='false'::jsonb AND w.configuration->'auto_publish_platforms'='[]'::jsonb"
        " AND w.configuration->'auto_dub_p2'='false'::jsonb"
        " AND w.configuration-ARRAY['source_recovery','auto_publish','auto_publish_platforms','auto_dub_p2',"
        "'manual_download_only','manual_download_enqueued']::text[]='{}'::jsonb"
        " AND COALESCE(jsonb_typeof(w.configuration->'manual_download_only') IN ('boolean','null'),true)"
        " AND COALESCE(jsonb_typeof(w.configuration->'manual_download_enqueued') IN ('boolean','null'),true)"
        " AND (CASE WHEN"
        " COALESCE(w.configuration->'manual_download_only'='true'::jsonb,false)"
        " AND NOT COALESCE(w.configuration->'manual_download_enqueued'='true'::jsonb,false) THEN 1 ELSE 4 END)=$5::integer)"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND generation>$3::integer)"
        " AND EXISTS(SELECT 1 FROM operation_inbox j WHERE j.id=$6::uuid AND j.workflow_id=$2::uuid AND j.task_id=$1::uuid"
        " AND j.stage='download' AND j.generation=$3::integer AND j.operation_key='vr2:'||$2::uuid::text||':download:'||$3::integer::text"
        " AND j.request_json='{}'::jsonb AND j.max_attempts=$5::integer AND j.runtime_engine='rust-v2' AND j.status='pending'"
        " AND j.attempt_count=0 AND j.lease_owner IS NULL AND j.lease_token IS NULL AND j.lease_until IS NULL"
        " AND j.result_json IS NULL AND j.external_ticket IS NULL AND j.started_at IS NULL AND j.finished_at IS NULL AND j.completed_at IS NULL)"
        " AND NOT EXISTS(SELECT 1 FROM operation_inbox WHERE workflow_id=$2::uuid AND id<>$6::uuid)"
        " AND EXISTS(SELECT 1 FROM workflow_events WHERE id=$7::uuid AND workflow_id=$2::uuid AND job_id IS NULL"
        " AND kind='workflow.source_recovery_started' AND details=jsonb_build_object("
        " 'previous_download_job',$8::uuid,'asset_id',$9::uuid,'generation',$3::integer))"
        " AND EXISTS(SELECT 1 FROM tasks t WHERE id=$1::uuid AND runtime_owner='rust' AND source_type::text='youtube'"
        " AND source_url=$10::text AND source_license::text=$11::text AND status::text='created' AND error_code IS NULL AND error_message IS NULL"
        " AND to_jsonb(t)->>'lock_owner' IS NULL AND to_jsonb(t)->>'lock_until' IS NULL)"
        " AND COALESCE((SELECT state='live' FROM storage_objects WHERE storage_key=$12::text),false)=$13::boolean"
        " AND NOT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$12::text AND state='deleting')"
        " AND NOT EXISTS(SELECT 1 FROM storage_workdirs WHERE path_key='v2/raw/'||$1::uuid::text AND state='deleting')"
        " AND (EXISTS(SELECT 1 FROM storage_object_refs WHERE storage_key=$12::text AND owner_type='workflow'"
        " AND owner_id=$2::uuid AND role='video_raw'))=$13::boolean"
        " AND EXISTS(SELECT 1 FROM assets a WHERE a.id=$9::uuid AND a.task_id=$1::uuid AND a.kind::text='video_raw'"
        " AND a.storage_key=$12::text AND a.sha256 ~ '^[0-9A-Fa-f]{64}$' AND lower(a.sha256)=$14::text AND a.size_bytes=$15::bigint"
        " AND isfinite(a.created_at) AND EXTRACT(YEAR FROM a.created_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999"
        " AND a.id=(SELECT id FROM assets WHERE task_id=$1::uuid AND kind::text='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1))"
        " AND EXISTS(SELECT 1 FROM vr2_jobs r WHERE r.id=$8::uuid AND r.task_id=$1::uuid AND r.stage='download'"
        " AND r.state='succeeded' AND r.id=(SELECT id FROM vr2_jobs WHERE task_id=$1::uuid AND stage='download'"
        " AND generation<$3::integer ORDER BY generation DESC,created_at DESC,id DESC LIMIT 1)"
        " AND CASE WHEN r.result IS NOT NULL AND octet_length(r.result::text)<=2097152"
        " THEN encode(sha256(convert_to(r.result::text,'UTF8')),'hex')=$16::text ELSE false END)";
    vr_db_result *r=NULL;bool ok=false;
    char gen[16],flow[37],job[37],event[37],size_text[32];
    int64_t generation=0;const char *attempts="4";
    if(!query(tx,generation_sql,1,(const char *const[]){task},1U,&r,e)||vr_db_result_rows(r)!=1U||
       !cell_copy(r,0U,gen,sizeof(gen))||!i64_parse(gen,&generation)||generation<=0||generation>INT32_MAX)goto bad;
    vr_db_result_free(r);r=NULL;
    if(!query(tx,flow_insert,3,(const char *const[]){task,gen,proof},1U,&r,e)||vr_db_result_rows(r)!=1U||
       !cell_copy(r,0U,flow,sizeof(flow))||strlen(flow)!=36U)goto bad;
    vr_db_result_free(r);r=NULL;
    /* Rust reads the actual inserted configuration for download attempts;
     * a suppressed/mutated flow must never make a queued receipt. */
    if(!query(tx,flow_check,4,(const char *const[]){flow,task,gen,proof},1U,&r,e)||vr_db_result_rows(r)!=1U)goto bad;
    const char *manual=vr_db_result_value(r,0U,0U,NULL);
    if(!manual||(strcmp(manual,"t")&&strcmp(manual,"f")))goto bad;
    if(!strcmp(manual,"t"))attempts="1";
    vr_db_result_free(r);r=NULL;
    if(!query(tx,job_insert,4,(const char *const[]){flow,task,gen,attempts},1U,&r,e)||vr_db_result_rows(r)!=1U||
       !cell_copy(r,0U,job,sizeof(job))||strlen(job)!=36U)goto bad;
    vr_db_result_free(r);r=NULL;
    if(live_object&&!required_row(tx,pin_insert,2,(const char *const[]){key,flow},e))goto done;
    if(!required_row(tx,update_task,1,(const char *const[]){task},e))goto done;
    if(!query(tx,event_insert,4,(const char *const[]){flow,receipt,asset,gen},1U,&r,e)||vr_db_result_rows(r)!=1U||
       !cell_copy(r,0U,event,sizeof(event))||strlen(event)!=36U)goto bad;
    vr_db_result_free(r);r=NULL;
    (void)snprintf(size_text,sizeof(size_text),"%" PRId64,size);
    if(!query(tx,verify,16,(const char *const[]){task,flow,gen,proof,attempts,job,event,receipt,asset,url,license,key,
        live_object?"true":"false",sha,size_text,receipt_digest},1U,&r,e)||vr_db_result_rows(r)!=1U)goto bad;
    const char *verified=vr_db_result_value(r,0U,0U,NULL);
    if(!verified||strcmp(verified,"t"))goto bad;
    ok=true;goto done;
bad:
    if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"source recovery strict ledger receipt missing");
done:
    vr_db_result_free(r);return ok;
}

bool vr_download_recover_missing(vr_db_transaction *tx,
                                 const char *storage_root, const char *task_id,
                                 bool *queued, vr_error *error) {
    static const char locked_task[] =
        "SELECT id::text,CASE WHEN octet_length(source_url)<=4096 THEN source_url END,source_license::text,"
        " COALESCE(octet_length(source_url)>4096,false) FROM tasks t WHERE id=$1::uuid AND runtime_owner='rust'"
        " AND source_type::text='youtube' AND status::text NOT IN ('published','publishing','canceled')"
        " AND source_license::text<>'unknown'"
        " AND to_jsonb(t)->>'lock_owner' IS NULL AND to_jsonb(t)->>'lock_until' IS NULL FOR UPDATE";
    static const char latest_flow[] =
        "SELECT id::text,state,(jsonb_typeof(configuration)='object' AND configuration ? 'source_recovery'),"
        " CASE WHEN configuration IS NULL THEN 'invalid' ELSE " RECOVERY_VALUE_STATE("configuration") " END"
        " FROM vr2_workflows WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1 FOR UPDATE";
    static const char active_recovery[] =
        "SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='download'"
        " AND state IN ('pending','running'))";
    static const char recovery_fence[] =
        "SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid)"
        " OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid)"
        " OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND stage IN ('publish','sau_publish')"
        " AND NOT (state='succeeded' AND COALESCE(result->>'skipped','')<>''))"
        " OR EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='youtube-download:'||$1::uuid::text"
        " AND (status NOT IN ('completed','succeeded','failed','canceled') OR lease_owner IS NOT NULL OR lease_until IS NOT NULL))"
        " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid)"
        " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid)";
    /* One immutable receipt snapshot before raw asset lookup, matching
     * Rust result decode and presence/type-based Option predicates. */
    static const char receipt_query[] =
        "WITH latest AS (SELECT id,state,result FROM vr2_jobs WHERE task_id=$1::uuid AND stage='download'"
        " ORDER BY generation DESC,created_at DESC,id DESC LIMIT 1),"
        " qualified AS (SELECT *,CASE WHEN state<>'succeeded' THEN 'ignored' WHEN result IS NULL THEN 'ok' ELSE "
        RECOVERY_VALUE_STATE("result") " END AS decode FROM latest)"
        " SELECT id::text,state,decode,"
        " CASE WHEN decode='ok' AND jsonb_typeof(result->'storage_key')='string' AND octet_length(result->>'storage_key')<=1024 THEN result->>'storage_key' END,"
        " COALESCE(decode='ok' AND jsonb_typeof(result->'sha256')='string',false),"
        " CASE WHEN decode='ok' AND jsonb_typeof(result->'sha256')='string' AND octet_length(result->>'sha256')<=64 THEN result->>'sha256' END,"
        " CASE WHEN decode='ok' AND jsonb_typeof(result->'size_bytes')='number' AND (result->>'size_bytes') ~ '^-?[0-9]+$'"
        " THEN CASE WHEN (result->>'size_bytes')::numeric BETWEEN -9223372036854775808::numeric AND 9223372036854775807::numeric"
        " THEN result->>'size_bytes' END END,"
        " CASE WHEN decode='ok' AND result IS NOT NULL THEN encode(sha256(convert_to(result::text,'UTF8')),'hex') END FROM qualified";
    static const char raw_query[]=
        "SELECT id::text,CASE WHEN octet_length(storage_key)<=1024 THEN storage_key END,"
        " CASE WHEN octet_length(sha256)=64 THEN sha256 END,size_bytes::text,"
        " CASE WHEN id IS NULL OR task_id IS NULL OR storage_key IS NULL OR created_at IS NULL THEN 'invalid'"
        " WHEN NOT isfinite(created_at) OR EXTRACT(YEAR FROM created_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 'held'"
        " ELSE 'ok' END FROM assets WHERE task_id=$1::uuid AND kind::text='video_raw'"
        " ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE";
    static const char object_lock[] =
        "SELECT state FROM storage_objects WHERE storage_key=$1 FOR UPDATE";
    static const char workdir_lock[] =
        "SELECT state FROM storage_workdirs WHERE path_key='v2/raw/'||$1::uuid::text FOR UPDATE";
    vr_db_result *row=NULL;
    bool blocked=false,live_object=false,deleting_object=false,okay=false,receipt_key_present=false,receipt_sha_present=false,
         receipt_sha_read=false,receipt_size_present=false,receipt_digest_present=false;
    const char *value;
    char video_id[12],blockers[1024],task[37],url[4097],license[32],receipt[37],receipt_key[1025],receipt_sha[65],
        receipt_digest[65],asset[37],key[1025],sha[65],prefix[64];
    char *proof=NULL;int64_t receipt_size=0,size=0;
    if(tx==NULL||storage_root==NULL||task_id==NULL||queued==NULL||error==NULL){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid recovery admission");return false;
    }
    *queued=false;vr_error_clear(error);
    if(!query(tx,locked_task,1,(const char *const[]){task_id},4U,&row,error))goto done;
    if(!vr_db_result_rows(row))goto refuse;
    if(!cell_copy(row,0U,task,sizeof(task))||strlen(task)!=36U||!cell_copy(row,2U,license,sizeof(license)))goto invalid;
    value=vr_db_result_value(row,0U,3U,NULL);
    if(!value||(strcmp(value,"t")&&strcmp(value,"f")))goto invalid;
    if(!strcmp(value,"t")){vr_error_set(error,VR_ERROR_UNAVAILABLE,"source recovery URL outside qualified bound");goto done;}
    if(!cell_copy(row,1U,url,sizeof(url))||!vr_youtube_video_id_from_url(url,video_id,error))goto refuse;
    vr_db_result_free(row);row=NULL;
    if(!query(tx,latest_flow,1,(const char *const[]){task},4U,&row,error))goto done;
    if(!vr_db_result_rows(row))goto refuse;
    if(!decode_state(vr_db_result_value(row,0U,3U,NULL),error))goto done;
    const char *flow_id=vr_db_result_value(row,0U,0U,NULL),*state=vr_db_result_value(row,0U,1U,NULL),
        *is_recovery=vr_db_result_value(row,0U,2U,NULL);
    if(!flow_id||!state||!is_recovery||(strcmp(is_recovery,"t")&&strcmp(is_recovery,"f")))goto invalid;
    if(!strcmp(state,"running")&&!strcmp(is_recovery,"t")){
        okay=flag(tx,active_recovery,flow_id,queued,error);goto done;
    }
    if(strcmp(state,"succeeded")&&strcmp(state,"failed")&&strcmp(state,"canceled"))goto refuse;
    vr_db_result_free(row);row=NULL;
    if(!vr_task_ownership_blockers(tx,task,blockers,sizeof(blockers),error))goto done;
    if(blockers[0])goto refuse;
    if(!vr_task_publication_cleanup_blocked(tx,task,&blocked,error))goto done;
    if(blocked)goto refuse;
    if(!flag(tx,recovery_fence,task,&blocked,error))goto done;
    if(blocked)goto refuse;

    if(!query(tx,receipt_query,1,(const char *const[]){task},8U,&row,error))goto done;
    if(!vr_db_result_rows(row))goto refuse;
    state=vr_db_result_value(row,0U,1U,NULL);if(!state)goto invalid;
    if(strcmp(state,"succeeded"))goto refuse; /* original state first */
    if(!decode_state(vr_db_result_value(row,0U,2U,NULL),error))goto done;
    if(!cell_copy(row,0U,receipt,sizeof(receipt))||strlen(receipt)!=36U)goto invalid;
    receipt_key_present=cell_copy(row,3U,receipt_key,sizeof(receipt_key));
    value=vr_db_result_value(row,0U,4U,NULL);if(!value||(strcmp(value,"t")&&strcmp(value,"f")))goto invalid;
    receipt_sha_present=!strcmp(value,"t");receipt_sha_read=cell_copy(row,5U,receipt_sha,sizeof(receipt_sha));
    value=vr_db_result_value(row,0U,6U,NULL);
    if(value){if(!i64_parse(value,&receipt_size))goto invalid;receipt_size_present=true;}
    receipt_digest_present=cell_copy(row,7U,receipt_digest,sizeof(receipt_digest));
    vr_db_result_free(row);row=NULL;
    /* Even a nonmatching receipt key still decodes the latest AssetInfo
     * first in Rust (Chrono bound before Option<SourceRecovery>). */
    if(!query(tx,raw_query,1,(const char *const[]){task},5U,&row,error))goto done;
    if(!vr_db_result_rows(row))goto refuse;
    if(!decode_state(vr_db_result_value(row,0U,4U,NULL),error))goto done;
    if(!cell_copy(row,0U,asset,sizeof(asset))||strlen(asset)!=36U)goto invalid;
    if(!cell_copy(row,1U,key,sizeof(key))||!cell_copy(row,2U,sha,sizeof(sha))||!hex_lower(sha))goto refuse;
    value=vr_db_result_value(row,0U,3U,NULL);
    if(!value)goto refuse;
    if(!i64_parse(value,&size))goto invalid;
    if(size<=0||!vr_storage_key_valid(key,strlen(key)))goto refuse;
    int n=snprintf(prefix,sizeof(prefix),"v2/raw/%s/",task);
    if(n<=0||(size_t)n>=sizeof(prefix)||strncmp(key,prefix,(size_t)n))goto refuse;
    if(!receipt_key_present||strcmp(receipt_key,key)||
       (receipt_sha_present&&(!receipt_sha_read||!hex_lower(receipt_sha)||strcmp(receipt_sha,sha)))||
       (receipt_size_present&&receipt_size!=size))goto refuse;
    if(!receipt_digest_present||!hex_lower(receipt_digest))goto invalid;
    if(!build_proof(asset,key,sha,size,video_id,&proof,error))goto done;
    vr_db_result_free(row);row=NULL;
    bool exists=false,regular=false,nonempty=false;
    if(!vr_storage_probe_leaf(storage_root,key,&exists,&regular,&nonempty,error))goto done;
    if(exists)goto refuse; /* any existing leaf, even empty/nonregular */
    if(!query(tx,object_lock,1,(const char *const[]){key},1U,&row,error))goto done;
    value=vr_db_result_rows(row)==1U?vr_db_result_value(row,0U,0U,NULL):NULL;
    live_object=value&&!strcmp(value,"live");deleting_object=value&&!strcmp(value,"deleting");
    vr_db_result_free(row);row=NULL;
    if(!query(tx,workdir_lock,1,(const char *const[]){task},1U,&row,error))goto done;
    value=vr_db_result_rows(row)==1U?vr_db_result_value(row,0U,0U,NULL):NULL;
    if(deleting_object||(value&&!strcmp(value,"deleting")))goto refuse;
    vr_db_result_free(row);row=NULL;
    if(!admit_recovery(tx,task,url,license,receipt,receipt_digest,asset,key,sha,proof,size,live_object,error))goto done;
    /* Re-evaluate the publication-specific fence after all writes/triggers.
     * Do NOT rerun general blockers/cleanup guard: the intended new download
     * workflow/job itself now correctly appears as active there. */
    if(!flag(tx,recovery_fence,task,&blocked,error))goto done;
    if(blocked){vr_error_set(error,VR_ERROR_CONFLICT,"source recovery publication fence changed");goto done;}
    /* Metadata recheck after strict ledger writes. If storage appeared
     * meanwhile, caller must rollback, never return a queued recovery.
     * Cannot promise atomic DB/filesystem absence across final COMMIT. */
    if(!vr_storage_probe_leaf(storage_root,key,&exists,&regular,&nonempty,error))goto done;
    if(exists){vr_error_set(error,VR_ERROR_CONFLICT,"source recovery storage changed before admission");goto done;}
    *queued=true;
refuse:
    vr_error_clear(error);okay=true;goto done;
invalid:
    vr_error_set(error,VR_ERROR_INTERNAL,"source recovery typed row incomplete");
done:
    vr_db_result_free(row);free(proof);return okay;
}
#undef RECOVERY_VALUE_STATE
