#ifndef VIDEOROLL_SYSTEM_RESOURCE_FULL_SAMPLER_H
#define VIDEOROLL_SYSTEM_RESOURCE_FULL_SAMPLER_H
#include "videoroll/system_resource_local_sampler.h"
#include "videoroll/system_resource_envelope.h"
/* Dormant fixture-only composition, not a live complete resource provider.
 * Caller retains all immutable data and trusted roots until worker drain.
 * Nonlocal data comes only from synthetic supplied specimens. An enabled
 * Intel cache key must exactly match the supplemental metadata key.
 * supplemental.local must be NULL; only the trusted collector supplies CPU.
 */
typedef struct {
    vr_resource_local_sampler local;
    vr_resource_envelope_input supplemental;
    const char *df_root,*df_media,*media_path;
} vr_resource_full_fixture;
vr_resource_cache *vr_resource_full_fixture_create(unsigned capacity,const vr_resource_full_fixture *);
#endif
