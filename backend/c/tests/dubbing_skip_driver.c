/* Standalone probe for the private, socket-only PostgreSQL fixture. */
#include "dubbing_skip.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc,char **argv) {
    static const char prefix[]="/tmp/vr-skip-";
    char root[128],url[256];
    if (!getcwd(root,sizeof(root))||strncmp(root,prefix,sizeof(prefix)-1)||
        strlen(root)!=sizeof(prefix)-1+8||strspn(root+sizeof(prefix)-1,"abcdefghijklmnopqrstuvwxyz0123456789_")!=8)
        return 2;
    snprintf(url,sizeof(url),"host=%s/pg user=postgres dbname=postgres options='-c statement_timeout=5000'",root);
    vr_db_pool *db=NULL;
    vr_error error={0};
    bool worked=false;
    if (!vr_db_pool_open(url,1,3,&db,&error)) return 2;
    bool ok=vr_dubbing_skip_tick(db,argc>1?argv[1]:NULL,argc>2?argv[2]:NULL,&worked,&error);
    vr_db_pool_close(db);
    if (!ok) {fprintf(stderr,"%s\n",error.message);return 1;}
    printf("%d\n",worked?1:0);
    return 0;
}
