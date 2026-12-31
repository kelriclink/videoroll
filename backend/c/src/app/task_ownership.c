#define _POSIX_C_SOURCE 200809L
#include "task_ownership_audit.h"
#include "standalone_preflight.h"
#include "../services/subtitle_request.h"
#include "videoroll/crypto.h"
#include "videoroll/download_reuse.h"
#include "videoroll/management.h"
#include "videoroll/outbox_publish_dispatch.h"
#include "videoroll/task_publish_reconcile.h"
#include "yyjson.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <unicode/utf8.h>

static const char locks[] =
    "LOCK TABLE tasks,pipeline_runs,operation_inbox,assets,subtitles,subtitle_jobs,render_jobs,"
    "render_executions,dubbing_jobs,publish_jobs,publish_batches,outbox_events"
    " IN SHARE ROW EXCLUSIVE MODE NOWAIT";

typedef struct {
    bool bulk, apply, resume, quiesced;
    char id[37]; /* page cursor or single task */
    const char *token;
    unsigned limit;
    char *runs; /* UUID array literal, canonical UUIDs only */
} options;

static bool query(vr_db_transaction *tx, vr_db_result **r, const char *sql,
                  int n, const char *const args[]) {
    vr_error error;
    vr_db_result_free(*r);
    *r = NULL;
    return vr_db_transaction_query(tx, sql, n, args, r, &error);
}

static const char *cell(vr_db_result *r, size_t row, size_t col) {
    return vr_db_result_value(r, row, col, NULL);
}

static bool matches(const char *s, const char *expected) {
    return s && !strcmp(s, expected);
}

static bool transfer(vr_db_transaction *tx, const char *id) {
    vr_db_result *r = NULL;
    bool ok = query(tx, &r, "UPDATE tasks SET runtime_owner='rust',"
        "runtime_origin=COALESCE(runtime_origin,'legacy_adopted'),updated_at=now()"
        " WHERE id=$1 AND runtime_owner='python' RETURNING runtime_owner", 1, &id) &&
        vr_db_result_rows(r) == 1 && matches(cell(r, 0, 0), "rust");
    vr_db_result_free(r);
    return ok;
}

/* Single and bulk use the same operation key and replayable result. */
static char *receipt(vr_db_transaction *tx, const char *id, const char *status,
                     const char *token, const char *stage, const char *flow,
                     const char *media, const char *runs, const char *retired) {
    vr_db_result *r = NULL;
    char *out = NULL;
    const char *args[] = {id, status, token, stage, flow, media, runs, retired};
    if (query(tx, &r,
        "INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,task_id,request_json,result_json,completed_at)"
        " VALUES(gen_random_uuid(),'task-ownership-cutover:'||$1::uuid::text,'rust-task-cutover','completed',$1,"
        " jsonb_strip_nulls(jsonb_build_object('resume',$4::text IS NOT NULL,'bulk_plan_token',$3::text)),"
        " jsonb_build_object('task_id',$1,'previous_owner','python','previous_status',$2::text,'runtime_owner','rust',"
        " 'workflow_id',$5::uuid,'resumed_stage',$4::text,'verified_assets',$6::jsonb,"
        " 'retired_unattempted_downloads',$8::int,'retired_hatchet_runs',$7::jsonb,'automatic_publish',false),now())"
        " RETURNING result_json", 8, args) && vr_db_result_rows(r) == 1 && cell(r, 0, 0))
        out = strdup(cell(r, 0, 0));
    vr_db_result_free(r);
    return out;
}

