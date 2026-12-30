#ifndef VIDEOROLL_EGRESS_FETCH_HTTP_H
#define VIDEOROLL_EGRESS_FETCH_HTTP_H
#include "videoroll/egress_fetch_contract.h"
#include <stdatomic.h>

/* Called only by the standalone listener after internal token validation.
 * Transfer a successful JSON response to the caller. */
bool vr_egress_fetch_http(const char *,size_t,const atomic_bool *,char **,vr_egress_fetch_error *);
#endif
