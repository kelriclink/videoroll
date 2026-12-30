/* Standalone probe for the private, socket-only PostgreSQL fixture. */
#include "dubbing_worker.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

bool vr_worker_reconcile_exhausted_youdub(vr_db_pool *,unsigned long *,vr_error *);

int main(void) {
    static const char prefix[]="/tmp/vr-exhaust-";
    char root[128],url[256];
    if (!getcwd(root,sizeof(root))||strncmp(root,prefix,sizeof(prefix)-1)||
        strlen(root)!=sizeof(prefix)-1+8||strspn(root+sizeof(prefix)-1,"abcdefghijklmnopqrstuvwxyz0123456789_")!=8)
        return 2;
    snprintf(url,sizeof(url),"host=%s/pg user=postgres dbname=postgres options='-c statement_timeout=5000'",root);
    vr_db_pool *db=NULL;
    vr_error error={0};
    unsigned long changed=0;
    if (!vr_db_pool_open(url,1,3,&db,&error)) return 2;
    bool ok=vr_worker_reconcile_exhausted_youdub(db,&changed,&error);
    vr_db_pool_close(db);
    if (!ok) {fprintf(stderr,"%s\n",error.message);return 1;}
    printf("%lu\n",changed);
    return 0;
}