/* Chrono UTC AutoSi: no fractional part, milliseconds or microseconds. */
static const char page_sql[] =
    "SELECT id,status::text,source_type::text,source_license::text,"
    " to_char(updated_at,'YYYY-MM-DD\"T\"HH24:MI:SS') || CASE"
    " WHEN to_char(updated_at,'US')='000000' THEN ''"
    " WHEN right(to_char(updated_at,'US'),3)='000' THEN to_char(updated_at,'.MS')"
    " ELSE to_char(updated_at,'.US') END || 'Z',"
    " EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=t.id),"
    " (to_jsonb(t)->>'lock_owner' IS NOT NULL OR to_jsonb(t)->>'lock_until' IS NOT NULL),"
    " EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='youtube-download:'||t.id::text AND status='pending'),"
    " EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='task-ownership-cutover:'||t.id::text),"
    " (status::text='published' AND NOT EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=t.id"
    " AND j.state::text='published' AND (CASE WHEN j.platform::text='bilibili'"
    " THEN COALESCE(NULLIF(j.bvid,''),NULLIF(j.aid,''),NULLIF(j.external_id,''))"
    " ELSE COALESCE(NULLIF(j.external_id,''),NULLIF(j.external_url,'')) END) IS NOT NULL))"
    " FROM tasks t WHERE runtime_owner='python' AND ($1::uuid IS NULL OR id>$1) ORDER BY id LIMIT $2";

enum { SAFE, RESUME, REVIEW, BLOCKED, KINDS };
static const char *const labels[] = {"safe_terminal", "resume_candidate", "manual_review", "requires_reconciliation"};

static int classify(vr_db_transaction *tx, vr_db_result *page, size_t row,
                    yyjson_mut_doc *doc, yyjson_mut_val *items) {
    static const char *const extra[] = {"task_lease_present", "pending_download_requires_explicit_resume",
        "adoption_receipt_already_exists", "published_without_confirmed_receipt"};
    const char *id = cell(page,row,0), *status = cell(page,row,1), *source = cell(page,row,2);
    const char *license = cell(page,row,3), *updated = cell(page,row,4);
    bool history = matches(cell(page,row,5), "t");
    char reasons[512];
    vr_error error;
    if (!id || !status || !source || !license || !updated || !*updated ||
        !vr_task_ownership_blockers(tx,id,reasons,sizeof(reasons),&error)) return -1;
    yyjson_mut_val *item = yyjson_mut_arr_add_obj(doc,items);
    yyjson_mut_val *blocks = yyjson_mut_obj_add_arr(doc,item,"blockers");
    if (!blocks) return -1;
    char *save = NULL;
    for (char *s = strtok_r(reasons,", ",&save); s; s = strtok_r(NULL,", ",&save))
        if (!yyjson_mut_arr_add_strcpy(doc,blocks,s)) return -1;
    for (size_t k = 0; k < 4; k++)
        if (matches(cell(page,row,6+k),"t") && !yyjson_mut_arr_add_str(doc,blocks,extra[k])) return -1;
    bool blocked = yyjson_mut_arr_size(blocks) != 0;
    const char *stage = !blocked && !history && strcmp(license,"unknown") ? vr_ownership_stage(status,source) : NULL;
    bool terminal = !strcmp(status,"failed") || !strcmp(status,"canceled") || !strcmp(status,"published");
    int kind = blocked ? BLOCKED : terminal ? SAFE : stage ? RESUME : REVIEW;
    /* Keep the exact serde_json key order for cross-runtime plan tokens. */
    if (!yyjson_mut_obj_add_str(doc,item,"disposition",labels[kind]) ||
        !yyjson_mut_obj_add_bool(doc,item,"has_publish_history",history) ||
        !(stage ? yyjson_mut_obj_add_str(doc,item,"resume_candidate",stage) : yyjson_mut_obj_add_null(doc,item,"resume_candidate")) ||
        !yyjson_mut_obj_add_str(doc,item,"status",status) || !yyjson_mut_obj_add_str(doc,item,"task_id",id) ||
        !yyjson_mut_obj_add_str(doc,item,"updated_at",updated)) return -1;
    return kind;
}

