#ifndef VIDEOROLL_H1_BROWSER_READ_DRAFT_H
#define VIDEOROLL_H1_BROWSER_READ_DRAFT_H
#include "videoroll/subtitle_browser_gateway.h"
#include "videoroll/error.h"
#include <stdint.h>
struct evhttp_request;
typedef struct vr_h1_read_capture vr_h1_read_capture;
typedef struct vr_h1_read_ticket vr_h1_read_ticket;
typedef struct vr_h1_read_worker vr_h1_read_worker;
/* A plan is not a handler authority or response; no gateway constructor is
 * exposed. Exact raw bytes are private owned scratch, never log/return them.
 * Zero-init, then clear only after recording the one-use worker outcome. */
typedef struct {
    bool handled,auth_attempted,authenticated;
    unsigned status;
    size_t target_length,method_length;
    char raw_target[VR_SUBTITLE_GATEWAY_TARGET_CAP+1U],method[5];
    vr_browser_gateway_plan plan;
} vr_h1_read_result;
/* Capture on exact owned evhttp loop; classify on independent off-loop
 * worker, no req access. No constructors or listener wiring, hard false. */
unsigned vr_h1_read_observe(struct evhttp_request *,vr_h1_read_capture *,int64_t deadline,
    vr_h1_read_ticket **,vr_error *);
bool vr_h1_read_classify(vr_h1_read_ticket **,vr_h1_read_worker *,vr_h1_read_result *,vr_error *);
void vr_h1_read_discard(vr_h1_read_ticket **);
void vr_h1_read_result_clear(vr_h1_read_result *);
#endif
