#ifndef VIDEOROLL_BILI_RECEIPT_CORE_H
#define VIDEOROLL_BILI_RECEIPT_CORE_H
#include <stdbool.h>
#include <stddef.h>

/* Dormant synthetic decoded-successful-HTTP response classifier only.
 * No actual HTTP, credentials, posting, retry, approval, ledger or route.
 * 501 is a conservative unqualified synthetic Value hold. */
typedef struct{const char *data;size_t length;} vr_bili_receipt_text;
typedef enum{VR_BILI_OK_UPLOAD,VR_BILI_OK_SUBMIT,VR_BILI_SUBMIT_RECEIPT} vr_bili_receipt_mode;
int vr_bili_receipt_classify(vr_bili_receipt_text raw,vr_bili_receipt_mode mode,
                            size_t parts,char **receipt,const char **detail);
/* Minimal synthetic retry-description projection, not an instruction to
 * retry; NULL proposal on success means the original returns None. */
int vr_bili_description_proposal(vr_bili_receipt_text desc,bool desc_v2_nonnull,
                                 char **proposal,const char **detail);
#endif