static bool add_total(vr_db_transaction *tx, yyjson_mut_doc *d, yyjson_mut_val *root, const char *key) {
    vr_db_result *r = NULL;
    bool ok = query(tx,&r,"SELECT count(*) FROM tasks WHERE runtime_owner='python'",0,NULL) &&
        cell(r,0,0) && yyjson_mut_obj_add_uint(d,root,key,strtoull(cell(r,0,0),NULL,10));
    vr_db_result_free(r);
    return ok;
}

static char *bulk(vr_db_transaction *tx, const options *o) {
    vr_db_result *page = NULL;
    char fetch[16], token[65], *report = NULL;
    unsigned char hash[32];
    unsigned counts[KINDS] = {0};
    bool safe[500] = {false};
    const char *after = *o->id ? o->id : NULL;
    snprintf(fetch,sizeof(fetch),"%u",o->limit+1);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(d);
    if (!root || !query(tx,&page,page_sql,2,(const char *[]){after,fetch})) goto done;
    yyjson_mut_doc_set_root(d,root);
    if (!(after ? yyjson_mut_obj_add_str(d,root,"after",after) : yyjson_mut_obj_add_null(d,root,"after"))) goto done;
    yyjson_mut_val *items = yyjson_mut_obj_add_arr(d,root,"items");
    if (!items) goto done;
    size_t n = vr_db_result_rows(page);
    const char *next = n > o->limit ? cell(page,o->limit-1,0) : NULL;
    if (n > o->limit) n = o->limit;
    for (size_t i = 0; i < n; i++) {
        int kind = classify(tx,page,i,d,items);
        if (kind < 0) goto done;
        counts[kind]++;
        safe[i] = kind == SAFE;
    }
    if (!yyjson_mut_obj_add_uint(d,root,"limit",o->limit) ||
        !(next ? yyjson_mut_obj_add_str(d,root,"next_after",next) : yyjson_mut_obj_add_null(d,root,"next_after"))) goto done;
    size_t len;
    char *json = yyjson_mut_write(d,0,&len);
    if (!json) goto done;
    bool hashed = vr_crypto_sha256((const unsigned char *)json,len,hash);
    free(json);
    if (!hashed) goto done;
    for (size_t i=0;i<32;i++) snprintf(token+2*i,3,"%02x",hash[i]);
    yyjson_mut_val *summary = yyjson_mut_obj_add_obj(d,root,"counts");
    if (!summary || !yyjson_mut_obj_add_str(d,root,"mode",o->apply ? "applied" : "plan") ||
        !yyjson_mut_obj_add_str(d,root,"plan_token",token) || !add_total(tx,d,root,"python_owned_total") ||
        !yyjson_mut_obj_add_bool(d,root,"automatic_resume",false) || !yyjson_mut_obj_add_bool(d,root,"automatic_publish",false)) goto done;
    for (int k = 0; k < KINDS; k++)
        if (counts[k] && !yyjson_mut_obj_add_uint(d,summary,labels[k],counts[k])) goto done;
    if (o->apply) {
        if (strcmp(token,o->token)) {
            fputs("bulk plan changed; review the page again\n",stderr);
            goto done;
        }
        yyjson_mut_val *ids = yyjson_mut_obj_add_arr(d,root,"adopted_task_ids");
        if (!ids) goto done;
        for (size_t i = 0; i < n; i++) {
            if (!safe[i]) continue;
            const char *id = cell(page,i,0);
            if (!transfer(tx,id) || !yyjson_mut_arr_add_str(d,ids,id)) goto done;
            char *result = receipt(tx,id,cell(page,i,1),token,NULL,NULL,"[]","[]","0");
            if (!result) goto done;
            free(result);
        }
        if (!yyjson_mut_obj_add_uint(d,root,"adopted_count",counts[SAFE]) ||
            !add_total(tx,d,root,"python_owned_remaining")) goto done;
    }
    report = yyjson_mut_write(d,YYJSON_WRITE_PRETTY_TWO_SPACES,NULL);
done:
    yyjson_mut_doc_free(d);
    vr_db_result_free(page);
    return report;
}

