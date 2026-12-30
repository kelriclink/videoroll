/* One explicit terminal task, ledger only. Never enable the destructive v1 API. */
#include "videoroll/terminal_cleanup_lock.h"
#include "videoroll/terminal_cleanup_plan.h"
#include "videoroll/agent_verification.h"
#include "videoroll/config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The locked plan excludes foreign owners and business rows. Narrow it further
 * to a single reference on a registered, unleased native intermediate. */
static const char release_sql[] =
    "WITH gone AS (DELETE FROM storage_object_refs r USING storage_objects o"
    " WHERE r.storage_key=$2 AND o.storage_key=r.storage_key AND o.state='live'"
    " AND (o.lease_until IS NULL OR o.lease_until<=now())"
    " AND (o.manual_hold_until IS NULL OR o.manual_hold_until<=now())"
    " AND (SELECT count(*) FROM storage_object_refs WHERE storage_key=$2)=1"
    " AND ((r.owner_type='task' AND r.owner_id=$1::uuid) OR (r.owner_type='workflow'"
    " AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=$1::uuid AND w.id=r.owner_id"
    " AND w.state IN ('succeeded','failed','canceled'))))"
    " AND EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND storage_key=$2)"
    " AND NOT EXISTS(SELECT 1 FROM assets WHERE storage_key=$2 AND (task_id<>$1::uuid"
    " OR kind::text NOT IN ('audio_wav','segments_json','metadata_json')))"
    " AND NOT EXISTS(SELECT 1 FROM subtitles WHERE storage_key=$2) RETURNING 1),"
    " held AS (UPDATE storage_objects SET retain_until=GREATEST(retain_until,now()+interval '1 hour'),"
    " updated_at=now() WHERE storage_key=$2 AND EXISTS(SELECT 1 FROM gone) RETURNING 1)"
    " SELECT (SELECT count(*) FROM gone),(SELECT count(*) FROM held)";

static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const args[],
                  vr_db_result **r,vr_error *e) {
    vr_db_result_free(*r);
    *r=NULL;
    return vr_db_transaction_query(tx,sql,n,args,r,e);
}

static bool release(vr_db_pool *db,const char *task,const char *owner,size_t *count,vr_error *e) {
    vr_db_transaction *tx=NULL;
    vr_db_result *r=NULL;
    vr_cleanup_task_plan plan={0};
    bool ok=false;
    if (!vr_db_transaction_begin(db,&tx,e) ||
        !query(tx,"SET TRANSACTION ISOLATION LEVEL READ COMMITTED",0,NULL,&r,e) ||
        !query(tx,"SET LOCAL row_security=off",0,NULL,&r,e) ||
        !query(tx,"SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','2s',true)",0,NULL,&r,e) ||
        !query(tx,"SELECT 1 FROM app_settings WHERE key='orchestrator.storage_resource_cleanup'"
               " AND value_json->>'lock_owner'=$1 AND (value_json->>'lock_until')::timestamptz>clock_timestamp()"
               " FOR UPDATE",1,&owner,&r,e) || vr_db_result_rows(r)!=1 ||
        !vr_terminal_cleanup_plan_locked(tx,task,NULL,0,NULL,&plan,e)) goto done;
    if (!plan.parent_selected || !plan.parent_terminal || plan.parent_busy || !plan.reference_fence_observed ||
        !plan.native_batch_safe) goto done;
    if (!query(tx,"SELECT 1 FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' AND stopped_status IS NULL"
               " AND NOT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid AND state NOT IN"
               " ('succeeded','failed','canceled','completed','superseded'))"
               " AND NOT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid AND state='active')"
               " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid AND state<>'published')"
               " AND NOT EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid"
               " AND state NOT IN ('submitted','published','failed'))",1,&task,&r,e) || vr_db_result_rows(r)!=1) goto done;
    for (size_t i=0;i<plan.count;i++) {
        if (plan.keys[i].kind!=VR_CLEANUP_NATIVE_SNAPSHOT) continue;
        if (!query(tx,release_sql,2,(const char *const[]){task,plan.keys[i].key},&r,e)) goto done;
        const char *gone=vr_db_result_value(r,0,0,NULL), *held=vr_db_result_value(r,0,1,NULL);
        if (!gone || !held || strcmp(gone,held)) goto done;
        if (!strcmp(gone,"1")) ++*count;
    }
    if (!query(tx,"SELECT 1 FROM app_settings WHERE key='orchestrator.storage_resource_cleanup'"
               " AND value_json->>'lock_owner'=$1 AND (value_json->>'lock_until')::timestamptz>clock_timestamp()",
               1,&owner,&r,e) || vr_db_result_rows(r)!=1) goto done;
    bool unknown=false;
    ok=vr_db_transaction_commit_checked(tx,&unknown,e);
    if (!ok) fprintf(stderr,"terminal release COMMIT %s\n",unknown?"unknown; quarantine":"rejected");
    tx=NULL;
done:
    vr_db_result_free(r);
    vr_terminal_cleanup_plan_clear(&plan);
    if (tx) vr_db_transaction_rollback(tx);
    return ok;
}

static bool enabled(const char *key) {
    const char *s=getenv(key);
    return s && !strcmp(s,"true");
}

int main(int argc,char **argv) {
    unsigned char uuid[16];
    if (argc!=2 || strlen(argv[1])!=36 || !vr_agent_uuid_parse(argv[1],36,uuid) ||
        !enabled("VIDEOROLL_V2_C_TERMINAL_RELEASE") || !enabled("VIDEOROLL_V2_STANDALONE") ||
        !enabled("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY")) {
        fprintf(stderr,"Usage: %s TASK_UUID (requires VIDEOROLL_V2_C_TERMINAL_RELEASE=true, standalone native-only)\n",argv[0]);
        return 2;
    }
    vr_config cfg;
    vr_db_pool *db=NULL;
    vr_error error={0};
    if (!vr_config_load(&cfg,&error) || cfg.compat_writes_allowed || cfg.legacy_publish_allowed ||
        !vr_db_pool_open(cfg.database_url,1,5,&db,&error)) return 1;
    vr_terminal_cleanup_lease lease={0};
    const char *detail=NULL;
    size_t count=0;
    bool ok=vr_terminal_release_acquire(db,&lease,&detail,&error)==200;
    if (ok) {
        ok=release(db,argv[1],lease.owner,&count,&error);
        if (!vr_terminal_cleanup_release(db,&lease,&error)) ok=false;
    }
    vr_db_pool_close(db);
    if (!ok) {
        fprintf(stderr,"terminal release not confirmed; inspect lease and references before retry\n");
        return 1;
    }
    printf("terminal references released: %zu\n",count);
    return 0;
}
