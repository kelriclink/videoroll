#ifndef VIDEOROLL_SUBTITLE_INTEL_HARDWARE_H
#define VIDEOROLL_SUBTITLE_INTEL_HARDWARE_H
#include "videoroll/error.h"
#include <stdatomic.h>
/* Read-only DRM metadata and bounded configured native device-query IPC. */
int vr_subtitle_intel_hardware_read(const atomic_bool *cancelled,char **response,vr_error *error);
#endif