static bool valid_srt(int fd, uint64_t size) {
    if (size > 32U*1024*1024) return false;
    char *data = malloc((size_t)size + 1);
    if (!data) return false;
    size_t used = 0;
    while (used < size) {
        ssize_t n = read(fd,data+used,(size_t)size-used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
    }
    data[used] = 0;
    bool has_cue = false;
    for (size_t i=0; i+5<=used && !has_cue; i++) has_cue = !memcmp(data+i," --> ",5);
    bool ok = used == size && has_cue;
    for (int32_t i=0; ok && i<(int32_t)used;) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)data,i,(int32_t)used,cp);
        ok = cp >= 0;
    }
    free(data);
    return ok;
}

/* Never fall back to an older asset or move historical files into native GC. */
static char *verify_media(vr_db_transaction *tx, const vr_config *cfg, const char *id, const char *stage) {
    static const char *const kinds[] = {"video_raw","subtitle_srt","subtitle_ass","video_final"};
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *items = yyjson_mut_arr(d);
    vr_db_result *r = NULL;
    char *json = NULL;
    if (!items) goto done;
    yyjson_mut_doc_set_root(d,items);
    for (size_t i=0; i<4; i++) {
        if (!query(tx,&r,"SELECT id,storage_key,sha256,size_bytes FROM assets WHERE task_id=$1 AND kind::text=$2"
                   " ORDER BY created_at DESC,id DESC LIMIT 1",2,(const char *[]){id,kinds[i]})) goto done;
        if (!vr_db_result_rows(r)) {
            if ((!i && strcmp(stage,"download")) || (i==1 && !strcmp(stage,"render"))) goto done;
            continue;
        }
        if (i==3 || !strcmp(stage,"download")) goto done;
        const char *key = cell(r,0,1), *sha = cell(r,0,2), *bytes = cell(r,0,3);
        char digest[65];
        uint64_t size, hashed;
        vr_error error;
        vr_video_probe probe;
        if (!key) goto done;
        int fd = vr_storage_open_file(cfg->storage_root,key,&size,&error);
        if (fd < 0) goto done;
        bool ok = size && (!bytes || strtoull(bytes,NULL,10)==size) &&
            vr_storage_fd_sha256(fd,digest,&hashed,&error) && hashed==size &&
            (!sha || !*sha || !strcasecmp(sha,digest)) &&
            (i!=0 || vr_probe_subtitle_media(cfg->ffprobe_binary,fd,&probe,NULL,NULL,&error)) &&
            (i!=1 || valid_srt(fd,size));
        close(fd);
        if (!ok) goto done;
        yyjson_mut_val *asset = yyjson_mut_arr_add_obj(d,items);
        if (!asset || !yyjson_mut_obj_add_strcpy(d,asset,"asset_id",cell(r,0,0)) ||
            !yyjson_mut_obj_add_str(d,asset,"kind",kinds[i]) || !yyjson_mut_obj_add_strcpy(d,asset,"storage_key",key) ||
            !yyjson_mut_obj_add_strcpy(d,asset,"sha256",digest) || !yyjson_mut_obj_add_uint(d,asset,"size_bytes",size)) goto done;
    }
    json = yyjson_mut_write(d,0,NULL);
done:
    vr_db_result_free(r);
    yyjson_mut_doc_free(d);
    return json;
}

