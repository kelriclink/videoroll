#ifndef VIDEOROLL_SYSTEM_RESOURCE_PROBE_H
#define VIDEOROLL_SYSTEM_RESOURCE_PROBE_H
#include <stddef.h>
#include <stdatomic.h>
typedef enum {VR_PROBE_DF,VR_PROBE_NVIDIA_GPU,VR_PROBE_NVIDIA_PROCESSES} vr_resource_probe_kind;
typedef enum {
    VR_PROBE_OK=0,VR_PROBE_UNAVAILABLE,VR_PROBE_TIMEOUT,VR_PROBE_TOO_LARGE,
    VR_PROBE_CANCELLED,VR_PROBE_BAD_UTF8
} vr_resource_probe_result;
/* Dormant synthetic-only adapter. Requires a private fixture directory and
 * namespace marker. Never resolves host PATH or invokes a real GPU.
 * On OK caller owns bounded NUL-terminated stdout, with explicit byte length.
 * On failure output is NULL and length zero. No stderr or command logs.
 */
vr_resource_probe_result vr_resource_probe_test_run(const char *fixture_bin,const char *mount_namespace,
    vr_resource_probe_kind kind,const char *path,const atomic_bool *cancelled,char **output,size_t *length);
/* Synthetic-only role projection: no cmdline read/log/return, >64KiB
 * falls back to generic rather than guessing from an incomplete sample. */
const char *vr_resource_probe_role(const unsigned char *bytes,size_t length);
#endif
