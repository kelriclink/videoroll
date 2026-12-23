#ifndef VIDEOROLL_TERMINAL_NATIVE_H
#define VIDEOROLL_TERMINAL_NATIVE_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Independent read-only evidence, never a combined deletion permission.
 * The outer manual cleanup still requires terminal/busy/batch policy,
 * safe physical path/identity, admission fence and durable settlement. */
typedef struct {
    bool namespace_matches;
    bool parent_terminal;
    bool parent_busy;
    bool object_allowed;
    bool attached_receipts;
    bool full_receipt_snapshot;
    bool partial_receipt_snapshot;
    bool pending_ledger;
} vr_terminal_native_report;
/* Original native_key_task exact namespace shape, plus checked_key. */
bool vr_terminal_native_key_task(const char *key,size_t length,char task[37]);
bool vr_terminal_native_inspect(vr_db_pool *database,const char *task,const char *key,
                                const atomic_bool *cancelled,
                                vr_terminal_native_report *report,vr_error *error);
#endif
