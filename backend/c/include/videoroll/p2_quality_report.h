#ifndef VIDEOROLL_P2_QUALITY_REPORT_H
#define VIDEOROLL_P2_QUALITY_REPORT_H
#include <stddef.h>
#include "videoroll/error.h"
/* Dormant synthetic timeline_lexical_v1 diagnostic only. Supplied fictional
 * cue/transcript data; no actual captions, media, model, assets, DB,
 * admission, publish or route. Owned JSON diagnostic, not approval. */
int vr_p2_quality_report(const char *raw,size_t length,char **response,vr_error *error);
#endif
