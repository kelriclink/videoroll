#ifndef VIDEOROLL_BILI_P2_EDIT_CORE_H
#define VIDEOROLL_BILI_P2_EDIT_CORE_H
#include <stddef.h>
#include <stdint.h>

/* Dormant pure synthetic owner-edit body fixture. No actual owner/account
 * credentials, media, submission, admission, ledger, DB or live route.
 * token is an inert synthetic string only; callers must not supply secrets.
 * 501 is a conservative unqualified synthetic fixture input. */
typedef struct { const char *data;size_t length; } vr_p2_edit_text;
int vr_bili_p2_edit_payload(vr_p2_edit_text owner,int64_t aid,
    vr_p2_edit_text filename,int64_t cid,vr_p2_edit_text title,
    vr_p2_edit_text token,char **json,const char **detail);
/* The production wire injects CSRF after checking the durable edit marker. */
int vr_bili_p2_edit_without_csrf(vr_p2_edit_text owner,int64_t aid,
    vr_p2_edit_text filename,int64_t cid,vr_p2_edit_text title,char **json,const char **detail);
#endif
