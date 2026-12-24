#ifndef VIDEOROLL_SUBTITLE_ASR_OVERLAP_H
#define VIDEOROLL_SUBTITLE_ASR_OVERLAP_H
#include <stddef.h>
#include "videoroll/error.h"
/* Dormant synthetic chunk ASR overlap reconciliation; op reconcile,
 * token_probe or tokens. Success returns owned JSON. No audio/model,
 * media, checkpoint, worker, filesystem or route. */
int vr_subtitle_asr_overlap(const char *raw,size_t length,char **response,vr_error *error);
#endif
