#ifndef VR_SUBTITLE_STANDALONE_ADMISSION_H
#define VR_SUBTITLE_STANDALONE_ADMISSION_H
#include "videoroll/db.h"
/* Only the existing standalone subtitle/jobs mode0 endpoint uses these. */
bool vr_standalone_normalize(const char *body,size_t length,char **normalized,size_t *n,vr_error *e);
bool vr_standalone_latest(vr_db_transaction *tx,const char *task,const char *overrides,vr_db_result **row,vr_error *e);
bool vr_standalone_prior(const vr_db_result *row,bool compare,bool *match,vr_error *e);
bool vr_standalone_insert(vr_db_transaction *tx,const char *task,const char *overrides,bool selective,vr_db_result **row,vr_error *e);
int vr_standalone_receipt(vr_db_pool *db,const char *flow,bool selective,char **body,vr_error *e);
#endif
