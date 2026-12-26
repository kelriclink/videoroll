#define _POSIX_C_SOURCE 200809L

#include "videoroll/db.h"

#include <libpq-fe.h>

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    PGconn *connection;
    bool leased;
} vr_db_connection;

struct vr_db_pool {
    pthread_mutex_t mutex;
    pthread_cond_t available;
    vr_db_connection *connections;
    size_t connection_count;
    unsigned int acquire_timeout_seconds;
    bool closing;
};

struct vr_db_result {
    vr_db_pool *pool;
    size_t connection_index;
    PGresult *result;
    vr_db_result_kind kind;
    bool release_connection;
};

struct vr_db_transaction {
    vr_db_pool *pool;
    size_t connection_index;
    bool active;
};

static bool connection_idle(PGconn *connection) {
    return connection != NULL && PQstatus(connection) == CONNECTION_OK &&
           PQtransactionStatus(connection) == PQTRANS_IDLE;
}

/* Never return a failed or still-transactional connection to another request.
 * A discarded slot stays unavailable until the pool is reopened. The old
 * connection is closed outside the mutex, after it has been detached. */
static void release_connection_checked(vr_db_pool *pool, size_t index, bool discard) {
    PGconn *retired = NULL;
    (void)pthread_mutex_lock(&pool->mutex);
    if (discard || !connection_idle(pool->connections[index].connection)) {
        retired = pool->connections[index].connection;
        pool->connections[index].connection = NULL;
    }
    pool->connections[index].leased = false;
    (void)pthread_cond_broadcast(&pool->available);
    (void)pthread_mutex_unlock(&pool->mutex);
    if (retired) PQfinish(retired);
}

static void release_connection(vr_db_pool *pool, size_t index) {
    release_connection_checked(pool, index, false);
}

static bool acquire_connection(vr_db_pool *pool, unsigned int timeout_seconds,
                               size_t *index, vr_error *error) {
    struct timespec deadline;
    int wait_result = 0;
    size_t position;

    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to read clock for database pool");
        return false;
    }
    if (timeout_seconds > 3600U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "database pool timeout exceeds one hour");
        return false;
    }
    deadline.tv_sec += (time_t)timeout_seconds;

    (void)pthread_mutex_lock(&pool->mutex);
    while (!pool->closing) {
        bool any_leased = false;
        for (position = 0U; position < pool->connection_count; ++position) {
            if (!pool->connections[position].leased &&
                connection_idle(pool->connections[position].connection)) {
                pool->connections[position].leased = true;
                *index = position;
                (void)pthread_mutex_unlock(&pool->mutex);
                return true;
            }
            any_leased = any_leased || pool->connections[position].leased;
        }
        if (!any_leased) {
            (void)pthread_mutex_unlock(&pool->mutex);
            vr_error_set(error, VR_ERROR_INTERNAL, "no usable PostgreSQL connections remain");
            return false;
        }
        wait_result = pthread_cond_timedwait(&pool->available, &pool->mutex, &deadline);
        if (wait_result == ETIMEDOUT) {
            break;
        }
        if (wait_result != 0) {
            (void)pthread_mutex_unlock(&pool->mutex);
            vr_error_set(error, VR_ERROR_INTERNAL, "database pool wait failed");
            return false;
        }
    }
    {
        const bool closing = pool->closing;
        (void)pthread_mutex_unlock(&pool->mutex);
        vr_error_set(error, VR_ERROR_INTERNAL,
                     closing ? "database pool is closing" : "database connection pool timed out");
    }
    return false;
}

