#ifndef VIDEOROLL_EGRESS_INGRESS_DRAFT_H
#define VIDEOROLL_EGRESS_INGRESS_DRAFT_H
#include "videoroll/egress_fetch_contract.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* No constructor, listener, socket or route. Future qualified standalone
 * listener solely owns each immutable request/frame evidence and cancellation
 * through the lifetime of the body ticket/worker. No client proof flags. */
typedef struct vr_egress_listener_request vr_egress_listener_request;
typedef struct vr_egress_ingress_ticket vr_egress_ingress_ticket;
typedef struct {unsigned status;char *body;size_t length;} vr_egress_ingress_reply;
/* One use per request, authorization before body allocation/consume.
 * Failure returns static detail and no ticket; outer listener closes/drains
 * only according to separately reviewed frame ownership. */
bool vr_egress_ingress_open(vr_egress_listener_request *,vr_egress_ingress_ticket **,vr_egress_fetch_error *);
bool vr_egress_ingress_feed(vr_egress_ingress_ticket *,const unsigned char *,size_t,vr_egress_fetch_error *);
bool vr_egress_ingress_seal(vr_egress_ingress_ticket *,vr_egress_fetch_error *);
/* Seal transfers sole ticket ownership to a future bounded worker.
 * The worker may run it once; no HTTP event loop call. Request cancellation
 * object and owner must outlive ticket until worker completes and frees it.
 * Static error on false; only an actual transport DTO on true. */
bool vr_egress_ingress_execute(vr_egress_ingress_ticket *,vr_egress_ingress_reply *,vr_egress_fetch_error *);
void vr_egress_ingress_reply_clear(vr_egress_ingress_reply *);
void vr_egress_ingress_ticket_free(vr_egress_ingress_ticket *);
#endif
