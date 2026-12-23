/* Dormant proof fixture: never deletes; explicit synthetic root and db only. */
#include "videoroll/workdir_maintenance.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    if(argc!=3)return 2;
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");if(!dsn)return 2;
    vr_error e;vr_error_clear(&e);vr_db_pool *db=NULL;
    if(!vr_db_pool_open(dsn,1U,2U,&db,&e))return 2;
    vr_workdir_cleanup_lease lease={0};const char *detail=NULL;
    atomic_bool cancelled=false;vr_workdir_candidate *c=NULL;
    int status=vr_workdir_cleanup_acquire(db,&lease,&detail,&e);
    char *report=NULL;
    bool captured=status==200&&vr_workdir_candidate_begin(db,&lease,argv[1],argv[2],&cancelled,&c,&report,&e);
    printf("%d %d\n",status,captured);fflush(stdout);
    if(captured){
        puts(report);fflush(stdout);
        char action[32]={0};
        if(fgets(action,sizeof(action),stdin)==NULL)atomic_store(&cancelled,true);
        if(!strcmp(action,"cancel\n"))atomic_store(&cancelled,true);
        if(!strcmp(action,"reacquire\n")){
            if(!vr_workdir_cleanup_release(db,&lease,&e)||vr_workdir_cleanup_acquire(db,&lease,&detail,&e)!=200)return 2;
        }
        vr_error_clear(&e);
        bool passed=vr_workdir_candidate_recheck(db,&lease,c,&cancelled,&e);
        printf("%d %d %d\n",passed,lease.held,e.code);fflush(stdout);
    }
    free(report);vr_workdir_candidate_free(c);
    if(lease.held || lease.owner[0])vr_workdir_cleanup_release(db,&lease,&e);
    vr_db_pool_close(db);
    return 0;
}
