#ifndef VR_BILI_P2_NATIVE_PRIVATE_H
#define VR_BILI_P2_NATIVE_PRIVATE_H
#include "videoroll/bili_p2_worker_draft.h"
bool vr_bili_p2_current_actor(void *,const char *,vr_error *);
bool vr_bili_p2_current_dubbing(vr_db_transaction *,const vr_bili_p2_claim_view *,vr_error *);
#endif