bool vr_db_pool_open(const char *database_url, size_t connection_count,
                     unsigned int acquire_timeout_seconds,
                     vr_db_pool **pool, vr_error *error) {
    static const char *const keywords[] = {
        "dbname", "connect_timeout", "application_name", NULL
    };
    static const char *const values[] = {
        NULL, "10", "videoroll-c-backend", NULL
    };
    vr_db_pool *created;
    size_t index;
    int init_result;

    if (pool == NULL || database_url == NULL || database_url[0] == '\0' ||
        connection_count == 0U || connection_count > 128U || acquire_timeout_seconds == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid PostgreSQL pool settings");
        return false;
    }
    *pool = NULL;
    vr_error_clear(error);
    created = calloc(1U, sizeof(*created));
    if (created == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate PostgreSQL pool");
        return false;
    }
    created->connections = calloc(connection_count, sizeof(*created->connections));
    if (created->connections == NULL) {
        free(created);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate PostgreSQL connections");
        return false;
    }
    created->connection_count = connection_count;
    created->acquire_timeout_seconds = acquire_timeout_seconds;
    init_result = pthread_mutex_init(&created->mutex, NULL);
    if (init_result != 0) {
        free(created->connections);
        free(created);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to initialize PostgreSQL pool mutex");
        return false;
    }
    init_result = pthread_cond_init(&created->available, NULL);
    if (init_result != 0) {
        (void)pthread_mutex_destroy(&created->mutex);
        free(created->connections);
        free(created);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to initialize PostgreSQL pool condition");
        return false;
    }

    for (index = 0U; index < connection_count; ++index) {
        const char *connection_values[] = {
            database_url, values[1], values[2], NULL
        };
        PGconn *connection = PQconnectdbParams(keywords, connection_values, 1);
        if (connection == NULL || PQstatus(connection) != CONNECTION_OK) {
            if (connection != NULL) {
                PQfinish(connection);
            }
            created->connection_count = index;
            vr_db_pool_close(created);
            vr_error_set(error, VR_ERROR_INTERNAL,
                         "unable to connect to PostgreSQL using DATABASE_URL");
            return false;
        }
        if (PQsetClientEncoding(connection, "UTF8") != 0) {
            PQfinish(connection);
            created->connection_count = index;
            vr_db_pool_close(created);
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to set PostgreSQL client encoding");
            return false;
        }
        created->connections[index].connection = connection;
    }

    *pool = created;
    return true;
}

void vr_db_pool_close(vr_db_pool *pool) {
    size_t index;
    if (pool == NULL) {
        return;
    }
    (void)pthread_mutex_lock(&pool->mutex);
    pool->closing = true;
    (void)pthread_cond_broadcast(&pool->available);
    for (;;) {
        bool any_leased = false;
        for (index = 0U; index < pool->connection_count; ++index) {
            any_leased = any_leased || pool->connections[index].leased;
        }
        if (!any_leased) {
            break;
        }
        (void)pthread_cond_wait(&pool->available, &pool->mutex);
    }
    (void)pthread_mutex_unlock(&pool->mutex);
    for (index = 0U; index < pool->connection_count; ++index) {
        if (pool->connections[index].connection != NULL) {
            PQfinish(pool->connections[index].connection);
        }
    }
    (void)pthread_cond_destroy(&pool->available);
    (void)pthread_mutex_destroy(&pool->mutex);
    free(pool->connections);
    free(pool);
}

static bool execute_query(PGconn *connection, const char *sql, int parameter_count,
                          const char *const values[], PGresult **result,
                          vr_db_result_kind *kind, vr_error *error) {
    PGresult *query_result;
    ExecStatusType status;
    query_result = PQexecParams(connection, sql, parameter_count, NULL, values, NULL, NULL, 0);
    if (query_result == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "PostgreSQL query failed");
        return false;
    }
    status = PQresultStatus(query_result);
    if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
        const char *sqlstate = PQresultErrorField(query_result, PG_DIAG_SQLSTATE);
        const vr_error_code error_code =
            sqlstate != NULL && strcmp(sqlstate, "55P03") == 0
                ? VR_ERROR_LOCK_BUSY
                : VR_ERROR_INTERNAL;
        PQclear(query_result);
        vr_error_set(error, error_code, "PostgreSQL rejected a parameterized query");
        return false;
    }
    *result = query_result;
    *kind = status == PGRES_TUPLES_OK ? VR_DB_RESULT_ROWS : VR_DB_RESULT_COMMAND;
    return true;
}