static char *resume_flow(vr_db_transaction *tx, const char *id, const char *stage) {
    vr_db_result *r = NULL;
    char *flow = NULL;
    const char *status = !strcmp(stage,"download") ? "created" : !strcmp(stage,"subtitle") ? "downloaded" : "subtitle_ready";
    if (!query(tx,&r,
        "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1,COALESCE(MAX(generation),0)+1,'running',$2,"
        " '{\"auto_publish\":false,\"auto_publish_platforms\":[],\"auto_dub_p2\":false,\"historical_adoption\":true}'::jsonb"
        " FROM vr2_workflows WHERE task_id=$1 RETURNING id",2,(const char *[]){id,stage}) ||
        vr_db_result_rows(r)!=1 || !cell(r,0,0) || !(flow=strdup(cell(r,0,0)))) goto done;
    if (!query(tx,&r,
        "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,task_id,current_stage,generation,'vr2:'||id||':'||current_stage||':'||generation,"
        " '{}'::jsonb,CASE WHEN current_stage='download' THEN 4 ELSE 5 END,'rust-v2' FROM vr2_workflows WHERE id=$1 RETURNING id",
        1,(const char *[]){flow}) || vr_db_result_rows(r)!=1 ||
        !query(tx,&r,"UPDATE tasks SET status=$2::task_status,error_code=NULL,error_message=NULL,updated_at=now()"
               " WHERE id=$1 RETURNING id",2,(const char *[]){id,status}) || vr_db_result_rows(r)!=1 ||
        !query(tx,&r,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
            " SELECT gen_random_uuid(),id,NULL,'workflow.historical_adopted',"
            " jsonb_build_object('stage',current_stage,'generation',generation,'automatic_publish',false)"
            " FROM vr2_workflows WHERE id=$1 RETURNING id",1,(const char *[]){flow}) || vr_db_result_rows(r)!=1) {
        free(flow);
        flow = NULL;
    }
done:
    vr_db_result_free(r);
    return flow;
}

