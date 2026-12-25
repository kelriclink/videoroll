#ifndef VIDEOROLL_SAU_LOGIN_PROCESS_DRAFT_H
#define VIDEOROLL_SAU_LOGIN_PROCESS_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/types.h>
/* Source-only private operator boundary. No public caller or registry issuer. */
typedef struct vr_sau_login_process vr_sau_login_process;
typedef struct {
    int executable_fd,cwd_fd,cookies_fd,lock_fd;
    struct stat executable,cwd,cookies,lock;
    unsigned timeout_ms;
    /* Exact configured DISPLAY; headless env is set to "true" only if absent. */
    const char *display,*douyin_headless;
} vr_sau_login_runtime;
typedef struct {
    bool (*prepare)(void *,vr_sau_login_runtime *,vr_error *);
    bool (*release_runtime)(void *,vr_sau_login_runtime *,vr_error *);
    bool (*current_runtime)(void *,const vr_sau_login_runtime *,vr_error *);
    bool (*claim_reaper)(void *,const char *session_id,void **,vr_error *);
    bool (*current_reaper)(void *,void *,const char *session_id,vr_error *);
    void (*release_reaper)(void *,void *);
    bool (*attach_parked)(void *,pid_t,const char *session_id,vr_error *);
    bool (*prove_terminal)(void *,pid_t,const char *session_id,vr_error *);
    /* Prove this session's exact leaf is owned (created during containment);
     * absent-before alone cannot establish provenance. */
    bool (*cookie_owner)(void *,const char *session_id,int directory_fd,
                         const char *leaf,const struct stat *,vr_error *);
    /* Qualified private canonicalizer (Rust serde storage_state contract).
     * Output malloc-owned dbplain:v1: buffer, wiped locally; no logging. */
    bool (*canonical)(void *,const unsigned char *,size_t,char **,size_t *,vr_error *);
    void *context;
} vr_sau_login_process_operator;
typedef enum {
    VR_LOGIN_PROCESS_HELD,VR_LOGIN_PROCESS_EMPTY,VR_LOGIN_PROCESS_SETTLED,
    VR_LOGIN_PROCESS_SETTLED_RETAINED,VR_LOGIN_PROCESS_UNKNOWN_RETAINED
} vr_sau_login_process_result;
/* On uncertainty opaque ownership remains; never retry an existing owner. */
vr_sau_login_process_result vr_sau_login_process_tick_draft(
    vr_db_pool *,const vr_sau_login_process_operator *,const atomic_bool *,
    vr_sau_login_process **,vr_error *);
#endif
