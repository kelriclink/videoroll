#ifndef VR_ASR_GEOMETRY_FIXTURE_H
#define VR_ASR_GEOMETRY_FIXTURE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Offline fictional geometry, identity-key presence, and equality diagnostics.
 * No model, endpoint, media, metadata, ASR, checkpoint contents or recovery. */
typedef struct {bool local,cloudflare,groq,external_options;} vr_asr_virtual_flags;
typedef struct {double duration,window,overlap,stride;size_t count;bool direct,wav;} vr_asr_virtual_geometry;
typedef struct {double start,seconds;uint64_t offset_ms;} vr_asr_virtual_slot;
bool vr_asr_geometry_fixture(int64_t duration_ms,vr_asr_virtual_flags flags,vr_asr_virtual_geometry *out);
bool vr_asr_geometry_slot(const vr_asr_virtual_geometry *geometry,size_t index,vr_asr_virtual_slot *out);
/* local shape: 0 missing,1 null,2 nonobject,3 object missing engine,
 * 4 literal openvino,5 other fixed string,6 nonstring.
 * presence bits 0..3 are original four keys; bit4 is preserved recognition marker. */
bool vr_asr_identity_fixture(unsigned local_shape,unsigned presence,unsigned *projected);
/* All equality inputs are small fictional marker numbers. 0 miss,1 hit,2 legacy-only. */
bool vr_asr_equality_fixture(uint32_t revision,uint64_t cached_offset,uint64_t offset,
                            unsigned marker,unsigned semantic,unsigned legacy,unsigned *result);
#endif
