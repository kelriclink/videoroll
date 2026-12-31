/* Rust social_publish::{claim,dispatch,tick}. Only pre-admitted single SAU
 * intents; neither mixed-batch dispatch nor stale/late receipt reconciliation. */
#define _XOPEN_SOURCE 700
#include "social_handoff.h"
#include "../maintenance_cursor.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/storage.h"
#include "yyjson.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define REPLY_LIMIT (256U * 1024U)
#define REQUEST_LIMIT (128U * 1024U)
#define UNPAUSED " NOT EXISTS (SELECT FROM app_settings WHERE key='workflow.global_pause'" \
    " AND (value_json->'paused') IS DISTINCT FROM 'false'::jsonb)"
#define ENABLED " s.key='publish.platforms' AND s.value_json->i.sau_platform='true'::jsonb" \
    " AND CASE WHEN octet_length(s.value_json::text)>262144 THEN false ELSE" \
    " NOT jsonb_path_exists(s.value_json,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')" \
    " AND NOT jsonb_path_exists(s.value_json,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') END"
#define ELIGIBLE " JOIN tasks t ON t.id=i.task_id AND t.runtime_owner='rust' AND t.status::text<>'canceled'" \
    " AND t.source_license::text IN ('own','authorized','cc')" \
    " JOIN accounts a ON a.id=i.sau_account_id AND a.platform::text=i.sau_platform" \
    " AND a.is_active AND a.check_state='valid'"
#define SINGLE " NOT EXISTS (SELECT FROM publish_batches b WHERE b.task_id=i.task_id" \
    " AND b.request_json->>'runtime'='rust-mixed-v1')"
#define OWNER " i.runtime_engine='rust-v2' AND i.stage='sau_publish'" \
    " AND i.operation_key='v2:sau:intent:'||i.id::text AND i.workflow_id IS NULL" \
    " AND i.generation=0 AND i.attempt_count=1 AND i.max_attempts=1"
#define DISPATCH " i.id=$1::uuid AND i.xmin=$2::xid AND i.status='dispatching'" \
    " AND i.sau_job_id IS NULL AND " OWNER

/* Use the physical row beneath vr2_social_publish_intents to fence operation
 * identity and generation, and later the exact committed version via xmin. */
static const char candidate_sql[] =
    "SELECT i.id,i.task_id,i.sau_account_id,i.sau_platform,i.sau_video_key,i.sau_cover_key,"
    " i.sau_fingerprint,jsonb_build_object('account',i.sau_account_id,'platform',i.sau_platform,"
    " 'video',i.sau_video_key,'cover',i.sau_cover_key,'meta',i.request_json,'options',i.sau_platform_options),"
    " jsonb_build_object('platform',i.sau_platform,'task_id',i.task_id,'batch_id',NULL,"
    " 'account_id',i.sau_account_id,'video',jsonb_build_object('type','storage','key',i.sau_video_key),"
    " 'cover',CASE WHEN i.sau_cover_key IS NOT NULL THEN jsonb_build_object('type','storage','key',i.sau_cover_key) END,"
    " 'meta',i.request_json,'platform_options',i.sau_platform_options,'force_retry',false),i.created_at::text"
    " FROM operation_inbox i JOIN app_settings s ON " ENABLED ELIGIBLE
    " WHERE " OWNER " AND " UNPAUSED " AND " SINGLE
    " AND i.status='queued' AND i.sau_job_id IS NULL AND i.sau_dispatched_at IS NULL"
    " AND i.sau_accepted_at IS NULL AND i.finished_at IS NULL AND i.last_error IS NULL"
    " AND i.sau_external_id IS NULL AND i.sau_external_url IS NULL"
    " AND i.sau_platform IN ('douyin','xiaohongshu','kuaishou')"
    " AND octet_length(i.sau_video_key) BETWEEN 1 AND 1024"
    " AND (i.sau_cover_key IS NULL OR octet_length(i.sau_cover_key) BETWEEN 1 AND 1024)"
    " AND octet_length(i.sau_fingerprint)=64 AND jsonb_typeof(i.request_json)='object'"
    " AND i.request_json<>'{}'::jsonb AND octet_length(i.request_json::text)<=65536"
    " AND jsonb_typeof(i.sau_platform_options)='object' AND octet_length(i.sau_platform_options::text)<=16384"
    " AND isfinite(i.created_at) AND isfinite(i.updated_at)"
    " AND extract(year FROM i.created_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999"
    " AND extract(year FROM i.updated_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999"
    " AND ($1::timestamptz IS NULL OR (i.created_at,i.id)>($1::timestamptz,$2::uuid))"
    " ORDER BY i.created_at,i.id LIMIT 9 FOR UPDATE OF i SKIP LOCKED";

