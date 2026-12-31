#ifndef VR_RENDER_EVENT_CACHE_PLAN_H
#define VR_RENDER_EVENT_CACHE_PLAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VR_RENDER_ASS_LIMIT (8U * 1024U * 1024U)

typedef struct {
    uint64_t *boundaries_us;
    size_t count;
    uint64_t output_frame_count;
    double savings_ratio;
    char reason[128];
} vr_render_cache_plan;

/* Maximum simultaneous state PNGs, excluding the reusable blank. Budget in bytes. */
size_t vr_render_cache_batch(uint32_t width, uint32_t height, uint64_t budget);

/* Production choice once the actual overlay dimensions are known. */
bool vr_render_cache_worthwhile(const vr_render_cache_plan *plan, uint32_t width,
    uint32_t height, uint64_t budget);

/* Returns 200 for a plan or an ineligible input, 503 for parser bounds,
 * and 500 for allocation failure. The caller owns the returned buffers. */
int vr_render_plan_event_cache(const char *text, size_t size, const char *rate,
    size_t rate_size, double duration, vr_render_cache_plan *plan);
int vr_render_prepare_band(const char *text, size_t size, uint32_t width,
    uint32_t height, char **script, size_t *script_size, uint32_t *band_height);
/* Overlapping events can stack past the estimated height in libass. */
bool vr_render_band_nonoverlapping(const char *text, size_t size);

#endif
