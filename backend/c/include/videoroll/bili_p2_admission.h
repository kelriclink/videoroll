#ifndef VIDEOROLL_BILI_P2_ADMISSION_H
#define VIDEOROLL_BILI_P2_ADMISSION_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
/* Native and historical P2 append admission only. No worker, credential or
 * platform call. Historical admission validates ledger proof without bytes;
 * native original-layout proof uses the owned no-follow storage reader. */
int vr_bili_p2_admit(vr_db_pool *db,const vr_config *config,const char *task_id,
                     const char *publish_id,const char *body,size_t length,
                     const atomic_bool *cancel,char **response,bool *plain_error,vr_error *error);
/* Read-only state extension, including historical public dubbing identity. */
int vr_bili_p2_read(vr_db_pool *db,const char *task_id,const char *publish_id,
                    const atomic_bool *cancel,char **response,vr_error *error);
/* DB-only recovery. Never claims work, uploads or edits an archive. */
bool vr_bili_p2_reconcile_historical_stale(vr_db_pool *db, const vr_config *config,
                                           unsigned long *changed, vr_error *error);
/* Settle an unknown append after manual reconciliation. */
int vr_bili_p2_resolve(vr_db_pool *db,const vr_config *config,const char *task_id,
                       const char *publish_id,const char *body,size_t length,
                       const atomic_bool *cancel,char **response,bool *plain_error,vr_error *error);
#endif
