#ifndef VIDEOROLL_SUBTITLE_DICTIONARY_H
#define VIDEOROLL_SUBTITLE_DICTIONARY_H
#include "videoroll/db.h"

/* Read-only original dictionary management projections. */
bool vr_dictionary_sources(vr_db_pool *db, const char *enabled, const char *term,
                            const char *limit, char **response, vr_error *error);
bool vr_dictionary_entries(vr_db_pool *db, const char *const filters[8],
                            char **response, vr_error *error);
const char *vr_dictionary_presets(void);
#endif
