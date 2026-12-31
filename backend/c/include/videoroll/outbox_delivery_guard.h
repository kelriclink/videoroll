#ifndef VIDEOROLL_OUTBOX_DELIVERY_GUARD_H
#define VIDEOROLL_OUTBOX_DELIVERY_GUARD_H
#include "videoroll/db.h"
#include <string.h>

#define VR_DELIVERY_ADMISSIBLE \
    " length(e.operation_key) BETWEEN 1 AND 230" \
    " AND e.last_error IS DISTINCT FROM 'existing operation requires reconciliation'"
#define VR_DELIVERY_INTENT "'c.outbox.intent.'||e.operation_key"

/* A single-connection worker cannot write a quarantine record after losing
 * its socket. Persist a per-operation intent first; consume it atomically
 * with ACK/effects. An interrupted attempt never expires automatically. */
typedef struct {
    vr_db_result *intent;
    const char *key, *token;
} vr_delivery_guard;

static inline bool vr_delivery_begin(vr_db_pool *db,const char *event,const char *handler,
                                     vr_delivery_guard *g,vr_db_transaction **tx,vr_error *e) {
    static const char claim[] =
        "INSERT INTO app_settings(key,value_json)"
        " SELECT " VR_DELIVERY_INTENT ",jsonb_build_object('event',id,'token',gen_random_uuid(),'pid',pg_backend_pid())"
        " FROM outbox_events e WHERE id=$1::uuid AND task_name=$2 AND status='native_pending'"
        " AND available_at<=now() AND " VR_DELIVERY_ADMISSIBLE
        " ON CONFLICT(key) DO NOTHING RETURNING substr(key,length('c.outbox.intent.')+1),value_json->>'token'";
    vr_db_result *r=NULL;
    if (!vr_db_transaction_begin(db,tx,e)) return false;
    bool ok=vr_db_transaction_query(*tx,"SELECT set_config('lock_timeout','250ms',true),"
        "set_config('statement_timeout','2s',true),set_config('row_security','off',true)",0,NULL,&r,e) &&
        vr_db_transaction_query(*tx,claim,2,(const char *const[]){event,handler},&g->intent,e);
    /* A concurrent duplicate may still need an ACK after the first event.
     * Wait only for admission, never steal or expire a durable intent. */
    for (int i=0;ok && !vr_db_result_rows(g->intent) && i<8;i++) {
        vr_db_result_free(r);r=NULL;
        ok=vr_db_transaction_query(*tx,
            "SELECT pg_sleep(0.01) FROM outbox_events e WHERE e.id=$1::uuid AND e.task_name=$2"
            " AND e.status='native_pending' AND e.available_at<=now()"
            " AND " VR_DELIVERY_ADMISSIBLE
            " AND NOT EXISTS(SELECT 1 FROM app_settings a WHERE a.key=" VR_DELIVERY_INTENT
            " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity p WHERE p.pid::text=a.value_json->>'pid'))",
            2,(const char *const[]){event,handler},&r,e);
        if (!ok || !vr_db_result_rows(r)) break;
        vr_db_result_free(g->intent);g->intent=NULL;
        ok=vr_db_transaction_query(*tx,claim,2,(const char *const[]){event,handler},&g->intent,e);
    }
    vr_db_result_free(r);
    if (!ok) vr_db_transaction_rollback(*tx);
    else {
        bool unknown=false;
        ok=vr_db_transaction_commit_checked(*tx,&unknown,e);
        if (unknown) vr_error_set(e,VR_ERROR_INTERNAL,"outbox intent unknown; quarantine and reconcile original operation");
    }
    *tx=NULL;
    if (!ok || !vr_db_result_rows(g->intent)) return ok;
    g->key=vr_db_result_value(g->intent,0,0,NULL);
    g->token=vr_db_result_value(g->intent,0,1,NULL);
    return g->key && g->token && vr_db_transaction_begin(db,tx,e);
}

static inline bool vr_delivery_end(vr_db_pool *db,vr_db_transaction *tx,vr_delivery_guard *g,
                                   bool commit,vr_error *e) {
    static const char clear[]="DELETE FROM app_settings WHERE key='c.outbox.intent.'||$1 AND value_json->>'token'=$2";
    const char *args[]={g->key,g->token};
    vr_db_result *r=NULL;
    unsigned long n=0;
    bool unknown=false,ok=false;
    if (commit && vr_db_transaction_query(tx,clear,2,args,&r,e) && vr_db_result_affected_rows(r,&n) && n==1) {
        ok=vr_db_transaction_commit_checked(tx,&unknown,e);
    } else {
        unknown=!vr_db_transaction_rollback_checked(tx);
    }
    vr_db_result_free(r);
    if (!ok && !unknown) {
        /* Clear only our own intent, and only after proven rollback. */
        vr_error ignored={0};
        r=NULL;
        if (!vr_db_query_params(db,clear,2,args,&r,&ignored) || !vr_db_result_affected_rows(r,&n) || n!=1) unknown=true;
        vr_db_result_free(r);
    }
    if (unknown) vr_error_set(e,VR_ERROR_INTERNAL,"outbox outcome unknown; quarantine and reconcile original operation");
    return ok;
}
#endif
