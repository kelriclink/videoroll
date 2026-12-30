#ifndef VIDEOROLL_SAU_DIRECT_ADMISSION_H
#define VIDEOROLL_SAU_DIRECT_ADMISSION_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Native durable admission. It never launches a worker or reads credentials. */
int vr_sau_direct_admission(vr_db_pool *db,const char *path_platform,
    const char *json,size_t length,char **response,vr_error *error);
unsigned vr_sau_direct_http(vr_db_pool *,bool external_publisher,const char *platform,
    const char *json,size_t length,const atomic_bool *,char **response,bool *plain);
/* Pure original SAU metadata normalizer, same bounded canonical subset as
 * direct native admission. No credential, review or DB action. */
int vr_sau_normalize_meta_prepared(const char *platform,const char *json,size_t length,char **metadata,vr_error *);
#endif
