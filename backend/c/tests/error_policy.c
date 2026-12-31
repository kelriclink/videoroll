/* Offline: cc -std=c11 -ffunction-sections -fdata-sections -Wl,--gc-sections
 * -Iinclude -Ithird_party/yyjson/src tests/error_policy.c src/services/render_input.c src/app/error.c
 * -o /tmp/vr-error-policy && /tmp/vr-error-policy (from backend/c). */
#include "../src/services/task_upload.c"
#include "../src/services/render_input.h"
#include <assert.h>

/* Drive the actual private commit_asset boundary without starting HTTP. */
static enum { ROLLED_BACK, ROLLBACK_LOST, COMMIT_LOST, RESPONSE_LOST } mode;
struct vr_db_transaction { bool open; } transaction;

bool vr_db_transaction_begin(vr_db_pool *pool,vr_db_transaction **tx,vr_error *e) {
    (void)pool;(void)e;
    assert(!transaction.open);transaction.open=true;*tx=&transaction;return true;
}
bool vr_db_transaction_query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],
                             vr_db_result **r,vr_error *e) {
    (void)sql;(void)n;(void)p;(void)r;assert(tx->open);
    if(mode==COMMIT_LOST||mode==RESPONSE_LOST)return true;
    vr_error_set(e,VR_ERROR_QUERY_CANCELED,"57014");vr_error_mark_database(e);return false;
}
bool vr_db_transaction_rollback_checked(vr_db_transaction *tx) {
    assert(tx->open);tx->open=false;return mode==ROLLED_BACK;
}
bool vr_db_transaction_commit_checked(vr_db_transaction *tx,bool *unknown,vr_error *e) {
    assert(tx->open);tx->open=false;*unknown=mode==COMMIT_LOST;
    if(*unknown){vr_error_set(e,VR_ERROR_INTERNAL,"lost reply");e->db_fault=VR_DB_FAULT_COMMIT_UNKNOWN;}
    return !*unknown;
}
bool vr_db_query_params(vr_db_pool *db,const char *sql,int n,const char *const p[],
                        vr_db_result **r,vr_error *e) {
    (void)db;(void)sql;(void)n;(void)p;(void)r;assert(mode==RESPONSE_LOST);
    vr_error_set(e,VR_ERROR_QUERY_CANCELED,"57014");return false;
}
size_t vr_db_result_rows(const vr_db_result *r){(void)r;return 1;}
const char *vr_db_result_value(const vr_db_result *r,size_t row,size_t col,size_t *len){
    (void)r;(void)row;(void)col;(void)len;return "t";
}
void vr_db_result_free(vr_db_result *r){(void)r;}

int main(void) {
    vr_error e={.code=VR_ERROR_QUERY_CANCELED};
    vr_render_database_error(&e);
    assert(e.code==VR_ERROR_UNAVAILABLE&&vr_error_is_database_failure(&e));
    assert(vr_error_is_retryable(&e)&&!vr_error_consumes_attempt(&e));
    vr_error_set(&e,VR_ERROR_INTERNAL,"damaged video");
    assert(!vr_error_is_database_failure(&e)&&vr_error_consumes_attempt(&e));
    vr_render_database_error(&e);
    assert(e.code==VR_ERROR_UNAVAILABLE&&!vr_error_is_retryable(&e));
    vr_error_set(&e,VR_ERROR_LOCK_BUSY,"busy");vr_render_database_error(&e);
    assert(e.code==VR_ERROR_UNAVAILABLE&&vr_error_policy(&e)==VR_ACTION_BACKOFF);
    e.db_fault=VR_DB_FAULT_CONNECTION;assert(vr_error_policy(&e)==VR_ACTION_RECONNECT);
    e.db_fault=VR_DB_FAULT_COMMIT_UNKNOWN;
    assert(vr_error_requires_reconciliation(&e)&&!vr_error_is_retryable(&e)&&!vr_error_consumes_attempt(&e));
    vr_error_set_io(&e,VR_ERROR_INTERNAL,ENOSPC,"disk full");assert(vr_error_policy(&e)==VR_ACTION_PAUSE);
    vr_error_set(&e,VR_ERROR_RATE_LIMITED,"429");assert(vr_error_policy(&e)==VR_ACTION_DEFER);
    vr_error_set(&e,VR_ERROR_STOPPING,"stop");assert(vr_error_policy(&e)==VR_ACTION_RETURN);
    vr_error_clear(&e);assert(vr_error_policy(&e)==VR_ACTION_NONE);
    for(mode=ROLLED_BACK;mode<=RESPONSE_LOST;mode++){
        vr_task_upload upload={.kind=TASK_UPLOAD_COVER,.file_id="fixture"};
        char *response=NULL;size_t length=0;const char *detail=NULL;
        int status=commit_asset(&upload,"fixture",1,"digest",&response,&length,&detail);
        assert(!transaction.open&&status==(mode==ROLLED_BACK?503:500));
        assert(upload.outcome==(mode==COMMIT_LOST?VR_ARTIFACT_UNKNOWN:
               mode==RESPONSE_LOST?VR_ARTIFACT_COMMITTED:VR_ARTIFACT_ABORTED));
    }
    puts("PASS error policy, render classification and four upload transaction outcomes");
}
