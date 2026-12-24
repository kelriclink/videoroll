#ifndef VR_SEGMENT_COUNT_FIXTURE_H
#define VR_SEGMENT_COUNT_FIXTURE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define VR_SEGMENT_FIXTURE_LIMIT 4096U
/* Fixed fictional numeric scalar classes only, no text or real segments.
 * Output arrays require VR_SEGMENT_FIXTURE_LIMIT slots. */
typedef struct {size_t length,weight;} vr_segment_count;
typedef struct {vr_segment_count count;double start,end;unsigned quality_presence;} vr_segment_projection;
bool vr_segment_chunk_counts(const unsigned *markers,size_t n,size_t max_chars,
                             vr_segment_count *out,size_t *count);
bool vr_segment_fallback_counts(const unsigned *markers,size_t n,size_t max_chars,
                                uint32_t max_seconds_ms,int64_t start_ms,int64_t end_ms,
                                int64_t duration_ms,bool decoded,unsigned quality_presence,
                                vr_segment_projection *out,size_t *count);
#endif
