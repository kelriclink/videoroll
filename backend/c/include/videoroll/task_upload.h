#ifndef VIDEOROLL_TASK_UPLOAD_H
#define VIDEOROLL_TASK_UPLOAD_H

#include "videoroll/db.h"

#include <stddef.h>

typedef struct vr_task_upload vr_task_upload;

int vr_task_upload_begin(vr_db_pool *database, const char *storage_root,
                         const char *ffmpeg_binary, const char *ffprobe_binary,
                         const char *task_id, const char *kind,
                         const char *content_type, vr_task_upload **upload,
                         const char **detail);
int vr_task_upload_feed(vr_task_upload *upload, const void *data, size_t length,
                        const char **detail);
int vr_task_upload_finish(vr_task_upload *upload, char **response,
                          size_t *response_length, const char **detail);
void vr_task_upload_abort(vr_task_upload *upload);

#endif
