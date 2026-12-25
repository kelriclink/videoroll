#ifndef VIDEOROLL_EGRESS_FETCH_LIFECYCLE_H
#define VIDEOROLL_EGRESS_FETCH_LIFECYCLE_H
#include "videoroll/egress_policy.h"
#include "videoroll/egress_fetch_response.h"
#include <stdatomic.h>

/* Dormant synthetic transport lifecycle. No actual resolver, HTTP client,
 * socket, authentication token or listener in this API. Never treat its
 * candidate/pin output as an authority to dial. Sole owner serializes calls. */
typedef struct vr_egress_lifecycle vr_egress_lifecycle;
typedef struct {
    bool trusted_raw_target, ordered_internal_auth, isolated_synthetic_events;
} vr_egress_lifecycle_gate;
typedef enum {
    VR_EGRESS_LIFE_NEEDS_ANSWERS=0,VR_EGRESS_LIFE_NEEDS_PEER_HEADERS,
    VR_EGRESS_LIFE_BODY,VR_EGRESS_LIFE_LIMIT_STOP,VR_EGRESS_LIFE_COMPLETE,VR_EGRESS_LIFE_FAILED
} vr_egress_life_state;
typedef enum {VR_EGRESS_END_EOF=0,VR_EGRESS_END_LIMIT_ABORT,VR_EGRESS_END_FAILURE} vr_egress_end;
/* Borrowed immutable inspection only, valid until next state transition.
 * Payload contains ONLY sanitized outbound fields; target is validated syntax. */
typedef struct {
    const vr_egress_target *target;
    const vr_egress_fetch_field *fields;
    size_t field_count;
    const struct sockaddr_storage *pin; /* NULL until all answers validated */
    int64_t remaining_ms;
    unsigned hop;
} vr_egress_hop_view;

bool vr_egress_lifecycle_begin(const vr_egress_lifecycle_gate *,const char *,size_t,
    vr_egress_lifecycle **,vr_egress_fetch_error *);
vr_egress_life_state vr_egress_lifecycle_state(const vr_egress_lifecycle *);
bool vr_egress_lifecycle_hop(vr_egress_lifecycle *,vr_egress_hop_view *,vr_egress_fetch_error *);
/* Synthetic complete DNS answer list, or no list for a literal. */
bool vr_egress_lifecycle_answers(vr_egress_lifecycle *,unsigned hop,const struct sockaddr_storage *,size_t,vr_egress_fetch_error *);
/* Only after pinned verified peer and complete final response headers. For
 * HTTPS the synthetic event must assert the original host/CA check; this
 * is NOT a transport verifier. Redirect clears pin and requires new answers. */
bool vr_egress_lifecycle_headers(vr_egress_lifecycle *,unsigned hop,const struct sockaddr_storage *peer,
    bool original_authority_verified,unsigned status,const vr_egress_response_field *,size_t,vr_egress_fetch_error *);
bool vr_egress_lifecycle_chunk(vr_egress_lifecycle *,unsigned hop,const unsigned char *,size_t,vr_egress_fetch_error *);
bool vr_egress_lifecycle_finish(vr_egress_lifecycle *,unsigned hop,vr_egress_end,vr_egress_fetch_error *);
/* JSON projection has existing {"status":200,"response":...} test wrapper.
 * Transfer ownership once (caller frees); no pointer to internal buffer. */
bool vr_egress_lifecycle_take(vr_egress_lifecycle *,char **,vr_egress_fetch_error *);
void vr_egress_lifecycle_cancel(vr_egress_lifecycle *);
void vr_egress_lifecycle_free(vr_egress_lifecycle *);
/* Dormant real transport source; hard false, absent private owner, no route. */
bool vr_egress_fetch_execute_draft(const char *,size_t,const atomic_bool *,char **,vr_egress_fetch_error *);
#endif
