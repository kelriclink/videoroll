#ifndef VIDEOROLL_SUBTITLE_KNOWLEDGE_REBUILD_PREFLIGHT_H
#define VIDEOROLL_SUBTITLE_KNOWLEDGE_REBUILD_PREFLIGHT_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
/* Pure typed and pre-load business validation. The caller supplies only
 * the existing write gate; this function has no config/DB/FS/model access.
 * A valid enabled rebuild always returns 501. Owned response. */
int vr_subtitle_knowledge_rebuild_preflight(const char *body,size_t length,
    bool writes_enabled,const atomic_bool *cancelled,char **response,bool *plain);
#include <stdint.h>
typedef struct {char *item_type,*status;int64_t limit;} vr_knowledge_rebuild_input;
void vr_knowledge_rebuild_input_clear(vr_knowledge_rebuild_input *);
/* Same typed extraction/validation, owned input on 200; no effect. */
int vr_knowledge_rebuild_parse(const char *body,size_t length,bool writes_enabled,
    const atomic_bool *cancelled,vr_knowledge_rebuild_input *,char **response,bool *plain);
#endif
