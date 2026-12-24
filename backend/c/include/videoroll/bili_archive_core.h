#ifndef VIDEOROLL_BILI_ARCHIVE_CORE_H
#define VIDEOROLL_BILI_ARCHIVE_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Dormant synthetic fixture. Never supply actual account data, credentials,
 * media, or upload results. Fixed inert token; no transport or admission. */
typedef struct {const char *data;size_t length;} vr_bili_archive_text;
typedef struct {vr_bili_archive_text filename,title;int64_t cid;} vr_bili_archive_part;
int vr_bili_archive_body(vr_bili_archive_text raw,bool direct,
    const vr_bili_archive_part *parts,size_t count,char **json,char detail[256]);
#endif
