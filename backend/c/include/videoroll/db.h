#ifndef VIDEOROLL_DB_H
#define VIDEOROLL_DB_H

#include "videoroll/error.h"

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct vr_db_pool vr_db_pool;
typedef struct vr_db_result vr_db_result;
typedef struct vr_db_transaction vr_db_transaction;

typedef enum {
    VR_DB_RESULT_COMMAND = 0,
    VR_DB_RESULT_ROWS
} vr_db_result_kind;

/* Opens independent libpq connections; a connection is leased to one caller. */
bool vr_db_pool_open(const char *database_url, size_t connection_count,
                     unsigned int acquire_timeout_seconds,
                     vr_db_pool **pool, vr_error *error);
/* Like open, but replaces retired connections in the background for resident HTTP. */
bool vr_db_pool_open_recovering(const char *database_url, size_t connection_count,
                                unsigned int acquire_timeout_seconds,
                                vr_db_pool **pool, vr_error *error);
typedef struct {
    size_t capacity;
    size_t connected; /* Includes leased sessions; their state is not inspected. */
    size_t available; /* Idle, leasable sessions. */
} vr_db_pool_status;
/* Local snapshot only; neither performs SQL nor waits to acquire a lease. */
vr_db_pool_status vr_db_pool_snapshot(vr_db_pool *pool);
/* Private startup-owned bounded-admission pool shape; immutable fields. */
bool vr_db_pool_single_short_acquire(const vr_db_pool *,unsigned int max_seconds);
void vr_db_pool_close(vr_db_pool *pool);

/* Values are text-format parameters; a NULL value binds SQL NULL. */
bool vr_db_query_params(vr_db_pool *pool, const char *sql,
                        int parameter_count, const char *const values[],
                        vr_db_result **result, vr_error *error);
/* Opt in for stable, repeatable reads only. Same text bindings and ownership;
 * cache misses may use PQexecParams. Reserve vr_read_* statement names. */
bool vr_db_query_prepared(vr_db_pool *pool, const char *sql,
                          int parameter_count, const char *const values[],
                          vr_db_result **result, vr_error *error);
bool vr_db_transaction_begin(vr_db_pool *pool, vr_db_transaction **transaction,
                             vr_error *error);
bool vr_db_transaction_begin_read_only(vr_db_pool *pool, vr_db_transaction **transaction,
                                       vr_error *error);
bool vr_db_transaction_query(vr_db_transaction *transaction, const char *sql,
                             int parameter_count, const char *const values[],
                             vr_db_result **result, vr_error *error);
/* Opt in for stable, repeatable reads only. Same text bindings and ownership;
 * cache misses may use PQexecParams. Reserve vr_read_* statement names. */
bool vr_db_transaction_query_prepared(vr_db_transaction *transaction, const char *sql,
                                      int parameter_count, const char *const values[],
                                      vr_db_result **result, vr_error *error);
bool vr_db_transaction_commit(vr_db_transaction *transaction, vr_error *error);
bool vr_db_transaction_rollback_checked(vr_db_transaction *transaction);
void vr_db_transaction_rollback(vr_db_transaction *transaction);
/* Consumes the transaction like commit. On failure, unknown=true means the
 * caller must reconcile rather than replay. A NULL unknown ignores detail. */
bool vr_db_transaction_commit_checked(vr_db_transaction *transaction, bool *unknown,
                                      vr_error *error);
/* Transfer the caller's transaction ownership and clear its pointer before
 * issuing COMMIT or ROLLBACK, even when the command fails. Cleanup may call
 * rollback_owned on an empty slot; it is a no-op. Prefer these to the raw
 * consuming APIs above when a common cleanup path may run after COMMIT. */
bool vr_db_transaction_commit_owned(vr_db_transaction **transaction, vr_error *error);
void vr_db_transaction_rollback_owned(vr_db_transaction **transaction);
void vr_db_result_free(vr_db_result *result);
vr_db_result_kind vr_db_result_type(const vr_db_result *result);
size_t vr_db_result_rows(const vr_db_result *result);
size_t vr_db_result_columns(const vr_db_result *result);
const char *vr_db_result_column_name(const vr_db_result *result, size_t column);
bool vr_db_result_is_null(const vr_db_result *result, size_t row, size_t column);
const char *vr_db_result_value(const vr_db_result *result, size_t row, size_t column,
                               size_t *value_length);
bool vr_db_result_affected_rows(const vr_db_result *result, unsigned long *affected_rows);

#endif
