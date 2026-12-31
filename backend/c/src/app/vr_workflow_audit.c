#include "vr_workflow_audit.h"
#include "videoroll/db.h"
#include "videoroll/storage.h"
#include "videoroll/outbox_audit.h"
#include "videoroll/vr_workflow.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* An inventory is explicit: a feature flag or worker_count does not prove
 * that a process is running. Without it only check observable consumers. */
static const char issues_sql[] =
    "WITH heartbeat AS (SELECT key, value_json->>'state' IN ('idle','busy') AS declared,"
    " updated_at > now()-interval '15 seconds' AND updated_at <= now() AS fresh"
    " FROM app_settings WHERE key LIKE 'runtime:dubbing:%'),"
    " live AS (SELECT EXISTS(SELECT FROM heartbeat WHERE declared AND fresh) AS dub),"
    " active AS (SELECT w.id,w.task_id,w.generation,w.current_stage,w.configuration"
    " FROM vr2_workflows w WHERE w.state='running'),"
    " jobs AS (SELECT j.* FROM operation_inbox j JOIN active w ON w.id=j.workflow_id"
    " AND j.task_id=w.task_id AND j.generation=w.generation WHERE j.runtime_engine='rust-v2'"
    " AND (j.stage=w.current_stage OR (j.stage='dubbing' AND (w.configuration->'parallel_youdub'='true'::jsonb"
    " OR w.configuration->'parallel_echo'='true'::jsonb))))"
    " SELECT 'running_no_claimable' AS issue,w.id::text AS id,w.current_stage AS stage FROM active w"
    " WHERE NOT EXISTS(SELECT FROM jobs j WHERE j.workflow_id=w.id AND ("
    " (j.status IN ('pending','retry') AND j.attempt_count<j.max_attempts AND j.available_at<=now()"
    " AND (j.lease_until IS NULL OR j.lease_until<=now())) OR j.status='awaiting'"
    " OR (j.status='running' AND j.lease_until>now())))"
    " UNION ALL SELECT 'retry_exhausted',id::text,coalesce(stage,'bili_subtitle') FROM operation_inbox"
    " WHERE (status IN ('retry','pending') AND attempt_count>=max_attempts)"
    " OR (bili_sync_state='retry' AND bili_sync_attempts>=8)"
    " UNION ALL SELECT 'pending_no_consumer',j.id::text,j.stage FROM jobs j CROSS JOIN live"
    " WHERE j.status='pending' AND (($1::text IS NOT NULL AND NOT(j.stage=ANY(string_to_array($1,','))))"
    " OR (j.stage='dubbing' AND NOT live.dub))"
    " UNION ALL SELECT 'awaiting_external_finished',j.id::text,j.stage FROM operation_inbox j"
    " LEFT JOIN vr2_render_executions e ON e.job_id=j.id AND e.task_id=j.task_id AND e.workflow_id=j.workflow_id"
    " WHERE j.runtime_engine='rust-v2' AND j.status='awaiting' AND (e.state IN ('completed','failed','canceled')"
    " OR j.dubbing_model_status IN ('completed','succeeded','failed','canceled'))"
    " UNION ALL SELECT 'worker_no_heartbeat',id::text,'render' FROM vr2_render_workers"
    " WHERE enabled AND NOT draining AND status='online' AND (last_seen_at IS NULL OR last_seen_at<now()-interval '5 minutes')"
    " UNION ALL SELECT 'worker_no_heartbeat',key,'dubbing' FROM heartbeat WHERE declared AND NOT fresh"
    " UNION ALL SELECT 'worker_no_heartbeat','dubbing-worker','dubbing' FROM live WHERE NOT dub"
    " AND 'dubbing'=ANY(string_to_array($1,',')) AND NOT EXISTS(SELECT FROM heartbeat WHERE declared)"
    " ORDER BY 1,2";

