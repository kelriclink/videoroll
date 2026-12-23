#include "videoroll/terminal_native.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    if(argc==3&&!strcmp(argv[1],"key")){
        char task[37];puts(vr_terminal_native_key_task(argv[2],strlen(argv[2]),task)?task:"-");return 0;
    }
    if(argc!=3)return 2;
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");if(!dsn)return 2;
    vr_error e;vr_error_clear(&e);vr_db_pool *db=NULL;
    if(!vr_db_pool_open(dsn,1U,2U,&db,&e))return 2;
    vr_terminal_native_report r;
    bool okay=vr_terminal_native_inspect(db,argv[1],argv[2],NULL,&r,&e);
    if(!okay){printf("ERROR %d\n",e.code);vr_db_pool_close(db);return 2;}
    printf("%d,%d,%d,%d,%d,%d,%d,%d\n",r.namespace_matches,r.parent_terminal,r.parent_busy,r.object_allowed,r.attached_receipts,r.full_receipt_snapshot,r.partial_receipt_snapshot,r.pending_ledger);
    vr_db_pool_close(db);return 0;
}
