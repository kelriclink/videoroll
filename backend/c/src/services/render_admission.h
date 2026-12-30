#ifndef VR_RENDER_ADMISSION_H
#define VR_RENDER_ADMISSION_H

#include "videoroll/storage.h"
#include <sys/types.h>
#include <time.h>

bool vr_render_memory_sample(const char *value,size_t length,struct timespec modified,
    struct timespec now,uint64_t *total,uint64_t *used);

/* The open descriptor owns the device reservation until closed. */
int vr_render_admit_vaapi(const char *root, dev_t device, const char *ticket_id,
    double estimate_seconds, unsigned capacity, vr_storage_digest_guard guard,
    void *context, vr_error *error);

int vr_render_admit_asr(const char *root, dev_t device, const char *ticket_id,
    bool int8, vr_storage_digest_guard guard, void *context, vr_error *error);
#endif
