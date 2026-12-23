#ifndef VIDEOROLL_AGENT_VERIFICATION_H
#define VIDEOROLL_AGENT_VERIFICATION_H

#include "videoroll/json.h"

/* Pure verification policy only. Caller is responsible for obtaining current
 * approved evidence and fencing any future durable writes. No auto-approval.
 * Input is bounded model JSON bytes (not the provider envelope). Result owns
 * the reason with explicit byte length, including embedded NUL. */
#define VR_AGENT_VERIFICATION_MAX_BYTES (256U * 1024U)
#define VR_AGENT_VERIFICATION_MAX_EVIDENCE 5U
typedef struct {
    bool supported, context_consistent, should_write, should_auto_approve;
    double confidence;
    char reason[4801];
    size_t reason_length;
    unsigned char evidence_ids[VR_AGENT_VERIFICATION_MAX_EVIDENCE][16];
    size_t evidence_count;
} vr_agent_verification;

bool vr_agent_uuid_parse(const char *text, size_t length,
                          unsigned char out[16]);
bool vr_agent_verification_decision(const char *raw, size_t raw_length,
                                    const unsigned char (*allowed)[16],
                                    size_t allowed_count,
                                    vr_agent_verification *out, vr_error *error);
bool vr_agent_verification_accepted(const vr_agent_verification *decision);

#endif