/* Acquire the scheduler fence only after hashing. Check pause in a separate
 * statement (fresh snapshot) while owning the fence, as in queue_paused_tx. */
static const char claim_sql[] =
    "WITH eligible AS (SELECT i.id FROM operation_inbox i JOIN app_settings s ON " ENABLED ELIGIBLE
    " WHERE i.id=$1::uuid AND i.status='queued' AND " UNPAUSED " AND " SINGLE
    " FOR SHARE OF s,t,a SKIP LOCKED)"
    " UPDATE operation_inbox i SET status='dispatching',sau_dispatched_at=statement_timestamp(),"
    " updated_at=statement_timestamp() FROM eligible e WHERE i.id=e.id AND i.status='queued'"
    " RETURNING i.xmin::text";

/* Never infer a link from the newest job. A sidecar job may not yet be in
 * the shared ledger; if present it must not contradict the response. */
static const char finish_sql[] =
    "WITH proof AS MATERIALIZED (SELECT i.id,NOT EXISTS (SELECT FROM publish_jobs j WHERE j.id=$4::uuid AND"
    " (j.task_id,j.platform::text,j.account_id) IS DISTINCT FROM (i.task_id,i.sau_platform,i.sau_account_id))"
    " AND NOT EXISTS (SELECT FROM operation_inbox o WHERE o.stage='sau_publish' AND o.sau_job_id=$4::uuid) AS ok"
    " FROM operation_inbox i WHERE " DISPATCH " FOR UPDATE),"
    " changed AS (UPDATE operation_inbox i SET status=CASE WHEN p.ok THEN $3::text ELSE 'unknown' END,"
    " sau_job_id=CASE WHEN p.ok THEN $4::uuid END,sau_external_id=CASE WHEN p.ok THEN $5::text END,"
    " sau_external_url=CASE WHEN p.ok THEN $6::text END,updated_at=now(),"
    " sau_accepted_at=CASE WHEN p.ok AND $4::uuid IS NOT NULL THEN now() END,"
    " finished_at=CASE WHEN NOT p.ok OR $3<>'accepted' THEN now() END,"
    " last_error=CASE WHEN NOT p.ok OR $3='unknown' THEN"
    " 'SAU submission outcome may be unknown; inspect worker and platform receipt' END"
    " FROM proof p WHERE p.id=i.id AND " DISPATCH
    " RETURNING i.id,i.status), released AS (DELETE FROM storage_object_refs r USING changed c"
    " WHERE r.owner_type='v2_sau_publish' AND r.owner_id=c.id"
    " AND c.status IN ('submitted','published','failed')) SELECT status FROM changed";

static bool same(const char *a, const char *b) { return a && b && !strcmp(a,b); }

bool vr_social_handoff_configured(const vr_config *cfg) {
    vr_error error = {0};
    if (!cfg || !cfg->social_publish_allowed || !same(getenv("VIDEOROLL_C_SAU_HANDOFF"),"true") ||
        !same(cfg->social_publisher_url,"http://127.0.0.1:18087") ||
        !vr_config_validate_internal_service(cfg,&error) || !cfg->storage_root ||
        !cfg->social_storage_root || cfg->storage_root[0]!='/' || cfg->social_storage_root[0]!='/') return false;
    char *source=realpath(cfg->storage_root,NULL), *target=realpath(cfg->social_storage_root,NULL);
    struct stat st;
    bool ok=same(source,target) && strcmp(source,"/") && !stat(source,&st) && S_ISDIR(st.st_mode);
    free(source);
    free(target);
    return ok;
}

/* Restrict JSONB to the lossless integer subset of serde_json::Value. */
static bool supported(yyjson_val *v, unsigned depth) {
    if (!v || depth>64 || yyjson_is_real(v)) return false;
    if (yyjson_is_str(v)) return !memchr(yyjson_get_str(v),0,yyjson_get_len(v));
    size_t i,n;
    yyjson_val *key,*item;
    if (yyjson_is_obj(v)) {
        yyjson_obj_foreach(v,i,n,key,item) {
            if (!supported(key,depth+1) || !supported(item,depth+1)) return false;
        }
    } else if (yyjson_is_arr(v)) {
        yyjson_arr_foreach(v,i,n,item) if (!supported(item,depth+1)) return false;
    }
    return true;
}

