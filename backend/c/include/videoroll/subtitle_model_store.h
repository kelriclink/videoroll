#ifndef VIDEOROLL_SUBTITLE_MODEL_STORE_H
#define VIDEOROLL_SUBTITLE_MODEL_STORE_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdint.h>
#include <pthread.h>

/* Called after the formal subtitle route has authenticated. Runs off the reactor. */
int vr_subtitle_model_remove(vr_db_pool *, pthread_mutex_t *, bool embedding,
    const char *name, const atomic_bool *, char **body);
int vr_subtitle_model_download(vr_db_pool *, pthread_mutex_t *, bool embedding,
    const char *request, size_t length, const atomic_bool *, char **body, bool *plain);
typedef struct vr_model_upload vr_model_upload;
#define VR_MODEL_ZIP_WIRE_MAX UINT64_C(21474836480)
#define VR_MODEL_MULTIPART_MAX (VR_MODEL_ZIP_WIRE_MAX + UINT64_C(1048576))
bool vr_model_upload_name(const char *input, char out[65]);
bool vr_model_upload_enabled(void);
int vr_model_upload_open(const char *name, const atomic_bool *, vr_model_upload **, const char **detail);
int vr_model_upload_write(vr_model_upload *, const void *, size_t, const char **detail);
int vr_model_upload_install(vr_model_upload *, char **body, const char **detail);
void vr_model_upload_close(vr_model_upload *);
#endif