static char *adopt(vr_db_transaction *tx, const vr_config *cfg, const options *o) {
    const char *id = o->id, *stage = NULL;
    vr_db_result *task = NULL, *r = NULL;
    char *result = NULL, *media = NULL, *flow = NULL, *runs = NULL;
    char reasons[512];
    vr_error error;
    if (!query(tx,&task,"SELECT runtime_owner,status::text,source_type::text,source_license::text,source_url,"
        " EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=t.id),"
        " EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='youtube-download:'||t.id::text AND status='pending' AND runtime_engine='python'),"
        " EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='youtube-download:'||t.id::text AND status='completed')"
        " FROM tasks t WHERE id=$1 FOR UPDATE NOWAIT",1,&id) || vr_db_result_rows(task)!=1) goto done;
    if (matches(cell(task,0,0),"rust")) {
        if (query(tx,&r,"SELECT result_json FROM operation_inbox WHERE operation_key='task-ownership-cutover:'||$1::text"
                  " AND runtime_engine='rust-task-cutover' AND status='completed'",1,&id) &&
            vr_db_result_rows(r)==1 && cell(r,0,0)) result = strdup(cell(r,0,0));
        goto done;
    }
    const char *status = cell(task,0,1), *source = cell(task,0,2), *license = cell(task,0,3);
    if (!matches(cell(task,0,0),"python") || !status || !source) goto done;
    if (strcmp(o->runs,"{}")) {
        if (!query(tx,&r,
            "WITH confirmed AS (SELECT ARRAY(SELECT DISTINCT x FROM unnest($2::uuid[]) x ORDER BY x) ids),"
            " active AS (SELECT ARRAY(SELECT id FROM pipeline_runs WHERE task_id=$1 AND engine='hatchet'"
            " AND state NOT IN ('succeeded','failed','canceled','completed','superseded') ORDER BY id) ids),"
            " retired AS (UPDATE pipeline_runs SET state='superseded',finished_at=COALESCE(finished_at,now()),updated_at=now()"
            " FROM confirmed c,active a WHERE c.ids=a.ids AND id=ANY(c.ids) AND task_id=$1 AND engine='hatchet' RETURNING id)"
            " SELECT to_json(ids) FROM confirmed WHERE cardinality(ids)=(SELECT count(*) FROM retired)",
            2,(const char *[]){id,o->runs}) || !vr_db_result_rows(r) || !cell(r,0,0) || !(runs=strdup(cell(r,0,0)))) {
            fputs("stopped runs must exactly match active Hatchet runs\n",stderr);
            goto done;
        }
    }
    if (!vr_task_ownership_blockers(tx,id,reasons,sizeof(reasons),&error)) goto done;
    if (*reasons) {
        fprintf(stderr,"historical task requires reconciliation: %s\n",reasons);
        goto done;
    }
    if (o->resume) {
        if (!matches(cell(task,0,5),"f") || !license || !strcmp(license,"unknown") || !(stage=vr_ownership_stage(status,source))) {
            fputs("publication history, license or checkpoint prevents resume\n",stderr);
            goto done;
        }
        if (!strcmp(stage,"download")) {
            const char *url = cell(task,0,4);
            size_t offset, length;
            if (matches(cell(task,0,7),"t") || !url || !vr_management_trim_unicode_space(url,strlen(url),&offset,&length) || !length) goto done;
        }
        if (!(media=verify_media(tx,cfg,id,stage))) {
            fputs("historical media missing, invalid or conflicts with checkpoint\n",stderr);
            goto done;
        }
    }
    bool pending = matches(cell(task,0,6),"t");
    if (pending && !matches(stage,"download")) {
        fputs("untouched pending download must be explicitly resumed\n",stderr);
        goto done;
    }
    if (pending && (!query(tx,&r,
        "UPDATE operation_inbox SET status='canceled',completed_at=now(),updated_at=now(),"
        "last_error='retired before execution by Rust ownership cutover' WHERE runtime_engine='python'"
        " AND operation_key='youtube-download:'||$1::text AND request_json->>'task_id'=$1 AND status='pending'"
        " AND attempt_count=0 AND lease_owner IS NULL AND lease_until IS NULL AND result_json IS NULL RETURNING id",
        1,&id) || vr_db_result_rows(r)!=1)) goto done;
    if (!transfer(tx,id) || (stage && !(flow=resume_flow(tx,id,stage)))) goto done;
    result = receipt(tx,id,status,NULL,stage,flow,media ? media : "[]",runs ? runs : "[]",pending ? "1" : "0");
done:
    free(media);
    free(flow);
    free(runs);
    vr_db_result_free(task);
    vr_db_result_free(r);
    return result;
}

static bool parse(options *o, int argc, char **argv) {
    size_t used = 1;
    o->runs[0] = '{';
    o->limit = 200;
    bool have_limit = false;
    for (int i=2; i<argc; i++) {
        const char *key = argv[i], *value = strchr(key,'=');
        size_t n = value ? (size_t)(value-key) : strlen(key);
#define IS(arg) (n == sizeof(arg)-1 && !strncmp(key,arg,n))
        if (!value && IS("--quiesced") && !o->quiesced) { o->quiesced=true; continue; }
        if (!value && o->bulk && IS("--apply") && !o->apply) { o->apply=true; continue; }
        if (!value && !o->bulk && IS("--resume") && !o->resume) { o->resume=true; continue; }
        value = value ? value+1 : ++i < argc ? argv[i] : NULL;
        if (!value || !*value) return false;
        if ((o->bulk ? IS("--after") : IS("--task")) && !*o->id) {
            if (!vr_subtitle_uuid(value,strlen(value),o->id)) return false;
        } else if (o->bulk && IS("--limit") && !have_limit) {
            if (strspn(value,"0123456789")!=strlen(value)) return false;
            unsigned long parsed = strtoul(value,NULL,10);
            if (!parsed || parsed>500) return false;
            o->limit=(unsigned)parsed;
            have_limit=true;
        } else if (o->bulk && IS("--plan-token") && !o->token) {
            if (strlen(value)!=64 || strspn(value,"0123456789abcdefABCDEF")!=64) return false;
            o->token=value;
        } else if (!o->bulk && IS("--stopped-run")) {
            char uuid[37];
            if (!vr_subtitle_uuid(value,strlen(value),uuid)) return false;
            if (used!=1) o->runs[used++]=',';
            memcpy(o->runs+used,uuid,36);
            used+=36;
        } else return false;
#undef IS
    }
    o->runs[used++]='}';
    o->runs[used]='\0';
    return o->bulk ? (o->apply ? o->quiesced && o->token : !o->quiesced && !o->token) : *o->id && o->quiesced;
}

