#ifndef VIDEOROLL_SAU_DIRECT_ADMISSION_H
#define VIDEOROLL_SAU_DIRECT_ADMISSION_H
#include "videoroll/db.h"
/* Dormant native direct canonical input/admission subset.
 * No HTTP dispatch. Caller must ensure native-only authorization and
 * isolation. The core never launches a worker or reads credentials.
 * Returned response and error text follow the qualified original branch.
 * Unsupported shapes return 501 without any DB write. */
int vr_sau_direct_admission(vr_db_pool *db,const char *path_platform,
    const char *json,size_t length,char **response,vr_error *error);
/* Pure original SAU metadata normalizer, same bounded canonical subset as
 * direct native admission. No credential, review or DB action. */
int vr_sau_normalize_meta_prepared(const char *platform,const char *json,size_t length,char **metadata,vr_error *);
#endif
