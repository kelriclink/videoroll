#ifndef VIDEOROLL_ECHO_TEXT_DIAGNOSTICS_H
#define VIDEOROLL_ECHO_TEXT_DIAGNOSTICS_H
#include <stddef.h>
#include "videoroll/error.h"
/* Dormant synthetic predecoded text progress/failure diagnostics.
 * Fictional supplied tail/full text only; no actual log, file, worker,
 * process, control, DB, retry, model, network or route. Owned JSON. */
int vr_echo_text_diagnostics(const char *raw,size_t length,char **response,vr_error *error);
#endif
