#ifndef VR_V2_AUTO_YOUTUBE_PRIVATE_H
#define VR_V2_AUTO_YOUTUBE_PRIVATE_H
#include "videoroll/v2_auto_youtube_draft.h"
bool vr_v2_import_admit(vr_v2_auto_youtube_owner *,vr_db_pool *,const atomic_bool *,vr_v2_import_result *,vr_error *);
bool vr_v2_import_read_permitted(vr_v2_auto_youtube_owner *,vr_db_pool *,const atomic_bool *,const vr_v2_import_result *);
bool vr_v2_import_read_fence(vr_v2_auto_youtube_owner *,vr_db_pool *,const atomic_bool *,const vr_v2_import_result *,vr_db_transaction *,vr_error *);
const char *vr_task_info_detail_projection_sql(void);
#endif
