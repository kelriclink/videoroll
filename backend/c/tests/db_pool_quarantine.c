/* Only invoked by db_pool_quarantine.py against its disposable database. */
#include "videoroll/db.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    const char *url=getenv("VR_TEST_OWNED_DATABASE_URL");
    assert(url&&strncmp(url,"postgresql://postgres:",22U)==0&&strstr(url,"@127.0.0.1:"));
    vr_db_pool *pool=NULL,*observer=NULL;
    vr_db_transaction *tx=NULL;
    vr_db_result *result=NULL;
    vr_error e={0};
    assert(vr_db_pool_open(url,1U,1U,&pool,&e));
    assert(vr_db_pool_open(url,1U,1U,&observer,&e));
    /* A confirmed rollback must leave the slot usable. */
    assert(vr_db_transaction_begin(pool,&tx,&e));
    assert(vr_db_transaction_rollback_checked(tx));
    tx=NULL;
    assert(vr_db_query_params(pool,"SELECT 1",0,NULL,&result,&e));
    vr_db_result_free(result); result=NULL;
    /* Kill only the connection in this fixture's isolated DB. A failed
     * rollback must quarantine it, not lease it to a different request. */
    assert(vr_db_transaction_begin(pool,&tx,&e));
    assert(vr_db_transaction_query(tx,"SELECT pg_backend_pid()::text",0,NULL,&result,&e));
    const char *pid=vr_db_result_value(result,0,0,NULL);
    assert(pid&&strlen(pid)<24U);
    char id[24]; strcpy(id,pid);
    vr_db_result_free(result); result=NULL;
    assert(vr_db_query_params(observer,"SELECT pg_terminate_backend($1::int,5000)::text",1,
        (const char *const[]){id},&result,&e));
    assert(strcmp(vr_db_result_value(result,0,0,NULL),"true")==0);
    vr_db_result_free(result); result=NULL;
    assert(!vr_db_transaction_rollback_checked(tx)); tx=NULL;
    assert(!vr_db_query_params(pool,"SELECT 1",0,NULL,&result,&e));
    assert(result==NULL&&strstr(e.message,"no usable PostgreSQL connections remain"));
    assert(vr_db_query_params(observer,"SELECT 1",0,NULL,&result,&e));
    vr_db_result_free(result);
    vr_db_pool_close(pool); vr_db_pool_close(observer);
    puts("PASS confirmed rollback, failed rollback quarantine, independent observer");
    return 0;
}
