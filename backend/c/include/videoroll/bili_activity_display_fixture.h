#ifndef VIDEOROLL_BILI_ACTIVITY_DISPLAY_FIXTURE_H
#define VIDEOROLL_BILI_ACTIVITY_DISPLAY_FIXTURE_H
#include <stddef.h>
#include <stdint.h>

/* Dormant synthetic public display/lexical diagnostics only. Inputs are
 * fictional markers; no actual catalogue/creator IDs/account/eligibility,
 * requests, external URLs, model selection, persistence or live routes. */
typedef struct { const char *data; size_t length; } vr_bili_activity_display_text;
/* One already-decoded fictional public catalogue row; JSON null means omitted.
 * pc_url/pc_cover are inert text only. No page discovery or deduplication. */
int vr_bili_activity_display_row(vr_bili_activity_display_text raw, int64_t virtual_now,
    char **json, const char **detail);
/* Bounded, qualified lexical diagnostic, not semantic/activity selection. */
int vr_bili_activity_display_relevance(vr_bili_activity_display_text name,
    vr_bili_activity_display_text subject, char **json, const char **detail);
/* Ordered synthetic discovery text markers only, never a search request. */
int vr_bili_activity_display_terms(vr_bili_activity_display_text title,
    const vr_bili_activity_display_text *tags, size_t tag_count, char **json, const char **detail);
#endif
