#ifndef VIDEOROLL_BILI_COLLECTION_CORE_H
#define VIDEOROLL_BILI_COLLECTION_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Dormant synthetic decoded collection response mapping only. No transport,
 * owner verification, account, credentials, creation, attachment or DB.
 * Inputs represent Values already accepted by read_json; rate rejection,
 * actual owner/eligibility/availability are not established here. */
typedef struct {const char *data;size_t length;} vr_bili_collection_text;
int vr_bili_collection_author(vr_bili_collection_text raw,char **json,const char **detail);
int vr_bili_collection_assigned(vr_bili_collection_text raw,char **json,const char **detail);
int vr_bili_collection_lookup(vr_bili_collection_text title,bool has_known,int64_t known,
    const vr_bili_collection_text *pages,size_t count,char **json,const char **detail);
#endif
