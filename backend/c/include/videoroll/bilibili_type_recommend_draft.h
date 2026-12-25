#ifndef VIDEOROLL_BILIBILI_TYPE_RECOMMEND_DRAFT_H
#define VIDEOROLL_BILIBILI_TYPE_RECOMMEND_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct {char task[37];char *text;size_t text_length;} vr_bili_recommend_input;
/* Original typed body: Optional UUID and string; unknown fields ignored.
 * No raw HTTP ingress or external/public credential is qualified. */
bool vr_bili_recommend_parse_draft(const char *,size_t,vr_bili_recommend_input *,vr_error *);
void vr_bili_recommend_clear_draft(vr_bili_recommend_input *);
/* Noninstallable source-only service composition. Both port numbers
 * identify separately owned loopback fixture listeners, not request DTO.
 * The production official Bili/real model origin gate remains closed. */
int vr_bili_recommend_draft(vr_db_pool *,bool enabled,const char *marker,unsigned partition_port,unsigned model_port,
    const char *json,size_t length,const atomic_bool *,char **response,vr_error *);
#endif
