#ifndef VR_SAU_H1_IMPORT_H
#define VR_SAU_H1_IMPORT_H
#include "videoroll/config.h"
#include "videoroll/sau_canonical_policy.h"
#include <stdatomic.h>
#include <stdint.h>
typedef struct vr_sau_owned_db vr_sau_owned_db;
typedef enum {
    VR_SAU_DB_HELD, VR_SAU_DB_BUSY_LOGIN_ACK, VR_SAU_DB_BUSY_JOB_ACK,
    VR_SAU_DB_COMMIT_UNKNOWN, VR_SAU_DB_COMMITTED_HELD, VR_SAU_DB_COMMITTED
} vr_sau_db_outcome;
/* Exclusive startup-owned, one-attempt connection. Closed on every admitted
 * attempt, regardless of outcome. No reconnect, pooling or arbitrary SQL. */
vr_sau_owned_db *vr_sau_owned_db_open(const char *,const char *,const char *,vr_error *);
bool vr_sau_owned_db_close(vr_sau_owned_db *);
vr_sau_db_outcome vr_sau_db_import_owned(vr_sau_owned_db *,const char *,const char *,const char *,
    int64_t,const atomic_bool *,const atomic_bool *,char **,vr_error *);
vr_sau_canonical_result vr_sau_import_secret_checked(const unsigned char *,size_t,char **,size_t *,const char **);
/* Consumes an exclusive pre-opened exact loopback listener. This separate
 * entry never extends the normal libwebsockets SAU ingress. */
int vr_h1_owned_sau_import_run(int,const vr_config *,bool,const char *,const char *,const atomic_bool *,vr_error *);
#endif
