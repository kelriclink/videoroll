#include "videoroll/outbox_publish_cleanup.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *url=getenv("FIXTURE_DB"),*marker=getenv("FIXTURE_MARKER");
    static const char begin[]="postgresql://postgres:",
        socket[]="@localhost/postgres?host=%2Ftmp%2Fvr-cleanup-",end[]="%2Fpg";
    vr_db_pool *pool=NULL;
    vr_db_result *r=NULL;
    vr_error e={0};
    bool ack=true;
    int rc=1;
    if (argc!=2 || !url || !marker || strncmp(url,begin,sizeof(begin)-1)) return 1;
    const char *password=url+sizeof(begin)-1;
    if (strspn(password,"0123456789abcdef")!=32 || strncmp(password+32,socket,sizeof(socket)-1)) return 1;
    const char *dir=password+32+sizeof(socket)-1;
    size_t n=strspn(dir,"abcdefghijklmnopqrstuvwxyz0123456789_");
    if (!n || strcmp(dir+n,end) || !vr_db_pool_open(url,1,2,&pool,&e)) return 1;
    if (!vr_db_query_params(pool,"SELECT 1 FROM vr_cleanup_fixture WHERE marker=$1"
            " AND inet_server_addr() IS NULL AND current_database()='postgres'",1,&marker,&r,&e) ||
        vr_db_result_rows(r)!=1) goto done;
    vr_db_result_free(r);
    r=NULL;
    if (vr_outbox_publish_cleanup(pool,argv[1],&ack,&e)) puts(ack?"ack":"skip");
    else if (!ack && e.code==VR_ERROR_CONFLICT) puts("blocked");
    else if (!ack && e.code==VR_ERROR_INTERNAL) {fprintf(stderr,"%s\n",e.message);puts("error");}
    else goto done;
    rc=0;
done:
    vr_db_result_free(r);
    vr_db_pool_close(pool);
    return rc;
}
