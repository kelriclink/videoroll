#ifndef VIDEOROLL_SUBTITLE_LEGACY_CUES_H
#define VIDEOROLL_SUBTITLE_LEGACY_CUES_H
#include "videoroll/error.h"
#include <stddef.h>

/* Dormant pure legacy snapshot seconds -> typed SubtitleCue conversion.
 * Caller supplies synthetic/proven JSON bytes; storage namespace, digest,
 * task ownership and worker lease are NOT implemented here. 200 returns
 * owned JSON cue array, 400 typed validate failure, 409 legacy conflict,
 * 503 conservative input/number/shape/output hold, 500 allocation error.
 * No partial result or actual media/worker/route. */
int vr_subtitle_legacy_cues(const char *bytes,size_t length,char **response,vr_error *error);
#endif
