#ifndef VIDEOROLL_SYSTEM_RESOURCE_READINESS_H
#define VIDEOROLL_SYSTEM_RESOURCE_READINESS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Dormant synthetic-only pure projections. NULL readiness input denotes
 * unavailable file; now is the caller's UTC Unix seconds. No file/GPU/DB IO.
 * Caller owns compact JSON output. Cache key is JSON string or null.
 */
bool vr_resource_cuda_project(const unsigned char *raw,size_t length,int64_t now,char **body);
bool vr_resource_intel_key_project(const unsigned char *profile,size_t profile_length,
    const unsigned char *device_env,size_t env_length,char **body);
#endif
