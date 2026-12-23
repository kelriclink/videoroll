#ifndef VR_TEST_EGRESS_FETCH_FIXTURE_H
#define VR_TEST_EGRESS_FETCH_FIXTURE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
/* Never installed or linked to the application. Caller owns curl global
 * init/cleanup and must verify private network before admission. */
bool vr_egress_fixture_private_net(const char *parent,const char *expected);
char *vr_egress_fixture_http(const char *raw,size_t n,const atomic_bool *cancel);
#endif
