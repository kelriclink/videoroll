#ifndef VR_REALTIME_LOGIN_READ_H
#define VR_REALTIME_LOGIN_READ_H
#include "videoroll/db.h"
/* Dormant read projection, built only for private synthetic fixture.
 * 200 -> owned JSON array, 503 -> conservative unqualified hold,
 * 500 -> invalid stored value/query failure. No partial batch body. */
unsigned vr_realtime_login_read(vr_db_pool *,char **body,size_t *length,vr_error *);
#endif