static bool fingerprint(const char *input, const char *expected, vr_error *error) {
    size_t n=strlen(input), length=0;
    vr_json_document *parsed=NULL;
    char *canonical=NULL;
    unsigned char digest[32];
    static const char hex[]="0123456789abcdef";
    if (n>REQUEST_LIMIT || !expected || strlen(expected)!=64) return false;
    yyjson_doc *doc=yyjson_read(input,n,0);
    bool ok=doc && supported(yyjson_doc_get_root(doc),0) && vr_json_parse(input,n,REQUEST_LIMIT,&parsed,error) &&
        vr_json_write_canonical(parsed,REQUEST_LIMIT,&canonical,&length,error) &&
        vr_crypto_sha256((const unsigned char *)canonical,length,digest);
    for (size_t i=0; ok && i<32; ++i)
        ok=expected[2*i]==hex[digest[i]>>4] && expected[2*i+1]==hex[digest[i]&15];
    yyjson_doc_free(doc);
    vr_json_document_free(parsed);
    free(canonical);
    return ok;
}

typedef struct {
    const char *key;
    struct stat st;
} media;

static bool unchanged(const struct stat *a, const struct stat *b) {
    return a->st_dev==b->st_dev && a->st_ino==b->st_ino && a->st_size==b->st_size &&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec && a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}

static bool current_file(const char *root, const media *file, vr_error *error) {
    if (!file->key) return true;
    uint64_t size;
    struct stat st;
    int fd=vr_storage_open_file(root,file->key,&size,error);
    if (fd<0) return false;
    bool ok=!fstat(fd,&st) && unchanged(&file->st,&st);
    (void)close(fd);
    return ok;
}

static bool within_budget(void *arg, vr_error *error) {
    (void)error;
    struct timespec now;
    return !clock_gettime(CLOCK_MONOTONIC,&now) && now.tv_sec < *(const time_t *)arg;
}

static bool check_media(vr_db_transaction *tx, const char *root, const char *task,
    const char *intent, media *file, bool cover, time_t deadline, vr_error *error) {
    static const char sql[] =
        "SELECT o.checksum_sha256,o.size_bytes FROM assets a JOIN storage_objects o USING(storage_key)"
        " JOIN storage_object_refs r USING(storage_key) WHERE a.task_id=$1::uuid AND a.storage_key=$2"
        " AND a.kind::text=$3 AND r.owner_id=$4::uuid AND r.owner_type='v2_sau_publish' AND r.role=$5"
        " AND o.state='live' AND length(o.checksum_sha256)=64 AND o.size_bytes>0"
        " AND (a.storage_key LIKE 'v2/%' AND split_part(a.storage_key,'/',2) IN"
        " ('raw','sub','render','dubbing','artifacts','youtube-meta','subtitles')"
        " AND split_part(a.storage_key,'/',3)=$1::uuid::text AND split_part(a.storage_key,'/',4)<>''"
        " OR split_part(a.storage_key,'/',1) IN ('raw','final','sub','work','log','meta','dub')"
        " AND split_part(a.storage_key,'/',2)=$1::uuid::text AND split_part(a.storage_key,'/',3)<>'')"
        " AND (NULLIF(a.sha256,'') IS NULL OR lower(a.sha256)=o.checksum_sha256)"
        " AND (a.size_bytes IS NULL OR a.size_bytes=o.size_bytes)"
        " AND a.id=(SELECT id FROM assets WHERE task_id=$1::uuid AND storage_key=$2 AND kind::text=$3"
        " ORDER BY created_at DESC,id DESC LIMIT 1) FOR SHARE OF a,o,r SKIP LOCKED";
    if (!file->key) return cover;
    if (!vr_storage_key_valid(file->key,strlen(file->key))) return false;
    const char *args[]={task,file->key,cover?"cover_image":"video_final",intent,cover?"social_cover":"social_video"};
    vr_db_result *r=NULL;
    uint64_t size=0,actual=0;
    char sha[65],bytes[32];
    struct stat after;
    bool ok=false;
    if (!vr_db_transaction_query(tx,sql,5,args,&r,error) || vr_db_result_rows(r)!=1) goto done;
    int fd=vr_storage_open_file(root,file->key,&size,error);
    if (fd<0) goto done;
    (void)snprintf(bytes,sizeof bytes,"%llu",(unsigned long long)size);
    ok=size && same(bytes,vr_db_result_value(r,0,1,NULL)) && !fstat(fd,&file->st) &&
        vr_storage_fd_sha256_controlled(fd,sha,&actual,within_budget,&deadline,error) &&
        size==actual && same(sha,vr_db_result_value(r,0,0,NULL)) &&
        !fstat(fd,&after) && unchanged(&file->st,&after);
    (void)close(fd);
done:
    vr_db_result_free(r);
    return ok;
}

