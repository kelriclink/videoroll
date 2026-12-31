#define _POSIX_C_SOURCE 200809L
#include "background_worker.h"
#include "videoroll/agent_verification.h"
#include "videoroll/bilibili_native_queue.h"
#include "videoroll/config.h"
#include "videoroll/outbox_dispatch_native.h"
#include "videoroll/publish_batch_settle.h"
#include "videoroll/publish_skip.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>

static volatile sig_atomic_t stopping;
/* Atomic bool is lock-free on the supported native build target. */
_Static_assert(ATOMIC_BOOL_LOCK_FREE==2,"publish stop signal needs a lock-free atomic");
static atomic_bool bili_stopping;

static void stop(int signo) {
    (void)signo;
    stopping=1;
    atomic_store(&bili_stopping,true);
}

static bool enabled(const char *key) {
    const char *value=getenv(key);
    return value && strcmp(value,"true")==0;
}

int vr_publish_batch_settle_main(const char *task_id, const char *batch_id) {
    const char *role="publish-batch-settle";
    unsigned char uuid[16];
    if (strlen(task_id)!=36U || !vr_agent_uuid_parse(task_id,36U,uuid) ||
        strlen(batch_id)!=36U || !vr_agent_uuid_parse(batch_id,36U,uuid)) {
        (void)fprintf(stderr,"%s requires hyphenated TASK_ID and BATCH_ID UUIDs\n",role);
        return 2;
    }
    if (!enabled("VIDEOROLL_V2_C_PUBLISH_BATCH_SETTLE") || !enabled("VIDEOROLL_V2_STANDALONE") ||
        !enabled("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY") || !enabled("VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH")) {
        (void)fprintf(stderr,"%s requires VIDEOROLL_V2_C_PUBLISH_BATCH_SETTLE=true and standalone native-only mixed-publish mode\n",role);
        return 2;
    }
    vr_config config;
    vr_error error={0};
    vr_db_pool *db=NULL;
    if (!vr_config_load(&config,&error)) {
        (void)fprintf(stderr,"%s configuration: %s\n",role,error.message);
        return 2;
    }
    if (!vr_db_pool_open(config.database_url,1U,5U,&db,&error)) {
        (void)fprintf(stderr,"%s database setup failed (code %d)\n",role,(int)error.code);
        return 1;
    }
    bool changed=false;
    bool ok=vr_publish_batch_settle(db,task_id,batch_id,&changed,&error);
    vr_db_pool_close(db);
    if (!ok) {
        if (error.code==VR_ERROR_LOCK_BUSY)
            (void)fprintf(stderr,"%s lock busy; settlement not confirmed\n",role);
        else
            (void)fprintf(stderr,"%s did not confirm settlement (code %d)\n",role,(int)error.code);
        return 1;
    }
    (void)printf("mixed publish batch settled: %s\n",changed?"yes":"no");
    return 0;
}

static bool idle(unsigned seconds, const sigset_t *signals) {
    sigset_t old;
    if (sigprocmask(SIG_BLOCK,signals,&old)) return false;
    const struct timespec delay={.tv_sec=(time_t)seconds};
    bool ok=stopping || pselect(0,NULL,NULL,NULL,&delay,&old)>=0 || errno==EINTR;
    return sigprocmask(SIG_SETMASK,&old,NULL)==0 && ok;
}

