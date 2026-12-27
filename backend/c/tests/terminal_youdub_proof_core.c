/* Test-only read/lock proof; never starts a process or deletes media. */
#include "videoroll/terminal_youdub.h"
#include <stdio.h>
#include <stdlib.h>
int main(void){
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");
    if(!dsn)return 2;
    vr_error e;vr_error_clear(&e);vr_db_pool *db=NULL;
    if(!vr_db_pool_open(dsn,3U,2U,&db,&e))return 2;
    vr_terminal_youdub_page page={0};size_t ready=0;bool ok=vr_terminal_youdub_candidates(db,NULL,&page,&e);
    for(size_t i=0;ok&&i<page.count;i++){
        vr_db_transaction *tx=NULL;
        ok=vr_terminal_youdub_lock(db,&page.rows[i],NULL,&tx,&e);
        if(tx){ready++;vr_db_transaction_rollback(tx);}
    }
    printf("{\"ok\":%s,\"candidates\":%zu,\"ready\":%zu}\n",
           ok?"true":"false",page.count,ready);
    vr_db_pool_close(db);return ok?0:1;
}