static bool job_uuid(const char *id) {
    if (!id || strlen(id)!=36 || same(id,"00000000-0000-0000-0000-000000000000")) return false;
    for (size_t i=0; i<36; i++) {
        if (i==8 || i==13 || i==18 || i==23) {
            if (id[i]!='-') return false;
        } else if (!strchr("0123456789abcdef",id[i])) return false;
    }
    return true;
}

typedef struct {
    const char *state,*job,*external_id,*external_url;
} receipt;

static bool proof(yyjson_val *v, const char **out) {
    if (!v || yyjson_is_null(v)) return true;
    size_t start,n;
    if (!yyjson_is_str(v) || yyjson_get_len(v)>2048 ||
        !vr_management_trim_unicode_space(yyjson_get_str(v),yyjson_get_len(v),&start,&n)) return false;
    if (!n) return true;
    const char *s=yyjson_get_str(v);
    for (size_t i=0; i<yyjson_get_len(v); ++i) if ((unsigned char)s[i]<32 || s[i]==127) return false;
    *out=s;
    return true;
}

static bool decode(yyjson_doc *doc, const char *platform, const char *task, const char *account, receipt *out) {
    yyjson_val *root=yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root) || yyjson_obj_size(root)>64 || !supported(root,0)) return false;
    size_t i,n;
    yyjson_val *key,*item;
    yyjson_obj_foreach(root,i,n,key,item) {
        if (yyjson_obj_get(root,yyjson_get_str(key))!=item) return false;
    }
    const char *job=yyjson_get_str(yyjson_obj_get(root,"job_id"));
    const char *state=yyjson_get_str(yyjson_obj_get(root,"state"));
    yyjson_val *t=yyjson_obj_get(root,"task_id"), *a=yyjson_obj_get(root,"account_id");
    if (!job_uuid(job) || !same(platform,yyjson_get_str(yyjson_obj_get(root,"platform"))) ||
        (t && !same(task,yyjson_get_str(t))) || (a && !same(account,yyjson_get_str(a))) ||
        !proof(yyjson_obj_get(root,"external_id"),&out->external_id) ||
        !proof(yyjson_obj_get(root,"external_url"),&out->external_url)) return false;
    if (same(state,"submitting") || same(state,"queued") || same(state,"processing")) state="accepted";
    else if (same(state,"submitted") || same(state,"published")) {
        if (!out->external_id && !out->external_url) state="accepted";
    } else if (!same(state,"failed") && !same(state,"unknown")) return false;
    out->job=job;
    out->state=state;
    return true;
}

static bool begin(vr_db_pool *pool, vr_db_transaction **tx, vr_error *error) {
    vr_db_result *r=NULL;
    if (!vr_db_transaction_begin(pool,tx,error) ||
        !vr_db_transaction_query(*tx,"SET TRANSACTION ISOLATION LEVEL READ COMMITTED",0,NULL,&r,error)) return false;
    vr_db_result_free(r);
    bool ok=vr_db_transaction_query(*tx,"SELECT set_config('statement_timeout','5s',true),"
        " set_config('synchronous_commit','on',true)",0,NULL,&r,error);
    vr_db_result_free(r);
    return ok;
}

static vr_social_handoff_result finish(vr_db_pool *pool, const char *intent, const char *version,
                                       receipt value, vr_error *error) {
    const char *args[]={intent,version,value.state,value.job,value.external_id,value.external_url};
    vr_db_result *r=NULL;
    vr_db_transaction *tx=NULL;
    vr_social_handoff_result result=VR_HANDOFF_UNRESOLVED;
    if (begin(pool,&tx,error) && vr_db_transaction_query(tx,finish_sql,6,args,&r,error)) {
        if (!vr_db_result_rows(r)) result=VR_HANDOFF_STALE;
        else if (vr_db_result_rows(r)==1) {
            if (vr_db_transaction_commit(tx,error))
                result=same(vr_db_result_value(r,0,0,NULL),"unknown")?VR_HANDOFF_UNKNOWN:VR_HANDOFF_RECORDED;
            tx=NULL;
        }
    }
    if (tx && !vr_db_transaction_rollback_checked(tx)) result=VR_HANDOFF_UNRESOLVED;
    vr_db_result_free(r);
    return result;
}

