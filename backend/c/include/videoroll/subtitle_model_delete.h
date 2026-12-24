#ifndef VIDEOROLL_SUBTITLE_MODEL_DELETE_H
#define VIDEOROLL_SUBTITLE_MODEL_DELETE_H
#include <stdbool.h>
#include <stddef.h>
/* Gate/name rejection only, for an already matched ordinary path segment.
 * Static response body; no root/config/FS/database access or deletion. */
unsigned int vr_subtitle_model_delete_preflight(bool embedding,const char *name,size_t length,
                                                const char **body);
#endif
