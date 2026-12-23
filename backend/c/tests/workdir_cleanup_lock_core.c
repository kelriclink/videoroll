/* TEST ONLY: shared lease row operations against disposable DB. No workdir
 * filesystem call or deletion, no HTTP activation. */
#include "videoroll/workdir_cleanup_lock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

int main(int argc,char **argv){
    if(argc<2)return 2;
    if(!strcmp(argv[1],"predicate")){
        if(argc!=5)return 2;
        printf("%d\n",vr_workdir_cleanup_lock_active(argv[2],strlen(argv[2]),strtoimax(argv[3],NULL,10),(uint32_t)strtoul(argv[4],NULL,10)));return 0;
    }
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");if(!dsn)return 2;
    vr_error e;vr_error_clear(&e);vr_db_pool *db=NULL;
    if(!vr_db_pool_open(dsn,1U,2U,&db,&e))return 2;
    vr_workdir_cleanup_lease lease={0};int status=500;const char *detail=NULL;
    if(!strcmp(argv[1],"acquire")||!strcmp(argv[1],"roundtrip")){
        status=vr_workdir_cleanup_acquire(db,&lease,&detail,&e);
        if(status==200&&!strcmp(argv[1],"roundtrip")&&!vr_workdir_cleanup_release(db,&lease,&e))status=500;
    }else if(!strcmp(argv[1],"renew")||!strcmp(argv[1],"release")){
        if(argc!=4||strlen(argv[2])>=sizeof(lease.owner)){vr_db_pool_close(db);return 2;}
        memcpy(lease.owner,argv[2],strlen(argv[2])+1U);lease.ttl_seconds=strtoimax(argv[3],NULL,10);lease.held=true;
        bool ok=!strcmp(argv[1],"renew")?vr_workdir_cleanup_renew(db,&lease,&e):vr_workdir_cleanup_release(db,&lease,&e);
        status=ok?200:e.code==VR_ERROR_CONFLICT?409:500;
    }else{vr_db_pool_close(db);return 2;}
    /* Generated synthetic owner contains only safe ASCII. No credentials. */
    printf("{\"status\":%d,\"held\":%s,\"owner\":\"%s\",\"ttl\":%lld,\"detail\":%d}\n",status,lease.held?"true":"false",lease.owner,(long long)lease.ttl_seconds,(int)e.code);
    vr_db_pool_close(db);return 0;
}
