#ifndef VIDEOROLL_BILIBILI_ACCOUNT_CONTROL_H
#define VIDEOROLL_BILIBILI_ACCOUNT_CONTROL_H
#include "videoroll/db.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Dormant source cores. Normal build refuses 501 before touching input or DB.
 * No HTTP route, provider call or selected credential reader. */
int vr_bilibili_named_account_disable(vr_db_pool *db,const char *account_id,
                                      char **response,vr_error *error);

/* Internal source port of the original credential fingerprint; caller must
 * have already resolved and validated the explicitly selected credential.
 * No input sourced from HTTP, no credential persistence or lookup here. */
int vr_bilibili_named_check_fingerprint(const char *resolved_cookie,size_t length,
    bool has_rotated_at,int64_t rotated_at_micros,unsigned char digest[32],vr_error *error);

/* Parse a bounded profile and compare the two internal fingerprints. Outputs
 * are prospective only; no check_state=valid field, no provider proof,
 * no committed check. Authentic transport and settlement deliberately absent.
 * Caller frees both output strings if accepted. */
int vr_bilibili_named_check_prepare(const char *account_id,const char *profile,size_t length,
    const unsigned char before[32],const unsigned char after[32],
    char **prospective_receipt,char **check_label,vr_error *error);
#endif
