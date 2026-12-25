#ifndef VIDEOROLL_REMOTE_YOUTUBE_INGRESS_H
#define VIDEOROLL_REMOTE_YOUTUBE_INGRESS_H
#include "videoroll/remote_auto_youtube.h"
#include <stdint.h>

/* No listener/request/worker constructor or HTTP registration. Future
 * independently qualified H1 listener supplies exact immutable raw
 * target, ordered HeaderValue occurrences, unique immutable frame identity
 * and request generation;
 * private bounded auth/dispatch worker solely owns its capability. */
typedef struct vr_remote_listener_request vr_remote_listener_request;
typedef struct vr_remote_ingress_worker vr_remote_ingress_worker;
typedef struct vr_remote_ingress_ticket vr_remote_ingress_ticket;
typedef struct {
    unsigned status;     /* service outcome, not necessarily sent */
    char *response_json;
    size_t response_length;
    bool dispatch_attempted; /* irreversible attempt, never blind retry */
    bool deliverable;        /* exact request still live + valid reply */
} vr_remote_ingress_reply;
/* Returns 200 with sole ticket after auth/key, before any body data. A
 * restricted/H1 unqualified request returns 503 (no route activation).
 * Outer future listener must close/drain rejected frames under separately
 * qualified framing; no socket reuse is promised by this source. */
unsigned vr_remote_ingress_open(vr_remote_listener_request *,vr_remote_ingress_worker *,
    vr_remote_ingress_ticket **,vr_error *);
unsigned vr_remote_ingress_feed(vr_remote_ingress_ticket *,vr_remote_listener_request *,
    uint64_t generation,size_t offset,const void *,size_t,vr_error *);
unsigned vr_remote_ingress_seal(vr_remote_ingress_ticket *,vr_remote_listener_request *,
    uint64_t generation,vr_error *);
/* Exclusive off-reactor worker, one call per exact sealed ticket. True
 * means service dispatch attempted and status captured (not success nor
 * delivery). Fully empty result owner required (all fields zero/false);
 * invalid owner refuses and aborts without replacing even an undelivered
 * prior attempt marker. Clear only after independently recording it. Cancel/ownership loss after dispatch retains attempt marker
 * and never retries; only owned valid response can be delivered. */
bool vr_remote_ingress_execute(vr_remote_ingress_ticket *,vr_remote_ingress_worker *,
    vr_remote_ingress_reply *,vr_error *);
void vr_remote_ingress_reply_clear(vr_remote_ingress_reply *);
void vr_remote_ingress_ticket_free(vr_remote_ingress_ticket *);
#endif