static vr_db_result *wrap_result(vr_db_pool *pool, size_t connection_index,
                                 PGresult *query_result, vr_db_result_kind kind,
                                 bool release_on_free, vr_error *error) {
    vr_db_result *wrapped;
    wrapped = malloc(sizeof(*wrapped));
    if (wrapped == NULL) {
        PQclear(query_result);
        if (release_on_free) {
            release_connection(pool, connection_index);
        }
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate PostgreSQL result handle");
        return NULL;
    }
    wrapped->pool = pool;
    wrapped->connection_index = connection_index;
    wrapped->result = query_result;
    wrapped->kind = kind;
    wrapped->release_connection = release_on_free;
    return wrapped;
}

bool vr_db_query_params(vr_db_pool *pool, const char *sql,
                        int parameter_count, const char *const values[],
                        vr_db_result **result, vr_error *error) {
    PGresult *query_result = NULL;
    vr_db_result_kind kind;
    size_t connection_index;

    if (result == NULL || pool == NULL || sql == NULL || sql[0] == '\0' ||
        parameter_count < 0 || (parameter_count > 0 && values == NULL)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid PostgreSQL query arguments");
        return false;
    }
    *result = NULL;
    vr_error_clear(error);
    if (!acquire_connection(pool, pool->acquire_timeout_seconds, &connection_index, error)) {
        return false;
    }
    if (!execute_query(pool->connections[connection_index].connection, sql,
                       parameter_count, values, &query_result, &kind, error)) {
        release_connection(pool, connection_index);
        return false;
    }
    *result = wrap_result(pool, connection_index, query_result, kind, true, error);
    return *result != NULL;
}

bool vr_db_transaction_begin(vr_db_pool *pool, vr_db_transaction **transaction,
                             vr_error *error) {
    vr_db_transaction *created;
    PGresult *result;
    size_t connection_index;
    if (pool == NULL || transaction == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid PostgreSQL transaction arguments");
        return false;
    }
    *transaction = NULL;
    vr_error_clear(error);
    if (!acquire_connection(pool, pool->acquire_timeout_seconds, &connection_index, error)) {
        return false;
    }
    result = PQexec(pool->connections[connection_index].connection, "BEGIN");
    if (result == NULL || PQresultStatus(result) != PGRES_COMMAND_OK) {
        if (result != NULL) {
            PQclear(result);
        }
        release_connection(pool, connection_index);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to begin PostgreSQL transaction");
        return false;
    }
    PQclear(result);
    created = malloc(sizeof(*created));
    if (created == NULL) {
        result = PQexec(pool->connections[connection_index].connection, "ROLLBACK");
        if (result != NULL) {
            PQclear(result);
        }
        release_connection(pool, connection_index);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate PostgreSQL transaction");
        return false;
    }
    created->pool = pool;
    created->connection_index = connection_index;
    created->active = true;
    *transaction = created;
    return true;
}

bool vr_db_transaction_query(vr_db_transaction *transaction, const char *sql,
                             int parameter_count, const char *const values[],
                             vr_db_result **result, vr_error *error) {
    PGresult *query_result = NULL;
    vr_db_result_kind kind;
    if (transaction == NULL || !transaction->active || result == NULL || sql == NULL ||
        sql[0] == '\0' || parameter_count < 0 ||
        (parameter_count > 0 && values == NULL)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid PostgreSQL transaction query");
        return false;
    }
    *result = NULL;
    vr_error_clear(error);
    if (!execute_query(transaction->pool->connections[transaction->connection_index].connection,
                       sql, parameter_count, values, &query_result, &kind, error)) {
        return false;
    }
    *result = wrap_result(transaction->pool, transaction->connection_index,
                          query_result, kind, false, error);
    return *result != NULL;
}

