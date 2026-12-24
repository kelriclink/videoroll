#ifndef VIDEOROLL_BILIBILI_TAG_RESOLUTION_CORE_H
#define VIDEOROLL_BILIBILI_TAG_RESOLUTION_CORE_H
#include <stdbool.h>
#include <stddef.h>

/* Dormant offline core, only inert synthetic snapshots. No provider,
 * persistence, publication or live HTTP. 501 means unqualified input.
 * Returned seven-field audit owns the resolved tags and source. */
typedef struct { const char *data; size_t length; } vr_bili_tag_text;
int vr_bili_tag_resolution(const vr_bili_tag_text *explicit_tags,
    size_t explicit_count, bool automatic, bool external,
    vr_bili_tag_text analysis, vr_bili_tag_text recommendation,
    char **audit_json, const char **detail);
#endif
