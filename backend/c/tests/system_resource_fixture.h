#ifndef VIDEOROLL_SYSTEM_RESOURCE_FIXTURE_H
#define VIDEOROLL_SYSTEM_RESOURCE_FIXTURE_H
#include "videoroll/system_resource_cache.h"
#include "videoroll/system_resource_envelope.h"
typedef struct vr_resource_test_fixture vr_resource_test_fixture;
/* Private synthetic mount marker and namespace verification mandatory. */
vr_resource_test_fixture *vr_resource_test_fixture_new(const char *root,const char *bin,const char *mount_ns,uint64_t cores,bool real_clock);
int64_t vr_resource_test_fixture_clock(void *);
void vr_resource_test_fixture_set_time(vr_resource_test_fixture *,int64_t now);
vr_resource_cache *vr_resource_test_fixture_cache(vr_resource_test_fixture *,unsigned int capacity);
const char *vr_resource_test_fixture_body(const vr_resource_test_fixture *,uint64_t token);
/* Only inspect after successful handle poll or after cache drain. */
void vr_resource_test_fixture_counts(const vr_resource_test_fixture *,unsigned int *full,unsigned int *nv);
void vr_resource_test_fixture_free(vr_resource_test_fixture *);
#endif
