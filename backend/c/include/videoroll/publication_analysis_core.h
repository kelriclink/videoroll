#ifndef VIDEOROLL_PUBLICATION_ANALYSIS_CORE_H
#define VIDEOROLL_PUBLICATION_ANALYSIS_CORE_H
#include <stddef.h>

/* Dormant synthetic-only preparation and response sanitation. The caller
 * supplies already selected title/description, optional segment JSON and
 * already SQL-ordered vocabulary. No filesystem, DB, model or publication.
 * 501 denotes an explicit conservative migration qualification hold. */
typedef struct { const char *data;size_t length; } vr_analysis_text;
int vr_publication_analysis_prepare(vr_analysis_text title,vr_analysis_text description,
    vr_analysis_text segments,const vr_analysis_text *vocabulary,size_t count,
    char **plan_json,const char **detail);
int vr_publication_analysis_response(vr_analysis_text envelope,char **result_json,
    const char **detail);
#endif
