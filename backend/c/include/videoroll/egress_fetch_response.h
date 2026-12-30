#ifndef VIDEOROLL_EGRESS_FETCH_RESPONSE_H
#define VIDEOROLL_EGRESS_FETCH_RESPONSE_H
#include "videoroll/egress_fetch_contract.h"
/* Offline response projection, only synthetic bytes. No socket, URL join,
 * redirect authorization or transport. Header names are HTTP tokens and
 * values raw bytes as exposed by original reqwest HeaderMap. */
typedef struct {const char *name;size_t name_len;const unsigned char *value;size_t value_len;} vr_egress_response_field;
typedef struct {
    unsigned char *bytes;
    size_t used,limit;
    bool truncated;
} vr_egress_response_body;
bool vr_egress_response_body_init(vr_egress_response_body *,size_t limit);
/* Append only up to limit. Exact capacity is not truncated until a
 * subsequent nonempty chunk arrives. Caller stops on truncated. */
bool vr_egress_response_body_append(vr_egress_response_body *,const unsigned char *,size_t);
void vr_egress_response_body_clear(vr_egress_response_body *);
/* Header-only admission shared by projection and staged body reader.
 * Location is a borrowed raw span and must be revalidated, never dialed. */
typedef enum {VR_EGRESS_HEADERS_BODY=0,VR_EGRESS_HEADERS_EMPTY,VR_EGRESS_HEADERS_REDIRECT} vr_egress_headers_plan;
bool vr_egress_response_header_plan(unsigned status,const vr_egress_response_field *,size_t,
    unsigned hop,unsigned max_redirects,vr_egress_headers_plan *,const vr_egress_response_field **location,vr_egress_fetch_error *);
/* JSON test result {"status":200,"response": original DTO} or
 * {"status":0,"location": raw ASCII Location}; the latter is only a
 * proposal, not validated redirect/new target. Error via static detail. */
bool vr_egress_response_project(unsigned status,const char *url,size_t url_len,
    const vr_egress_response_field *,size_t count,unsigned hop,unsigned max_redirects,
    const vr_egress_response_body *,char **json,vr_egress_fetch_error *);
/* Standalone HTTP returns the original DTO without the fixture wrapper. */
bool vr_egress_response_http(unsigned status,const char *url,size_t url_len,
    const vr_egress_response_field *,size_t count,unsigned hop,unsigned max_redirects,
    const vr_egress_response_body *,char **json,vr_egress_fetch_error *);
#endif
