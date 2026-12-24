#ifndef VIDEOROLL_BILI_ACTIVITY_CORE_H
#define VIDEOROLL_BILI_ACTIVITY_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Dormant inert synthetic creator-row checks only. A positive result is
 * neither real creator verification, account enrollment nor eligibility.
 * No network, authentication, publication, persistence or live route. */
typedef struct {const char *data;size_t length;} vr_activity_text;
int vr_activity_verify(bool has_topic,int64_t topic,bool has_mission,int64_t mission,
    uint8_t copyright,vr_activity_text synthetic_rows,const char **detail);
int vr_activity_keyword(vr_activity_text activity_name,const vr_activity_text *tags,
    size_t count,vr_activity_text title,char **keyword,size_t *length,const char **detail);
int vr_activity_mapping(vr_activity_text name,vr_activity_text synthetic_rows,
    vr_activity_text public_rules,char **json,const char **detail);
#endif
