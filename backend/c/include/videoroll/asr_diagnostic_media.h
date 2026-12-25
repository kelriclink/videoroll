#ifndef VR_ASR_DIAGNOSTIC_MEDIA_H
#define VR_ASR_DIAGNOSTIC_MEDIA_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
/* Fixed synthetic silence only. No input filename, real media, device or
 * arbitrary subprocess. Actual codec/write only with dormant ASR guard. */
#define VR_ASR_WAV_BYTES 32044U
bool vr_asr_silence_wav(uint8_t out[VR_ASR_WAV_BYTES]);
bool vr_asr_silence_flac(const atomic_bool *cancel,uint8_t **out,size_t *length);
#endif
