#ifndef VIDEOROLL_AGENT_VERIFICATION_H
#define VIDEOROLL_AGENT_VERIFICATION_H

#include "videoroll/json.h"

/* Pure verification policy only. Caller is responsible for obtaining current
 * approved evidence and fencing any future durable writes. No auto-approval.
 * The reason string borrows the input document, with explicit byte length. */
typedef struct {
    bool supported, context_consistent, should_write, should_auto_approve;
    double confidence;
    const char *reason;
    size_t reason_length;
    unsigned char evidence_ids[5][16];
    size_t evidence_count;
} vr_agent_verification;

bool vr_agent_uuid_parse(const char *text, size_t length,
                          unsigned char out[16]);
bool vr_agent_verification_decision(const vr_json_document *raw,
                                    const unsigned char (*allowed)[16],
                                    size_t allowed_count,
                                    vr_agent_verification *out, vr_error *error);
bool vr_agent_verification_accepted(const vr_agent_verification *decision);

#endif