vr_social_handoff_result vr_social_handoff_tick(vr_db_pool *pool, const vr_config *cfg,
    vr_social_post_once post_once, void *context) {
    if (!pool || !post_once || !vr_social_handoff_configured(cfg)) return VR_HANDOFF_HELD;
    vr_social_handoff_result result=VR_HANDOFF_HELD;
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL,*claim=NULL,*lock=NULL;
    vr_scan_cursor cursor={.key="maintenance.cursor.sau_handoff"};
    size_t checked=0;
    bool scanned=false;
    vr_error error={0};
    char *reply=NULL;
    yyjson_doc *doc=NULL;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now) || !begin(pool,&tx,&error)) goto done;
    const char *scan_args[2]={0};
    if (!vr_scan_page(tx,&cursor,candidate_sql,0,scan_args,&row,&error)) goto done;
    scanned=true;
    if (!vr_db_result_rows(row)) { result=VR_HANDOFF_IDLE; goto done; }
    const char *intent=NULL,*task=NULL,*account=NULL,*platform=NULL,*body=NULL,*path=NULL;
    media video={0},cover={0};
    /* Persist discovery across ticks and one-shot processes. The ninth row is
     * lookahead only. Advance over each attempted row, even when its hash uses
     * the entire budget; otherwise one slow file can pin every later page. */
    time_t deadline=now.tv_sec+30;
    for (size_t i=0; i<vr_db_result_rows(row) && i<8 && within_budget(&deadline,&error); ++i) {
        checked=i+1;
        intent=vr_db_result_value(row,i,0,NULL);
        task=vr_db_result_value(row,i,1,NULL);
        account=vr_db_result_value(row,i,2,NULL);
        platform=vr_db_result_value(row,i,3,NULL);
        video.key=vr_db_result_value(row,i,4,NULL);
        cover.key=vr_db_result_value(row,i,5,NULL);
        body=vr_db_result_value(row,i,8,NULL);
        if (!job_uuid(intent) || !job_uuid(task) || !job_uuid(account) || !body || strlen(body)>REQUEST_LIMIT ||
            !fingerprint(vr_db_result_value(row,i,7,NULL),vr_db_result_value(row,i,6,NULL),&error) ||
            !check_media(tx,cfg->storage_root,task,intent,&video,false,deadline,&error) ||
            !check_media(tx,cfg->storage_root,task,intent,&cover,true,deadline,&error)) continue;
        path=same(platform,"douyin")?"/sau/douyin/publish":
            same(platform,"xiaohongshu")?"/sau/xiaohongshu/publish":
            same(platform,"kuaishou")?"/sau/kuaishou/publish":NULL;
        if (path) break;
    }
    if (!path || !(reply=calloc(1,REPLY_LIMIT))) goto done;
    if (!vr_db_transaction_query(tx,"SELECT pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",
        0,NULL,&lock,&error)) goto done;
    if (!same(vr_db_result_value(lock,0,0,NULL),"t")) { result=VR_HANDOFF_IDLE; goto done; }
    if (!vr_db_transaction_query(tx,claim_sql,1,&intent,&claim,&error) || vr_db_result_rows(claim)!=1) goto done;
    const char *version=vr_db_result_value(claim,0,0,NULL);
    if (!version || !vr_social_handoff_configured(cfg) || !current_file(cfg->storage_root,&video,&error) ||
        !current_file(cfg->storage_root,&cover,&error)) goto done;

    /* A failed or lost COMMIT acknowledgement never authorizes a send.
     * No connection, transaction or scheduler lock spans the callback. */
    result=VR_HANDOFF_UNRESOLVED;
    bool committed=vr_db_transaction_commit(tx,&error);
    tx=NULL;
    if (!committed) goto done;
    size_t n=0;
    unsigned status=post_once(context,path,body,strlen(body),reply,REPLY_LIMIT,&n);
    if (status>=200 && status<300 && n && n<=REPLY_LIMIT) doc=yyjson_read(reply,n,0);
    receipt value={0};
    if (!doc || !decode(doc,platform,task,account,&value) || same(value.job,intent))
        value=(receipt){.state="unknown"};
    result=finish(pool,intent,version,value,&error);
done:
    if (tx && !vr_db_transaction_rollback_checked(tx)) {
        result=VR_HANDOFF_UNRESOLVED;
        scanned=false;
    }
    /* Release all media/intent locks before the hint's short CAS transaction.
     * The hint is never admission evidence: candidate/claim fences still run
     * under row locks on every visit, including after wraparound. */
    if (scanned && (checked || !vr_db_result_rows(row)))
        (void)vr_scan_advance(&cursor,pool,row,checked,9,0,&error);
    vr_db_result_free(cursor.prior);
    vr_db_result_free(row);
    vr_db_result_free(claim);
    vr_db_result_free(lock);
    yyjson_doc_free(doc);
    if (reply) { vr_crypto_clear(reply,REPLY_LIMIT); free(reply); }
    return result;
}
