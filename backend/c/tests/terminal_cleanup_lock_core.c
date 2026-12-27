/* Test-only terminal lease client. It never touches storage files. */
#include "videoroll/terminal_cleanup_lock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc,char **argv){
    if(argc<2)return 2;
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");
    if(!dsn)return 2;
    vr_error e;vr_error_clear(&e);
    vr_db_pool *db=NULL;
    if(!vr_db_pool_open(dsn,1U,2U,&db,&e))return 2;
    vr_terminal_cleanup_lease lease={0};
    const char *detail=NULL;int status=500;
    if(!strcmp(argv[1],"acquire")||!strcmp(argv[1],"double")){
        status=vr_terminal_cleanup_acquire(db,&lease,&detail,&e);
        if(status==200&&!strcmp(argv[1],"double")){
            int again=vr_terminal_cleanup_acquire(db,&lease,&detail,&e);
            status=again==409&&lease.held&&vr_terminal_cleanup_release(db,&lease,&e)?200:500;
        }
    }else if(!strcmp(argv[1],"renew")&&argc==4&&strlen(argv[2])<sizeof(lease.owner)){
        memcpy(lease.owner,argv[2],strlen(argv[2])+1U);
        lease.held=true;
        lease.ttl_seconds=strtoll(argv[3],NULL,10);
        status=vr_terminal_cleanup_renew(db,&lease,&e)?200:409;
    }else if(!strcmp(argv[1],"release")&&argc==3&&strlen(argv[2])<sizeof(lease.owner)){
        memcpy(lease.owner,argv[2],strlen(argv[2])+1U);
        lease.held=true;
        status=vr_terminal_cleanup_release(db,&lease,&e)?200:500;
    }else{vr_db_pool_close(db);return 2;}
    printf("{\"status\":%d,\"held\":%s,\"uncertain\":%s,\"owner\":\"%s\",\"ttl\":%lld}\n",
        status,lease.held?"true":"false",lease.uncertain?"true":"false",
        lease.owner,(long long)lease.ttl_seconds);
    vr_db_pool_close(db);return 0;
}
