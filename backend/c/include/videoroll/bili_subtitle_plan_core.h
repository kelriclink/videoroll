#ifndef VIDEOROLL_BILI_SUBTITLE_PLAN_CORE_H
#define VIDEOROLL_BILI_SUBTITLE_PLAN_CORE_H
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
/* Dormant synthetic subtitle track selection and decoded CID read projection.
 * No actual cue/SRT/hash, owner/account verification, upload, route or DB. */
typedef struct {const char *data;size_t length;} vr_bili_subtitle_plan_text;
int vr_bili_subtitle_select_tracks(vr_bili_subtitle_plan_text raw,
    vr_bili_subtitle_plan_text legacy_target,vr_bili_subtitle_plan_text legacy_source,char **json,const char **detail);
int vr_bili_subtitle_project_cids(vr_bili_subtitle_plan_text raw,bool owner_mode,int64_t aid,
    vr_bili_subtitle_plan_text bvid,int16_t expected,char **json,const char **detail);
#endif
