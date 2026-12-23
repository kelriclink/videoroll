#ifndef VIDEOROLL_EGRESS_FETCH_VALIDATE_ONLY_H
#define VIDEOROLL_EGRESS_FETCH_VALIDATE_ONLY_H
#include "videoroll/egress_fetch_contract.h"
/* Offline validation result only. Never admits network. 501 means
 * syntactic validation passed but resolver/transport are unavailable.
 * Do not link into live ingress until raw framing/admission reviewed. */
vr_egress_fetch_error vr_egress_fetch_validate_only(const char *,size_t);
#endif
