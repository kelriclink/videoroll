#ifndef VR_SUBTITLE_EXTERNAL_LEDGER_H
#define VR_SUBTITLE_EXTERNAL_LEDGER_H

#include "subtitle_external_output.h"
#include <stdatomic.h>
#include <time.h>

typedef struct {
    vr_db_pool *db;
    const vr_config *config;
    vr_native_subtitle_lease lease;
    vr_external_subtitle_profile profile;
    struct timespec checked;
    atomic_bool *wave_cancel;
    unsigned window_progress;
    bool paused,stale,db_failed,commit_uncertain;
    /* Borrowed from the tick until output publication; never commit before registration. */
    struct {
        const vr_asr_overlap_cue *source,*target;
        const char *domain;
        size_t count;
    } pending_memory;
} vr_subtitle_execution;

typedef struct {
    size_t completed,batches,translated,rows,reused,parallelism;
} vr_translation_progress;

bool vr_subtitle_report_progress(vr_subtitle_execution *s,unsigned percent,
    const vr_translation_progress *stats,vr_error *error);

bool vr_subtitle_check(vr_subtitle_execution *s,bool force,vr_error *error);
bool vr_subtitle_guard(void *context,vr_error *error);
bool vr_subtitle_record_assignment(vr_subtitle_execution *s,vr_error *error);
bool vr_subtitle_mirror_start(vr_subtitle_execution *s,vr_error *error);
typedef enum {
    VR_SUBTITLE_LOG_START, VR_SUBTITLE_LOG_EXTRACT, VR_SUBTITLE_LOG_AUDIO_REUSED,
    VR_SUBTITLE_LOG_AUDIO_READY, VR_SUBTITLE_LOG_ASR, VR_SUBTITLE_LOG_ASR_REUSED,
    VR_SUBTITLE_LOG_ASR_RETRY, VR_SUBTITLE_LOG_OUTPUT, VR_SUBTITLE_LOG_NO_SPEECH,
    VR_SUBTITLE_LOG_FAILURE
} vr_subtitle_log_stage;
void vr_subtitle_log(vr_subtitle_execution *s,vr_subtitle_log_stage stage);
void vr_subtitle_log_window(vr_subtitle_execution *s,vr_subtitle_log_stage stage,unsigned index,unsigned count);
bool vr_subtitle_audio_reuse(vr_subtitle_execution *s,int *fd,uint64_t *size,vr_error *error);
bool vr_subtitle_audio_publish(vr_subtitle_execution *s,vr_storage_new_stream **stream,
    const char *key,const char *digest,uint64_t size,int *fd,vr_error *error);
bool vr_subtitle_save_checkpoint(vr_subtitle_execution *s,const char *key,
    const char *bytes,size_t length,vr_error *error);
bool vr_subtitle_publish_output(vr_subtitle_execution *s,const vr_subtitle_output *out,vr_error *error);

#endif