int vr_task_ownership_main(int argc, char **argv) {
    options o = {.bulk=!strcmp(argv[1],"task-ownership-bulk")};
    const char *usage = o.bulk ? "Usage: task-ownership-bulk [--after UUID] [--limit N] [--apply --quiesced --plan-token TOKEN]"
                              : "Usage: task-ownership-adopt --task UUID --quiesced [--resume] [--stopped-run UUID]...";
    if (argc==3 && (!strcmp(argv[2],"-h") || !strcmp(argv[2],"--help"))) { puts(usage); return 0; }
    if (!(o.runs=malloc(37*(size_t)argc+3))) return 1;
    if (!parse(&o,argc,argv)) { fprintf(stderr,"%s\n",usage); free(o.runs); return 2; }
    bool write = !o.bulk || o.apply;
    const char *enabled = getenv("VIDEOROLL_V2_C_TASK_OWNERSHIP_ADOPT");
    vr_config cfg;
    vr_error error;
    vr_db_pool *db = NULL;
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL;
    char *report = NULL;
    int rc=1;
    if (write && (!matches(enabled,"true") || !vr_outbox_publish_native_only())) {
        fputs("task ownership writes require VIDEOROLL_V2_C_TASK_OWNERSHIP_ADOPT=true and native-only outbox\n",stderr);
        goto done;
    }
    const char *url=getenv("DATABASE_URL");
    if (!url || !*url || (write && !vr_config_load(&cfg,&error)) ||
        !vr_db_pool_open(url,1,10,&db,&error)) {
        fputs("task ownership: invalid configuration or unavailable database\n",stderr);
        goto done;
    }
    if (o.apply && !vr_ownership_bulk_preflight(db,&cfg)) {
        fputs("bulk apply requires standalone configuration, complete verified migrations and compatible collation\n",stderr);
        goto done;
    }
    if (!(write ? vr_db_transaction_begin(db,&tx,&error) : vr_db_transaction_begin_read_only(db,&tx,&error)) ||
        !query(tx,&r,write ? "SET TRANSACTION ISOLATION LEVEL READ COMMITTED" :
                            "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY",0,NULL) ||
        !query(tx,&r,"SET LOCAL statement_timeout='30s'",0,NULL) ||
        !query(tx,&r,"SET LOCAL lock_timeout='1s'",0,NULL) ||
        !query(tx,&r,"SET LOCAL row_security=off",0,NULL) ||
        !query(tx,&r,"SET LOCAL TIME ZONE 'UTC'",0,NULL)) goto failed;
    if (write && !query(tx,&r,locks,0,NULL)) {
        fputs("task ownership: NOWAIT could not acquire cutover table locks\n",stderr);
        goto done;
    }
    report = o.bulk ? bulk(tx,&o) : adopt(tx,&cfg,&o);
    if (!report) goto failed;
    bool committed = vr_db_transaction_commit(tx,&error);
    tx = NULL;
    if (!committed || puts(report)==EOF || fflush(stdout)!=0) goto failed;
    rc=0;
    goto done;
failed:
    fprintf(stderr,"%s: ownership operation did not produce a committed report\n",argv[1]);
done:
    if (tx) vr_db_transaction_rollback(tx);
    vr_db_result_free(r);
    if (db) vr_db_pool_close(db);
    free(report);
    free(o.runs);
    return rc;
}
