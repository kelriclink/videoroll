#ifndef VIDEOROLL_SUBTITLE_INTEL_HARDWARE_H
#define VIDEOROLL_SUBTITLE_INTEL_HARDWARE_H
#include "videoroll/error.h"
#include <stdatomic.h>
/* Read-only, bounded DRM sysfs diagnostic. The configured native runtime
 * device-query subprocess remains intentionally unsupported. */
int vr_subtitle_intel_hardware_read(const atomic_bool *cancelled,char **response,vr_error *error);
#endif
