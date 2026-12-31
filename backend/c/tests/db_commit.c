#include "videoroll/db.h"
#include <stdio.h>
#include <string.h>

int main(int argc,char **argv) {
    if (argc!=2) return 2;
    vr_db_pool *db=NULL;
    vr_db_transaction *tx=NULL;
    vr_db_result *rows=NULL;
    vr_error error;
    int rc=1;
    if (!vr_db_pool_open(argv[1],1U,5U,&db,&error)) goto done;
    if (!vr_db_transaction_begin(db,&tx,&error) ||
        !vr_db_transaction_query(tx,"CREATE TEMP TABLE commit_tag_test(value integer)",0,NULL,&rows,&error)) goto done;
    vr_db_result_free(rows);rows=NULL;
    if (!vr_db_transaction_query(tx,"INSERT INTO commit_tag_test VALUES(1)",0,NULL,&rows,&error)) goto done;
    vr_db_result_free(rows);rows=NULL;
    if (!vr_db_transaction_commit_owned(&tx,&error) || tx!=NULL) goto done;
    if (!vr_db_transaction_begin(db,&tx,&error) ||
        !vr_db_transaction_query(tx,"INSERT INTO commit_tag_test VALUES(2)",0,NULL,&rows,&error)) goto done;
    vr_db_result_free(rows);rows=NULL;
    if (vr_db_transaction_query(tx,"SELECT 1/0",0,NULL,&rows,&error)) goto done;
    /* Real PostgreSQL emits PGRES_COMMAND_OK with ROLLBACK tag here. */
    if (vr_db_transaction_commit_owned(&tx,&error) || tx!=NULL) goto done;
    vr_db_transaction_rollback_owned(&tx); /* Shared cleanup after failed COMMIT. */
    if (!vr_db_transaction_begin(db,&tx,&error) ||
        !vr_db_transaction_query(tx,"INSERT INTO commit_tag_test VALUES(3)",0,NULL,&rows,&error)) goto done;
    vr_db_result_free(rows);rows=NULL;
    vr_db_transaction_rollback_owned(&tx);
    if (tx!=NULL) goto done;
    if (!vr_db_query_params(db,"SELECT count(*)::text FROM commit_tag_test",0,NULL,&rows,&error)) goto done;
    size_t n;
    const char *value=vr_db_result_value(rows,0U,0U,&n);
    if (value==NULL || strcmp(value,"1")!=0) goto done;
    rc=0;
done:
    vr_db_result_free(rows);
    vr_db_transaction_rollback_owned(&tx);
    if (db!=NULL) vr_db_pool_close(db);
    if (rc==0) puts("PASS owned COMMIT success/rejection and ROLLBACK clear the caller's slot");
    return rc;
}