static const char publish_sql[] =
    "SELECT p.id,w.configuration->'auto_publish'='false'::jsonb,p.attempts,p.max_attempts,"
    " EXISTS(SELECT FROM vr2_jobs r WHERE r.workflow_id=w.id AND r.task_id=w.task_id"
    " AND r.generation=w.generation AND r.stage='render' AND r.state='succeeded')"
    " FROM vr2_workflows w JOIN vr2_jobs p ON p.workflow_id=w.id AND p.task_id=w.task_id"
    " AND p.generation=w.generation JOIN vr2_jobs d ON d.workflow_id=w.id AND d.task_id=w.task_id"
    " AND d.generation=w.generation WHERE w.state='running' AND w.current_stage='publish'"
    " AND w.configuration->'parallel_youdub'='true'::jsonb AND d.stage='dubbing' AND d.state='failed'"
    " AND p.stage='publish' AND p.state='pending' AND p.available_at<=now() ORDER BY p.id";
static const char files_sql[] =
    "SELECT e.id,a.storage_key,a.size_bytes,a.sha256 FROM vr2_render_executions e"
    " LEFT JOIN assets a ON a.id=e.uploaded_asset_id AND a.task_id=e.task_id"
    " WHERE e.state='completed' ORDER BY e.id";

typedef struct { yyjson_mut_doc *doc; yyjson_mut_val *items; } report;
static bool add(report r, const char *kind, const char *id, const char *stage, const char *detail) {
    yyjson_mut_val *v = yyjson_mut_obj(r.doc);
    return v && kind && id && yyjson_mut_obj_add_strcpy(r.doc,v,"category",kind) &&
        yyjson_mut_obj_add_strcpy(r.doc,v,"id",id) &&
        (!stage || yyjson_mut_obj_add_strcpy(r.doc,v,"stage",stage)) &&
        (!detail || yyjson_mut_obj_add_strcpy(r.doc,v,"detail",detail)) && yyjson_mut_arr_append(r.items,v);
}
static const char *col(vr_db_result *rows, size_t i, size_t n) {
    return vr_db_result_value(rows,i,n,NULL);
}
static bool collect(report r, vr_db_result *issues, vr_db_result *publish, vr_db_result *files, const char *root) {
    for (size_t i=0; i<vr_db_result_rows(issues); ++i)
        if (!add(r,col(issues,i,0),col(issues,i,1),col(issues,i,2),NULL)) return false;
    for (size_t i=0; i<vr_db_result_rows(publish); ++i) {
        const char *off=col(publish,i,1), *max=col(publish,i,3);
        vr_workflow_snapshot s = {.state=VR_WF_PENDING, .auto_publish=!off || strcmp(off,"t")!=0,
            .parallel_youdub=true, .dubbing_failed=true,
            .attempts=(unsigned)strtoul(col(publish,i,2),NULL,10),
            .max_attempts=max ? (unsigned)strtoul(max,NULL,10) : 0,
            .evidence=!strcmp(col(publish,i,4),"t") ? VR_WF_RENDER_OK : 0};
        const char *decision = vr_workflow_can_advance(&s,VR_WF_SKIP_PUBLISH)
            ? "skip_dependencies_met" : "hold";
        if (!add(r,"publish_parallel_dubbing_failed",col(publish,i,0),"publish",decision)) return false;
    }
    for (size_t i=0; i<vr_db_result_rows(files); ++i) {
        const char *key=col(files,i,1), *size=col(files,i,2), *sha=col(files,i,3), *why=NULL;
        char digest[65];
        uint64_t bytes=0;
        vr_error e={0};
        if (!key || !size || !sha) why="missing_metadata";
        else if (!vr_storage_file_sha256(root,key,digest,&bytes,&e)) why="missing_or_unreadable";
        else if (bytes!=strtoull(size,NULL,10)) why="size_mismatch";
        else if (strcasecmp(sha,digest)) why="sha256_mismatch";
        if (why && !add(r,"completed_file_mismatch",col(files,i,0),"render",why)) return false;
    }
    return true;
}
/* Use the same queue fences as outbox-audit, not a second SQL approximation. */
static bool collect_outbox(report r, const char *json) {
    yyjson_doc *doc=yyjson_read(json,strlen(json),0);
    yyjson_val *groups=yyjson_obj_get(yyjson_doc_get_root(doc),"groups");
    bool ok=yyjson_is_arr(groups);
    size_t i,n;
    yyjson_val *g;
    yyjson_arr_foreach(groups,i,n,g) {
        const char *status=yyjson_get_str(yyjson_obj_get(g,"status"));
        const char *disposition=yyjson_get_str(yyjson_obj_get(g,"disposition"));
        if (!status || !disposition) { ok=false; break; }
        if (strncmp(status,"native_",7) || strcmp(disposition,"requires_reconciliation")) continue;
        if (!add(r,"outbox_unconsumable",yyjson_get_str(yyjson_obj_get(g,"handler")),"outbox",status)) {
            ok=false; break;
        }
    }
    yyjson_doc_free(doc);
    return ok;
}
int vr_workflow_audit_main(int argc, char **argv) {
    const char *consumers=NULL;
    if (argc==4 && !strcmp(argv[2],"--consumers")) consumers=argv[3];
    else if (argc!=2) {
        fprintf(stderr,"Usage: %s workflow-audit [--consumers download,subtitle,render,dubbing,publish,cleanup]\n",argv[0]);
        return argc==3 && !strcmp(argv[2],"--help") ? 0 : 2;
    }
    const char *url=getenv("DATABASE_URL"), *root=getenv("VIDEOROLL_V2_STORAGE_ROOT");
    if (!url || !*url || !root || !*root) {
        fputs("workflow-audit: DATABASE_URL and VIDEOROLL_V2_STORAGE_ROOT required\n",stderr);
        return 2;
    }
    vr_db_pool *db=NULL;
    vr_db_transaction *tx=NULL;
    vr_db_result *issues=NULL,*publish=NULL,*files=NULL;
    vr_error error={0};
    char *outbox=NULL,*json=NULL;
    bool ready=false;
    bool ok=vr_db_pool_open(url,1U,10U,&db,&error) && vr_db_transaction_begin_read_only(db,&tx,&error) &&
        vr_db_transaction_query(tx,issues_sql,1,&consumers,&issues,&error) &&
        vr_db_transaction_query(tx,publish_sql,0,NULL,&publish,&error) &&
        vr_db_transaction_query(tx,files_sql,0,NULL,&files,&error) &&
        vr_outbox_audit_snapshot(tx,&outbox,&ready,&error);
    if (tx && !vr_db_transaction_rollback_checked(tx)) ok=false;
    if (db) vr_db_pool_close(db);
    /* Never hold a database snapshot or a connection while hashing files. */
    report r={.doc=yyjson_mut_doc_new(NULL)};
    yyjson_mut_val *obj=yyjson_mut_obj(r.doc);
    if (ok && obj) {
        yyjson_mut_doc_set_root(r.doc,obj);
        r.items=yyjson_mut_obj_add_arr(r.doc,obj,"findings");
        if (r.items && yyjson_mut_obj_add_str(r.doc,obj,"consumer_scope",consumers ? consumers : "heartbeat_only") &&
            yyjson_mut_obj_add_uint(r.doc,obj,"completed_renders",vr_db_result_rows(files)) &&
            collect(r,issues,publish,files,root) && collect_outbox(r,outbox)) json=yyjson_mut_write(r.doc,0,NULL);
    }
    ok=json && puts(json)>=0;
    if (!ok) fprintf(stderr,"workflow-audit: report failed: %s\n",error.message);
    yyjson_mut_doc_free(r.doc);
    free(json); free(outbox);
    vr_db_result_free(issues); vr_db_result_free(publish); vr_db_result_free(files);
    return ok ? 0 : 1;
}