int vr_background_worker_main(bool outbox) {
    const char *role=outbox?"outbox-worker":"publish-worker";
    bool bili=!outbox&&enabled("VIDEOROLL_V2_C_BILIBILI_WORKER");
    bool subs=!outbox&&enabled("VIDEOROLL_V2_C_BILIBILI_SUBTITLE_WORKER");
    bool p2=!outbox&&enabled("VIDEOROLL_V2_C_BILIBILI_P2_WORKER");
    bool skip=!outbox&&enabled("VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER");
    const char *flag=outbox?"VIDEOROLL_V2_C_OUTBOX_WORKER":bili?"VIDEOROLL_V2_C_BILIBILI_WORKER":
        subs?"VIDEOROLL_V2_C_BILIBILI_SUBTITLE_WORKER":p2?"VIDEOROLL_V2_C_BILIBILI_P2_WORKER":"VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER";
    vr_config config;
    vr_error error={0};
    if (!enabled(flag) || !enabled("VIDEOROLL_V2_STANDALONE") ||
        !enabled("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY")) {
        (void)fprintf(stderr,"%s requires %s=true and standalone native-only mode\n",role,flag);
        return 2;
    }
    if (!vr_config_load(&config,&error)) {
        (void)fprintf(stderr,"%s configuration: %s\n",role,error.message);
        return 2;
    }
    if((bili||subs||p2)&&!config.native_bilibili_allowed){
        (void)fprintf(stderr,"%s requires VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI=true for Bilibili execution\n",role);
        return 2;
    }
    if(subs&&!config.native_bilibili_subtitles){
        (void)fprintf(stderr,"%s requires native Bilibili subtitles enabled\n",role);
        return 2;
    }
    sigset_t signals;
    struct sigaction action={.sa_handler=stop,.sa_flags=SA_RESTART};
    if (sigemptyset(&signals) || sigemptyset(&action.sa_mask) ||
        sigaddset(&signals,SIGTERM) || sigaddset(&signals,SIGINT) ||
        sigaction(SIGTERM,&action,NULL) || sigaction(SIGINT,&action,NULL) ||
        sigprocmask(SIG_UNBLOCK,&signals,NULL)) {
        perror("background worker signal setup");
        return 1;
    }
    vr_db_pool *db=NULL;
    int status=0;
    unsigned next=0;
    (void)fprintf(stderr,"%s started (batch=%d skip=%d subtitles=%d p2=%d direct=%d)\n",
                  role,outbox,skip,subs,p2,bili);
    while (!stopping) {
        bool worked=false;
        unsigned delay=config.worker_poll_seconds;
        bool ok=db || vr_db_pool_open(config.database_url,1U,5U,&db,&error);
        if(ok&&!stopping&&outbox)ok=vr_outbox_dispatch_native_tick_until_stopped(db,&stopping,&worked,&error);
        /* Stop after one claim, but resume after that role even on failure.
         * Sleep only after a full empty pass or a failed tick. */
        for (unsigned n=0; !outbox && ok && !stopping && !worked && n<4; ++n) {
            unsigned current=next;
            next=(next+1U)%4U;
            switch (current) {
            case 0: if (skip) ok=vr_publish_skip_tick(db,&worked,&error); break;
            case 1: if (subs) ok=vr_bili_subtitle_native_tick(db,&config,&bili_stopping,&worked,&error); break;
            case 2: if (p2) ok=vr_bili_p2_native_tick(db,&config,&bili_stopping,&worked,&error); break;
            case 3: if (bili) ok=vr_bilibili_native_tick(db,&config,&bili_stopping,&worked,&error); break;
            }
        }
        if (!ok) {
            /* A failed delivery can be a rejected row, not a broken DB
             * session. Keep a healthy pool so the bounded sweep can resume. */
            if (db && outbox && !stopping) {
                vr_db_result *probe=NULL;
                vr_error probe_error={0};
                ok=vr_db_query_params(db,"SELECT 1",0,NULL,&probe,&probe_error);
                vr_db_result_free(probe);
            }
            (void)fprintf(stderr,"%s iteration failed (code %d), %s in 5s\n",role,(int)error.code,
                          ok?"retrying":"reconnecting");
            if (!ok && db) {
                vr_db_pool_close(db);
                db=NULL;
            }
            delay=5U;
        } else if (worked) {
            continue;
        }
        if (!idle(delay,&signals)) {
            perror("background worker wait");
            status=1;
            break;
        }
    }
    if (db) vr_db_pool_close(db);
    return status;
}
