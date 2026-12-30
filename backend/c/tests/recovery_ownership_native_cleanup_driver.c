#define _POSIX_C_SOURCE 200809L
#include "recovery_ownership_native_cleanup.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc,char **argv) {
    const char *socket = getenv("PGHOST");
    if (argc != 7 || !socket || strncmp(socket,"/tmp/vr-nc-",11) ||
        strspn(socket,"/abcdefghijklmnopqrstuvwxyz0123456789-_") != strlen(socket)) return 2;
    char conninfo[192];
    int n = snprintf(conninfo,sizeof conninfo,
        "host=%s port=5432 dbname=vr_cleanup_fixture user=postgres connect_timeout=2",socket);
    if (n <= 0 || (size_t)n >= sizeof conninfo) return 2;
    vr_cleanup_claim c = {0};
    char *const fields[] = {c.task,c.workflow,c.job,c.lease};
    for (int i=0;i<4;++i) {
        if (strlen(argv[i+1])!=36) return 2;
        memcpy(fields[i],argv[i+1],36);
    }
    c.generation = !strcmp(argv[5],"2") ? 2 : 1;
    atomic_bool cancelled = !strcmp(argv[6],"cancelled");
    vr_error e = {0}; vr_db_pool *db = NULL;
    if (!vr_db_pool_open(conninfo,1,2,&db,&e)) return 3;
    vr_nc_outcome out = VR_NC_HELD;
    bool ok = vr_native_cleanup_fixture(db,&c,&cancelled,&out,&e);
    vr_db_pool_close(db);
    printf("%d\n",(int)out);
    if (!ok) fprintf(stderr,"%s\n",e.message);
    return ok ? 0 : 1;
}
