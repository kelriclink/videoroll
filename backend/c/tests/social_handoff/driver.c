/* Offline driver only: no transport, no configuration loader, no database URL
 * input. Use a fresh private working directory and its marked PG test socket. */
#define _POSIX_C_SOURCE 200809L
#include "../../src/app/social_handoff.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    vr_db_pool *pool;
    unsigned calls, status;
    const char *mode;
} fixture;

static bool one(vr_db_pool *pool, const char *sql, int n, const char *const args[]) {
    vr_error e={0};
    vr_db_result *r=NULL;
    bool ok=vr_db_query_params(pool,sql,n,args,&r,&e) && vr_db_result_rows(r)==1;
    vr_db_result_free(r);
    return ok;
}

static unsigned fake_post(void *ctx, const char *path, const char *body, size_t length,
                          char *reply, size_t capacity, size_t *written) {
    fixture *f=ctx;
    const char *args[]={path,body};
    /* Single-slot pool: this also proves the dispatch is durably committed
     * and that the callback does not run under any transaction or row lock. */
    if (++f->calls!=1 || strlen(body)!=length || !one(f->pool,
        "SELECT 1 FROM vr2_social_publish_intents i JOIN fixture x ON x.intent=i.id"
        " WHERE i.state='dispatching' AND i.dispatched_at IS NOT NULL AND i.sau_job_id IS NULL"
        " AND x.path=$1 AND x.expected=$2::jsonb FOR UPDATE OF i NOWAIT",2,args)) exit(8);
    if (!strcmp(f->mode,"crash")) _exit(12);
    if (!strcmp(f->mode,"wait")) {
        puts("committed");
        fflush(stdout);
    }
    if (!strcmp(f->mode,"lost") && !one(f->pool,
        "UPDATE vr2_social_publish_intents SET updated_at=clock_timestamp(),last_error='other owner'"
        " WHERE id=(SELECT intent FROM fixture) RETURNING id",0,NULL)) exit(9);
    *written=fread(reply,1,capacity,stdin);
    if (ferror(stdin)) exit(10);
    if (fgetc(stdin)!=EOF) *written=capacity+1;
    return f->status;
}

int main(int argc, char **argv) {
    char root[88],conn[288];
    struct stat st;
    const char *marker=getenv("VR_HANDOFF_FIXTURE_MARKER");
    if (argc!=3 || !marker || strlen(marker)!=24 || !getcwd(root,sizeof root) ||
        strspn(root,"/0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_ ")!=strlen(root) ||
        !strstr(root,"/vr-handoff-") || stat(root,&st) || (st.st_mode&0777)!=0700 || st.st_uid!=geteuid() ||
        lstat("pg/.s.PGSQL.5432",&st) || !S_ISSOCK(st.st_mode)) return 2;
    (void)snprintf(conn,sizeof conn,"host='%s/pg' port=5432 user=postgres dbname=postgres passfile='%s/no-passfile'",root,root);
    fixture f={.mode=argv[1],.status=(unsigned)strtoul(argv[2],NULL,10)};
    vr_error e={0};
    if (!vr_db_pool_open(conn,1,1,&f.pool,&e) ||
        !one(f.pool,"SELECT 1 FROM fixture WHERE marker=$1 AND inet_server_addr() IS NULL",1,&marker)) return 3;
    vr_config cfg={.social_publish_allowed=strcmp(f.mode,"disabled")!=0,
        .social_publisher_url=!strcmp(f.mode,"origin")?"http://127.0.0.1:18087@unexpected":"http://127.0.0.1:18087",
        .legacy_internal_secret=!strcmp(f.mode,"short")?"short":"fixture-secret-never-sent",
        .storage_root=root,.social_storage_root=!strcmp(f.mode,"root")?"/":root};
    vr_social_handoff_result result=vr_social_handoff_tick(f.pool,&cfg,!strcmp(f.mode,"none")?NULL:fake_post,&f);
    vr_db_pool_close(f.pool);
    const char *names[]={"held","idle","recorded","unknown","unresolved","stale"};
    printf("%s %u\n",names[result],f.calls);
    return 0;
}
