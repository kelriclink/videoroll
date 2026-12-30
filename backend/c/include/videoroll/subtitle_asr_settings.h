#ifndef VIDEOROLL_SUBTITLE_ASR_SETTINGS_H
#define VIDEOROLL_SUBTITLE_ASR_SETTINGS_H
#include "videoroll/db.h"
#include "videoroll/json.h"
/* Effective options shared by the settings API and the native worker. */
bool vr_subtitle_asr_project(vr_json_document *out,const vr_json_document *stored,
    bool preserve_reals,vr_error *error);
/* Pure selected external ASR option view; caller supplies projected
 * original nested external_whisper fields, no key/catalog access. */
bool vr_subtitle_asr_external_diagnostic_view(const char *raw,size_t length,char **response,vr_error *);
bool vr_subtitle_asr_settings_read(vr_db_pool *db,char **response,vr_error *error);
bool vr_subtitle_runtime_settings_read(vr_db_pool *db,char **response,vr_error *error);
int vr_subtitle_asr_settings_write(vr_db_pool *db,const char *body,size_t length,
                                   char **response,const char **detail,vr_error *error);
#endif
