#ifndef VR_V2_YOUTUBE_MANUAL_SCAN_DRAFT_H
#define VR_V2_YOUTUBE_MANUAL_SCAN_DRAFT_H
#include "videoroll/youtube_sources.h"
typedef struct vr_v2_manual_scan_owner vr_v2_manual_scan_owner;
typedef enum {
    VR_V2_SCAN_NO_ACK=0,VR_V2_SCAN_CLAIM_UNKNOWN,VR_V2_SCAN_COMMITTED_HELD,VR_V2_SCAN_CONTINUATION_READY
} vr_v2_manual_scan_outcome;
/* Source-only force claim and metadata handoff: 200 here means the private
 * B130 phase owner was minted, NOT an HTTP ScanReport. No feed is executed.
 * B136/B166 delivery/heartbeat orchestration still needs private authority. */
int vr_v2_youtube_manual_scan_claim_draft(vr_db_pool *,const vr_v2_manual_scan_owner *,
    const char *decoded_source_uuid,const atomic_bool *,vr_v2_manual_scan_outcome *,
    vr_youtube_subscription_due **continuation,vr_error *);
bool vr_v2_youtube_manual_scan_handoff_matches(const vr_youtube_subscription_due *,const vr_v2_manual_scan_owner *,
    vr_db_pool *,const atomic_bool *,char source_uuid[37],int64_t *ttl);
#endif
