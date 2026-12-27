/* Test-only keyset page client against disposable PostgreSQL. */
#include "videoroll/terminal_cleanup_page.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    if(argc!=1&&argc!=3)return 2;
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");
    if(!dsn)return 2;
    vr_error error;vr_error_clear(&error);
    vr_db_pool *db=NULL;
    if(!vr_db_pool_open(dsn,1U,2U,&db,&error))return 2;
    vr_terminal_cleanup_page page={0};
    bool ok=vr_terminal_cleanup_page_read(db,argc==3?argv[1]:NULL,argc==3?argv[2]:NULL,NULL,&page,&error);
    if(ok){
        printf("{\"rows\":[");
        for(size_t i=0;i<page.count;i++)
            printf("%s{\"id\":\"%s\",\"updated\":\"%s\",\"has_rows\":%s}",i?",":"",
                   page.rows[i].id,page.rows[i].updated,page.rows[i].has_rows?"true":"false");
        puts("]}");
    }else printf("{\"error\":%d}\n",error.code);
    vr_db_pool_close(db);return 0;
}