bool vr_db_transaction_commit(vr_db_transaction *transaction, vr_error *error) {
    PGresult *result;
    bool succeeded;
    if (transaction == NULL || !transaction->active) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "PostgreSQL transaction is not active");
        return false;
    }
    result = PQexec(transaction->pool->connections[transaction->connection_index].connection,
                    "COMMIT");
    /* PostgreSQL COMMIT on an already aborted transaction can succeed at
     * protocol level with command tag ROLLBACK. Never report that as a commit. */
    succeeded = result != NULL && PQresultStatus(result) == PGRES_COMMAND_OK &&
                strcmp(PQcmdStatus(result),"COMMIT")==0;
    if (result != NULL) {
        PQclear(result);
    }
    if (!succeeded) {
        result = PQexec(transaction->pool->connections[transaction->connection_index].connection,
                        "ROLLBACK");
        if (result != NULL) {
            PQclear(result);
        }
    }
    transaction->active = false;
    release_connection(transaction->pool, transaction->connection_index);
    free(transaction);
    if (!succeeded) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to commit PostgreSQL transaction");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_db_transaction_rollback_checked(vr_db_transaction *transaction) {
    bool confirmed = false;
    if (!transaction) return false;
    if (transaction->active) {
        PGconn *connection = transaction->pool->connections[transaction->connection_index].connection;
        PGresult *result = PQexec(connection, "ROLLBACK");
        confirmed = result && PQresultStatus(result) == PGRES_COMMAND_OK &&
                    strcmp(PQcmdStatus(result), "ROLLBACK") == 0 && connection_idle(connection);
        if (result) PQclear(result);
        transaction->active = false;
        release_connection_checked(transaction->pool, transaction->connection_index, !confirmed);
    }
    free(transaction);
    return confirmed;
}

void vr_db_transaction_rollback(vr_db_transaction *transaction) {
    (void)vr_db_transaction_rollback_checked(transaction);
}

void vr_db_result_free(vr_db_result *result) {
    if (result == NULL) {
        return;
    }
    PQclear(result->result);
    if (result->release_connection) {
        release_connection(result->pool, result->connection_index);
    }
    free(result);
}

vr_db_result_kind vr_db_result_type(const vr_db_result *result) {
    return result == NULL ? VR_DB_RESULT_COMMAND : result->kind;
}

size_t vr_db_result_rows(const vr_db_result *result) {
    return result == NULL ? 0U : (size_t)PQntuples(result->result);
}

size_t vr_db_result_columns(const vr_db_result *result) {
    return result == NULL ? 0U : (size_t)PQnfields(result->result);
}

const char *vr_db_result_column_name(const vr_db_result *result, size_t column) {
    if (result == NULL || column >= (size_t)PQnfields(result->result)) {
        return NULL;
    }
    return PQfname(result->result, (int)column);
}

bool vr_db_result_is_null(const vr_db_result *result, size_t row, size_t column) {
    if (result == NULL || row >= (size_t)PQntuples(result->result) ||
        column >= (size_t)PQnfields(result->result)) {
        return true;
    }
    return PQgetisnull(result->result, (int)row, (int)column) != 0;
}

const char *vr_db_result_value(const vr_db_result *result, size_t row, size_t column,
                               size_t *value_length) {
    if (value_length != NULL) {
        *value_length = 0U;
    }
    if (vr_db_result_is_null(result, row, column)) {
        return NULL;
    }
    if (value_length != NULL) {
        *value_length = (size_t)PQgetlength(result->result, (int)row, (int)column);
    }
    return PQgetvalue(result->result, (int)row, (int)column);
}

bool vr_db_result_affected_rows(const vr_db_result *result, unsigned long *affected_rows) {
    char *end = NULL;
    const char *raw;
    unsigned long parsed;
    if (result == NULL || affected_rows == NULL || result->kind != VR_DB_RESULT_COMMAND) {
        return false;
    }
    raw = PQcmdTuples(result->result);
    if (raw == NULL || raw[0] == '\0') {
        *affected_rows = 0UL;
        return true;
    }
    parsed = strtoul(raw, &end, 10);
    if (end == raw || *end != '\0') {
        return false;
    }
    *affected_rows = parsed;
    return true;
}
