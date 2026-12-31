#ifndef VR_SUBTITLE_ASR_WORKER_H
#define VR_SUBTITLE_ASR_WORKER_H
#include "subtitle_translation_checkpoint.h"

typedef enum { VR_ASR_TRANSCRIBE, VR_ASR_SCREEN, VR_ASR_TIMING } vr_asr_operation;

bool vr_asr_local_prepare(vr_subtitle_execution *s, int wav, const char *path, int *lease, vr_error *error);
bool vr_asr_admit(vr_subtitle_execution *s,const char *device,bool cuda,bool cold,int *slot,int *lane,vr_error *e);
bool vr_asr_guard(void *ctx,vr_error *e);
bool vr_asr_infer(vr_subtitle_execution *s, const char *path, vr_asr_operation operation, yyjson_doc **out, vr_error *error);
bool vr_asr_windows(vr_subtitle_execution *s, int wav, uint64_t bytes, double duration,
    vr_asr_overlap_cue **rows, size_t *count, char **language, vr_error *error);
bool vr_asr_is_local(const vr_external_whisper *p);
bool vr_youtube_caption_fetch(vr_db_pool *db,const vr_config *config,const char *url,const char *target,
    const char *mode,vr_storage_digest_guard guard,void *ctx,char **selection,char **cues,vr_error *e);
bool vr_subtitle_preferred_captions(vr_subtitle_execution *s,double duration,vr_asr_overlap_cue **rows,
    size_t *count,char **language,vr_error *e);
#endif
