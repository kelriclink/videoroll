#ifndef VIDEOROLL_SUBTITLE_PROVIDERS_H
#define VIDEOROLL_SUBTITLE_PROVIDERS_H
#include "videoroll/db.h"

/* Read-only native V1 provider catalog; never returns stored key material. */
int vr_subtitle_provider_catalog(vr_db_pool *db,char **response,
                                const char **detail,vr_error *error);
/* Guarded config writes only. Do not connect to model endpoints. */
int vr_subtitle_provider_create(vr_db_pool *db,const char *body,size_t length,char **response,const char **detail,vr_error *error);
int vr_subtitle_provider_update(vr_db_pool *db,const char *provider_id,const char *body,size_t length,char **response,const char **detail,vr_error *error);
int vr_subtitle_provider_delete(vr_db_pool *db,const char *provider_id,char **response,const char **detail,vr_error *error);
#endif
