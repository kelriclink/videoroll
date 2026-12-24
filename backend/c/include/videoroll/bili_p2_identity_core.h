#ifndef VIDEOROLL_BILI_P2_IDENTITY_CORE_H
#define VIDEOROLL_BILI_P2_IDENTITY_CORE_H
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
/* Dormant synthetic P2 read predicates. A boolean is not real identity
 * proof, admission, state transition, permission or evidence of publication. */
typedef struct {const char *data;size_t length;} vr_p2_identity_text;
typedef enum {VR_P2_INITIAL,VR_P2_SECOND,VR_P2_AFTER} vr_p2_identity_mode;
typedef struct {
    int64_t aid,uploaded_cid,new_cid,historical_cid;
    bool has_uploaded,has_historical;
    vr_p2_identity_text historical_bvid,operator_evidence;
} vr_p2_identity_snapshot;
int vr_bili_p2_identity_read(vr_p2_identity_mode mode,vr_p2_identity_text current,
    vr_p2_identity_text previous,const vr_p2_identity_snapshot *snapshot,bool *result,const char **detail);
#endif
