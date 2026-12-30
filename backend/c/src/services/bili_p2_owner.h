#ifndef VR_BILI_P2_OWNER_H
#define VR_BILI_P2_OWNER_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdint.h>
/* Private creator archive GET. Credentials remain inside the transport. */
int vr_bili_p2_owner_matches(vr_db_pool *db,vr_db_transaction *tx,const vr_config *cfg,
    int64_t aid,int64_t p2_cid,int64_t p1_cid,const char *p1_bvid,const char *account,
    const char *fingerprint,const char *binding,const atomic_bool *cancel,vr_error *err);
#endif
