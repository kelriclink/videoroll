/* Test-only transaction client for terminal pending receipts. */
#include "videoroll/terminal_pending.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    if(argc!=3)return 2;
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");
    if(!dsn)return 2;
    vr_error e;vr_error_clear(&e);vr_db_pool *db=NULL;vr_db_transaction *tx=NULL;
    if(!vr_db_pool_open(dsn,1U,2U,&db,&e)||!vr_db_transaction_begin(db,&tx,&e))return 2;
    bool ok=vr_terminal_pending_record(tx,argv[2],&e);
    if(ok&&!strcmp(argv[1],"commit")){ok=vr_db_transaction_commit(tx,&e);tx=NULL;}
    if(tx)vr_db_transaction_rollback(tx);
    printf("{\"ok\":%s}\n",ok?"true":"false");
    vr_db_pool_close(db);return 0;
}
