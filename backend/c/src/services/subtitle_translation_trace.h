#ifndef VR_SUBTITLE_TRANSLATION_TRACE_H
#define VR_SUBTITLE_TRANSLATION_TRACE_H
#include "videoroll/native_subtitle_lease.h"

typedef struct vr_translation_trace vr_translation_trace;
/* One best-effort trace per HTTP attempt. The lease is borrowed until finish. */
vr_translation_trace *vr_translation_trace_start(vr_db_pool *db,const vr_native_subtitle_lease *lease,
    const char *model,const char *operation);
void vr_translation_trace_line(vr_translation_trace *trace,const char *line,size_t length);
void vr_translation_trace_finish(vr_translation_trace *trace,bool success);
#endif
