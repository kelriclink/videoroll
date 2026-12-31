#define _GNU_SOURCE

#include "videoroll/db.h"
#include "videoroll/error_policy.h"
#include "videoroll/db_recommend_read.h"
#include "videoroll/vr_executor.h"
#include "recommend_read_queries.h"

#include <libpq-fe.h>

#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Admission stops at capacity: bound both client keys and server statements
 * without DEALLOCATE round trips or eviction inside a caller's transaction. */
#define READ_CACHE_SIZE 32U
#define READ_SQL_LIMIT 16384U
#define MAX_POOL_CONNECTIONS 128U
#define RECONNECT_INTERVAL_SECONDS 1
#define SOCKET_CHECK_INTERVAL_NS 250000000L

static _Thread_local const atomic_bool *read_cancel;
void vr_db_bind_read_cancel(const atomic_bool *flag) { read_cancel = flag; }
static bool cancelled(void) { return read_cancel && atomic_load(read_cancel); }

static struct timespec after_ms(long ms) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_nsec += ms * 1000000L;
    t.tv_sec += t.tv_nsec / 1000000000L;
    t.tv_nsec %= 1000000000L;
    return t;
}
static bool before(struct timespec a, struct timespec b) {
    return a.tv_sec < b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec < b.tv_nsec);
}

typedef struct {
    char *sql;
    int parameters;
    bool disabled;
} read_statement;

typedef struct {
    read_statement reads[READ_CACHE_SIZE];
    PGconn *connection;
    bool leased;
} vr_db_connection;

struct vr_db_pool {
    pthread_mutex_t mutex;
    pthread_cond_t available;
    vr_db_connection *connections;
    size_t connection_count;
    unsigned int acquire_timeout_seconds;
    unsigned int waiters;
    char *database_url;
    pthread_t maintenance;
    bool maintenance_started;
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

static PGconn *detach_connection(vr_db_connection *slot) {
    PGconn *connection = slot->connection;
    for (size_t i = 0; i < READ_CACHE_SIZE; ++i) free(slot->reads[i].sql);
    memset(slot->reads, 0, sizeof(slot->reads));
    slot->connection = NULL;
    return connection;
}

static bool connection_idle(PGconn *connection) {
    return connection != NULL && PQstatus(connection) == CONNECTION_OK &&
           PQtransactionStatus(connection) == PQTRANS_IDLE;
}

/* Observe closed idle transports without SQL or reading libpq input. In
 * particular, POLLRDHUP sees a TCP FIN even with unread PostgreSQL messages. */
static bool idle_transport_usable(PGconn *connection) {
    if (!connection_idle(connection)) return false;
    struct pollfd p = {.fd = PQsocket(connection), .events = POLLRDHUP};
    return p.fd >= 0 && !(poll(&p, 1, 0) > 0 &&
                          (p.revents & (POLLRDHUP | POLLHUP | POLLERR | POLLNVAL)));
}

static PGconn *connect_session(const char *database_url, vr_error *error) {
    const char *const keywords[] = {"dbname", "connect_timeout", "application_name", NULL};
    const char *const values[] = {database_url, "10", "videoroll-c-backend", NULL};
    PGconn *connection = PQconnectdbParams(keywords, values, 1);
    if (connection == NULL || PQstatus(connection) != CONNECTION_OK) {
        if (connection != NULL) PQfinish(connection);
        if (error != NULL) vr_error_set(error, VR_ERROR_INTERNAL,
                                       "unable to connect to PostgreSQL using DATABASE_URL");
        return NULL;
    }
    if (PQsetClientEncoding(connection, "UTF8") != 0) {
        PQfinish(connection);
        if (error != NULL) vr_error_set(error, VR_ERROR_INTERNAL,
                                       "unable to set PostgreSQL client encoding");
        return NULL;
    }
    return connection;
}

/* A single refill worker per resident pool owns empty slots. Slow/libpq
 * operations run outside the pool mutex; requests never initiate a dial. */
static void *maintain_pool(void *argument) {
    vr_db_pool *pool = argument;
    struct timespec next_reconnect = {0};
    (void)pthread_mutex_lock(&pool->mutex);
    while (!pool->closing) {
        PGconn *retired[MAX_POOL_CONNECTIONS];
        size_t retired_count = 0U;
        size_t vacant = pool->connection_count;
        for (size_t i = 0; i < pool->connection_count; ++i) {
            vr_db_connection *slot = &pool->connections[i];
            if (slot->leased) continue;
            if (slot->connection && !idle_transport_usable(slot->connection))
                retired[retired_count++] = detach_connection(slot);
            if (!slot->connection && vacant == pool->connection_count) vacant = i;
        }
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            (void)pthread_mutex_unlock(&pool->mutex);
            for (size_t i = 0; i < retired_count; ++i) PQfinish(retired[i]);
            return NULL;
        }
        bool reconnect = vacant < pool->connection_count &&
            (now.tv_sec > next_reconnect.tv_sec ||
             (now.tv_sec == next_reconnect.tv_sec && now.tv_nsec >= next_reconnect.tv_nsec));
        if (retired_count || reconnect) {
            (void)pthread_mutex_unlock(&pool->mutex);
            for (size_t i = 0; i < retired_count; ++i) PQfinish(retired[i]);
            PGconn *replacement = reconnect ? connect_session(pool->database_url, NULL) : NULL;
            if (reconnect) {
                if (clock_gettime(CLOCK_MONOTONIC, &next_reconnect) != 0) next_reconnect = now;
                next_reconnect.tv_sec += RECONNECT_INTERVAL_SECONDS;
            }
            (void)pthread_mutex_lock(&pool->mutex);
            if (replacement && !pool->closing) {
                pool->connections[vacant].connection = replacement;
                (void)pthread_cond_broadcast(&pool->available);
            } else if (replacement) {
                (void)pthread_mutex_unlock(&pool->mutex);
                PQfinish(replacement);
                return NULL;
            }
            continue;
        }
        now.tv_nsec += SOCKET_CHECK_INTERVAL_NS;
        if (now.tv_nsec >= 1000000000L) {
            ++now.tv_sec;
            now.tv_nsec -= 1000000000L;
        }
        /* Routine lease releases wake acquirers, but should not trigger an
         * extra scan of every idle transport. Shutdown still interrupts sleep. */
        while (!pool->closing && pthread_cond_timedwait(&pool->available, &pool->mutex, &now) == 0) {
        }
    }
    (void)pthread_mutex_unlock(&pool->mutex);
    return NULL;
}

/* Never return a failed or still-transactional connection to another request.
 * A discarded slot stays unavailable until replaced by a fresh session. The
 * old connection is closed outside the mutex, after it has been detached. */
static void release_connection_checked(vr_db_pool *pool, size_t index, bool discard) {
    PGconn *retired = NULL;
    (void)pthread_mutex_lock(&pool->mutex);
    if (discard || !connection_idle(pool->connections[index].connection)) {
        retired = detach_connection(&pool->connections[index]);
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

    if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) {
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
        if (cancelled()) {
            (void)pthread_mutex_unlock(&pool->mutex);
            vr_error_set(error, VR_ERROR_QUERY_CANCELED, "database acquire cancelled");
            return false;
        }
        for (position = 0U; position < pool->connection_count; ++position) {
            if (!pool->connections[position].leased &&
                (pool->maintenance_started
                     ? idle_transport_usable(pool->connections[position].connection)
                     : connection_idle(pool->connections[position].connection))) {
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
            if (error) error->db_fault = VR_DB_FAULT_CONNECTION;
            return false;
        }
        ++pool->waiters;
        struct timespec wake = read_cancel ? after_ms(10) : deadline;
        if (before(deadline, wake)) wake = deadline;
        wait_result = pthread_cond_timedwait(&pool->available, &pool->mutex, &wake);
        --pool->waiters;
        if (pool->closing) (void)pthread_cond_broadcast(&pool->available);
        if (wait_result == ETIMEDOUT) {
            if (before(wake, deadline)) continue;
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
        if (error) error->db_fault = VR_DB_FAULT_CONNECTION;
    }
    return false;
}

static bool pool_open(const char *database_url, size_t connection_count,
                      unsigned int acquire_timeout_seconds, bool recover,
                      vr_db_pool **pool, vr_error *error) {
    vr_db_pool *created;
    size_t index;
    int init_result;
    pthread_condattr_t cond_attr;

    if (pool == NULL || database_url == NULL || database_url[0] == '\0' ||
        connection_count == 0U || connection_count > MAX_POOL_CONNECTIONS || acquire_timeout_seconds == 0U) {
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
    init_result = pthread_condattr_init(&cond_attr);
    if (init_result == 0) {
        init_result = pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC);
        if (init_result == 0) init_result = pthread_cond_init(&created->available, &cond_attr);
        (void)pthread_condattr_destroy(&cond_attr);
    }
    if (init_result != 0) {
        (void)pthread_mutex_destroy(&created->mutex);
        free(created->connections);
        free(created);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to initialize PostgreSQL pool condition");
        return false;
    }

    for (index = 0U; index < connection_count; ++index) {
        PGconn *connection = connect_session(database_url, error);
        if (connection == NULL) {
            vr_db_pool_close(created);
            return false;
        }
        created->connections[index].connection = connection;
    }

    if (recover) {
        created->database_url = strdup(database_url);
        if (!created->database_url) {
            vr_db_pool_close(created);
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to retain PostgreSQL pool settings");
            return false;
        }
        if (pthread_create(&created->maintenance, NULL, maintain_pool, created) != 0) {
            vr_db_pool_close(created);
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to start PostgreSQL pool maintenance");
            return false;
        }
        created->maintenance_started = true;
    }
    *pool = created;
    return true;
}

bool vr_db_pool_open(const char *database_url, size_t connection_count,
                     unsigned int acquire_timeout_seconds, vr_db_pool **pool, vr_error *error) {
    return pool_open(database_url, connection_count, acquire_timeout_seconds, false, pool, error);
}

bool vr_db_pool_open_recovering(const char *database_url, size_t connection_count,
                                unsigned int acquire_timeout_seconds, vr_db_pool **pool,
                                vr_error *error) {
    return pool_open(database_url, connection_count, acquire_timeout_seconds, true, pool, error);
}

vr_db_pool_status vr_db_pool_snapshot(vr_db_pool *pool) {
    vr_db_pool_status status = {0};
    if (!pool) return status;
    (void)pthread_mutex_lock(&pool->mutex);
    status.capacity = pool->connection_count;
    if (!pool->closing) {
        for (size_t i = 0; i < pool->connection_count; ++i) {
            vr_db_connection *slot = &pool->connections[i];
            if (slot->leased) {
                ++status.connected;
            } else if (idle_transport_usable(slot->connection)) {
                ++status.connected;
                ++status.available;
            }
        }
    }
    (void)pthread_mutex_unlock(&pool->mutex);
    return status;
}

bool vr_db_pool_single_short_acquire(const vr_db_pool *pool,unsigned int max_seconds) {
    return pool&&pool->connection_count==1U&&pool->acquire_timeout_seconds>0U&&
        pool->acquire_timeout_seconds<=max_seconds;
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
        if (!any_leased && pool->waiters == 0U) {
            break;
        }
        (void)pthread_cond_wait(&pool->available, &pool->mutex);
    }
    (void)pthread_mutex_unlock(&pool->mutex);
    if (pool->maintenance_started) (void)pthread_join(pool->maintenance, NULL);
    for (index = 0U; index < pool->connection_count; ++index) {
        if (pool->connections[index].connection != NULL) {
            PQfinish(detach_connection(&pool->connections[index]));
        }
    }
    (void)pthread_cond_destroy(&pool->available);
    (void)pthread_mutex_destroy(&pool->mutex);
    free(pool->database_url);
    free(pool->connections);
    free(pool);
}

/* Only the worker holding the lease touches libpq. Finish the cancel exchange
 * and drain ReadyForQuery before reuse; never target a later lease. */
static bool cancel_query(PGconn *c) {
#ifdef LIBPQ_HAS_ASYNC_CANCEL
    PGcancelConn *cancel = PQcancelCreate(c);
    if (!cancel) return false;
    struct timespec deadline = after_ms(200);
    bool ok = false;
    if (PQcancelStart(cancel)) {
        short events = POLLOUT;
        while (before(after_ms(0), deadline)) {
            struct pollfd fd = {.fd = PQcancelSocket(cancel), .events = events};
            if (fd.fd < 0) break;
            int n = poll(&fd, 1, 10);
            if (!n || (n < 0 && errno == EINTR)) continue;
            if (n < 0) break;
            PostgresPollingStatusType state = PQcancelPoll(cancel);
            if (state == PGRES_POLLING_OK) { ok = true; break; }
            if (state == PGRES_POLLING_FAILED) break;
            events = state == PGRES_POLLING_READING ? POLLIN : POLLOUT;
        }
    }
    PQcancelFinish(cancel);
    return ok;
#else
    PGcancel *cancel = PQgetCancel(c);
    if (!cancel) return false;
    char error[256];
    bool ok = PQcancel(cancel, error, sizeof(error)) != 0;
    PQfreeCancel(cancel);
    return ok;
#endif
}

static PGresult *read_reply(PGconn *c, int sent) {
    if (!sent) return NULL;
    PGresult *result = NULL;
    bool cancelling = false;
    struct timespec deadline = {0};
    for (;;) {
        while (PQisBusy(c)) {
            if (!cancelling && cancelled()) {
                if (!cancel_query(c)) goto discard;
                cancelling = true;
                deadline = after_ms(200);
            }
            if (cancelling && !before(after_ms(0), deadline)) goto discard;
            struct pollfd fd = {.fd = PQsocket(c), .events = POLLIN};
            if (fd.fd < 0) goto discard;
            int n = poll(&fd, 1, 10);
            if (!n || (n < 0 && errno == EINTR)) continue;
            if (n < 0 || !PQconsumeInput(c)) goto discard;
        }
        PGresult *next = PQgetResult(c);
        if (!next) return result;
        PQclear(result);
        result = next;
    }
discard:
    PQclear(result);
    /* A busy connection is retired by release_connection, never reused. */
    (void)shutdown(PQsocket(c), SHUT_RDWR);
    return NULL;
}

static PGresult *query_params(PGconn *c, const char *sql, int count, const char *const values[]) {
    if (!read_cancel) return PQexecParams(c, sql, count, NULL, values, NULL, NULL, 0);
    if (cancelled()) return NULL;
    return read_reply(c, PQsendQueryParams(c, sql, count, NULL, values, NULL, NULL, 0));
}

static bool cache_command(PGconn *connection, const char *command) {
    PGresult *r = PQexec(connection, command);
    bool ok = r && PQresultStatus(r) == PGRES_COMMAND_OK;
    PQclear(r);
    return ok;
}

/* The lease exclusively owns this session, including across transaction calls.
 * A failed Parse or Bind aborts a PostgreSQL transaction; only retry after
 * restoring the savepoint. Never replay general execution/transport errors. */
static PGresult *execute_read(vr_db_connection *slot, const char *sql, int count,
                              const char *const values[]) {
    PGconn *c = slot->connection;
    const bool in_tx = PQtransactionStatus(c) == PQTRANS_INTRANS;
    size_t index = READ_CACHE_SIZE;
    char name[32];
    PGresult *r;
    if (strnlen(sql, READ_SQL_LIMIT + 1U) > READ_SQL_LIMIT) goto plain;
    for (size_t i = 0; i < READ_CACHE_SIZE; ++i) {
        read_statement *entry = &slot->reads[i];
        if (entry->disabled) continue;
        if (!entry->sql) {
            if (index == READ_CACHE_SIZE) index = i;
        } else if (entry->parameters == count && strcmp(entry->sql, sql) == 0) {
            index = i;
            break;
        }
    }
    if (index == READ_CACHE_SIZE) goto plain;
    read_statement *entry = &slot->reads[index];
    (void)snprintf(name, sizeof(name), "vr_read_%zu", index);
    if (in_tx && !cache_command(c, "SAVEPOINT vr_read_guard")) return NULL;
    if (!entry->sql) {
        char *key = strdup(sql);
        if (!key) goto release;
        r = read_cancel ? read_reply(c, PQsendPrepare(c, name, sql, count, NULL))
                        : PQprepare(c, name, sql, count, NULL);
        if (!r || PQresultStatus(r) != PGRES_COMMAND_OK) {
            free(key);
            if (!r || PQstatus(c) != CONNECTION_OK) return r;
            const char *state = PQresultErrorField(r, PG_DIAG_SQLSTATE);
            if (state && strcmp(state, "42P05") == 0) entry->disabled = true;
            goto recover;
        }
        PQclear(r);
        entry->sql = key;
        entry->parameters = count;
    }
    if (cancelled()) return NULL;
    r = read_cancel ? read_reply(c, PQsendQueryPrepared(c, name, count, values, NULL, NULL, 0))
                    : PQexecPrepared(c, name, count, values, NULL, NULL, 0);
    if (!r) return NULL;
    if (PQresultStatus(r) == PGRES_FATAL_ERROR) {
        const char *state = PQresultErrorField(r, PG_DIAG_SQLSTATE);
        const char *routine = PQresultErrorField(r, PG_DIAG_SOURCE_FUNCTION);
        if (state && strcmp(state, "26000") == 0) {
            free(entry->sql); /* DEALLOCATE ALL: slot name can be reused. */
            entry->sql = NULL;
        } else if (state && strcmp(state, "0A000") == 0 && routine &&
                   (strcmp(routine, "RevalidateCachedQuery") == 0 ||
                    strcmp(routine, "RevalidateCachedPlan") == 0)) {
            entry->disabled = true; /* Changed result shape; name still exists. */
        } else return r;
        goto recover;
    }
    if (in_tx && !cache_command(c, "RELEASE SAVEPOINT vr_read_guard")) {
        PQclear(r);
        return NULL;
    }
    return r;
recover:
    if (in_tx && !cache_command(c, "ROLLBACK TO SAVEPOINT vr_read_guard")) return r;
    PQclear(r);
release:
    if (in_tx && !cache_command(c, "RELEASE SAVEPOINT vr_read_guard")) return NULL;
plain:
    return query_params(c, sql, count, values);
}

static bool execute_query(vr_db_connection *slot, bool prepared, const char *sql,
                          int parameter_count, const char *const values[], PGresult **result,
                          vr_db_result_kind *kind, vr_error *error) {
    ExecStatusType status;
    PGresult *query_result = prepared
        ? execute_read(slot, sql, parameter_count, values)
        : query_params(slot->connection, sql, parameter_count, values);
    if (query_result == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "PostgreSQL query failed");
        if (error) error->db_fault = VR_DB_FAULT_CONNECTION;
        return false;
    }
    status = PQresultStatus(query_result);
    if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
        const char *sqlstate = PQresultErrorField(query_result, PG_DIAG_SQLSTATE);
        const vr_error_code error_code =
            sqlstate != NULL && strcmp(sqlstate, "55P03") == 0
                ? VR_ERROR_LOCK_BUSY
                : sqlstate != NULL && strcmp(sqlstate, "57014") == 0
                ? VR_ERROR_QUERY_CANCELED
                : VR_ERROR_INTERNAL;
        PQclear(query_result);
        vr_error_set(error, error_code, "PostgreSQL rejected a parameterized query");
        if (error && PQstatus(slot->connection) == CONNECTION_BAD)
            error->db_fault = VR_DB_FAULT_CONNECTION;
        else vr_error_mark_database(error);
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

/* Dedicated optional H1 owner. Never run arbitrary caller SQL. Holding the
 * try-acquired single-pool mutex through this private session avoids an
 * unbounded release path or returning a pending connection to another user.
 * Caller must exclude legacy pool users/close and finish on this thread. */
struct vr_db_recommend_read {
    vr_db_pool *pool;
    int64_t deadline;
    const atomic_bool *cancel,*stopping;
    vr_db_recommend_read_kind kind;
    unsigned phase;
    bool selected,bounds;
    char task[64];
    char params[4][2049];
};
static int64_t rec_now(void){
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC,&ts)!=0||ts.tv_sec<0||ts.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)ts.tv_sec*1000+ts.tv_nsec/1000000;
}
static bool rec_live(const vr_db_recommend_read *r){
    int64_t now=rec_now();
    return now>=0&&now<r->deadline&&(!r->cancel||!atomic_load(r->cancel))&&
        (!r->stopping||!atomic_load(r->stopping));
}
static void rec_fail(vr_error *e){
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"bounded recommendation database read unavailable");
}
static void rec_release(vr_db_recommend_read *r,bool discard){
    if(!r->pool)return;
    vr_db_pool *p=r->pool;
    if(discard){
        PGconn *c=detach_connection(&p->connections[0]);
        if(c){
            int fd=PQsocket(c);
            /* libpq owns fd; never close the numeric fd directly. Stop
             * network I/O before PQfinish (including SSL termination).
             * No PQcancel, server wait, reset, or reconnect. */
            if(fd>=0)(void)shutdown(fd,SHUT_RDWR);
            PQfinish(c);
        }
    }
    p->connections[0].leased=false;
    r->pool=NULL;
    (void)pthread_cond_broadcast(&p->available);
    (void)pthread_mutex_unlock(&p->mutex);
}
static bool rec_poll(vr_db_recommend_read *r,PGconn *c,short events,short *observed){
    while(rec_live(r)){
        int64_t now=rec_now();
        if(now<0||now>=r->deadline)return false;
        int64_t remain=r->deadline-now; /* both operands nonnegative */
        int wait=remain>20?20:(int)remain;
        struct pollfd p={.fd=PQsocket(c),.events=events};
        if(p.fd<0)return false;
        int n=poll(&p,1,wait);
        if(n<0){if(errno==EINTR)continue;return false;}
        if(!n)continue;
        if(p.revents&(POLLERR|POLLHUP|POLLNVAL))return false;
        if(p.revents&events){*observed=p.revents;return rec_live(r);}
    }
    return false;
}
static bool rec_wire(vr_db_recommend_read *r,const char *sql,int n,const char *const values[],
    ExecStatusType expected,const char *tag,PGresult **out,vr_error *e){
    PGresult *reply=NULL;
    if(!r->pool||!rec_live(r))goto failure;
    PGconn *c=r->pool->connections[0].connection;
    if(!c||PQstatus(c)!=CONNECTION_OK||PQisnonblocking(c)!=1||
       !PQsendQueryParams(c,sql,n,NULL,values,NULL,NULL,0))goto failure;
    for(;;){
        if(!rec_live(r))goto failure;
        int pending=PQflush(c);
        if(pending<0)goto failure;
        if(!pending)break;
        short got=0;
        if(!rec_poll(r,c,POLLOUT|POLLIN,&got))goto failure;
        if((got&POLLIN)&&!PQconsumeInput(c))goto failure;
    }
    for(;;){
        if(!rec_live(r)||PQstatus(c)!=CONNECTION_OK)goto failure;
        if(PQisBusy(c)){
            short got=0;
            if(!rec_poll(r,c,POLLIN,&got)||!PQconsumeInput(c))goto failure;
            continue;
        }
        PGresult *next=PQgetResult(c);
        if(!next)break;
        if(reply||PQresultStatus(next)!=expected||
           (tag&&strcmp(PQcmdStatus(next),tag)!=0)){
            PQclear(next);goto failure;
        }
        reply=next;
    }
    if(!reply||!rec_live(r)||PQstatus(c)!=CONNECTION_OK)goto failure;
    *out=reply;
    return true;
failure:
    if(reply)PQclear(reply);
    rec_release(r,true);rec_fail(e);return false;
}
static bool rec_command(vr_db_recommend_read *r,const char *sql,const char *tag,vr_error *e){
    PGresult *reply=NULL;
    if(!rec_wire(r,sql,0,NULL,PGRES_COMMAND_OK,tag,&reply,e))return false;
    PQclear(reply);return true;
}
bool vr_db_recommend_read_begin(vr_db_pool *pool,vr_db_recommend_read_kind kind,
    int64_t deadline,const atomic_bool *cancel,const atomic_bool *stopping,
    vr_db_recommend_read **out,vr_error *e){
    if(!pool||!out||*out||pool->connection_count!=1U||
       (kind!=VR_DB_RECOMMEND_COOKIE&&kind!=VR_DB_RECOMMEND_SNAPSHOT)){
        rec_fail(e);return false;
    }
    vr_db_recommend_read *r=calloc(1,sizeof(*r));
    if(!r){rec_fail(e);return false;}
    r->kind=kind;r->deadline=deadline;r->cancel=cancel;r->stopping=stopping;
    if(!rec_live(r)||pthread_mutex_trylock(&pool->mutex)!=0){free(r);rec_fail(e);return false;}
    if(pool->closing||pool->connections[0].leased||!pool->connections[0].connection||!rec_live(r)){
        (void)pthread_mutex_unlock(&pool->mutex);free(r);rec_fail(e);return false;
    }
    r->pool=pool;pool->connections[0].leased=true;
    PGconn *c=pool->connections[0].connection;
    /* Require an already-idle, healthy connection. Neither this check nor
     * setting libpq nonblocking mode initiates any network operation. */
    int fd=PQsocket(c);
    int flags=fd<0?-1:fcntl(fd,F_GETFL);
    if(flags<0||!(flags&O_NONBLOCK)||PQstatus(c)!=CONNECTION_OK||
       PQtransactionStatus(c)!=PQTRANS_IDLE||PQsetnonblocking(c,1)!=0||PQisBusy(c))goto discard;
    PGresult *unexpected=PQgetResult(c);
    if(unexpected){PQclear(unexpected);goto discard;}
    if(!rec_command(r,"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY","BEGIN",e)||
       !rec_command(r,"SET LOCAL search_path TO pg_catalog, public","SET",e)||
       !rec_command(r,"SET LOCAL statement_timeout='3000ms'","SET",e)||
       !rec_command(r,"SET LOCAL log_parameter_max_length=0","SET",e)||
       !rec_command(r,"SET LOCAL log_parameter_max_length_on_error=0","SET",e))goto discard;
    if(PQtransactionStatus(c)!=PQTRANS_INTRANS)goto discard;
    *out=r;vr_error_clear(e);return true;
discard:
    rec_release(r,true);free(r);rec_fail(e);return false;
}
static bool rec_task(const char *s){
    static const char prefix[]="bilibili.tags.";
    if(!s)return true;
    size_t p=sizeof(prefix)-1U;
    if(strnlen(s,64U)!=p+36U||memcmp(s,prefix,p))return false;
    s+=p;
    for(size_t i=0;i<36U;i++){
        if(i==8U||i==13U||i==18U||i==23U){if(s[i]!='-')return false;}
        else if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    }
    return true;
}
static bool rec_param(const char *s){
    if(!s)return false;
    size_t n=strnlen(s,2049U);
    if(!n||n>2048U)return false;
    for(size_t i=0;i<n;i++)if((unsigned char)s[i]<32U||(unsigned char)s[i]==127U)return false;
    return true;
}
static bool rec_cell(PGresult *r,int col,const char *s){
    return PQntuples(r)==1&&col<PQnfields(r)&&!PQgetisnull(r,0,col)&&
        (size_t)PQgetlength(r,0,col)==strlen(s)&&!memcmp(PQgetvalue(r,0,col),s,strlen(s));
}
static bool rec_shape(PGresult *r,int cols,bool optional){
    if(PQnfields(r)!=cols||PQntuples(r)>1||(!optional&&PQntuples(r)!=1))return false;
    size_t total=0;
    for(int i=0;i<PQntuples(r);++i)for(int j=0;j<cols;++j){
        int n=PQgetlength(r,i,j);
        if(n<0||(size_t)n>4194304U-total)return false;
        total+=(size_t)n;
    }
    return true;
}
static bool rec_selected(PGresult *r){
    if(!rec_cell(r,1,"true")||!rec_cell(r,2,"true")||!rec_cell(r,3,"true")||
       PQgetisnull(r,0,0))return false;
    const char *s=PQgetvalue(r,0,0);
    int n=PQgetlength(r,0,0);unsigned count=0;
    if(n<1||n>3)return false;
    for(int i=0;i<n;i++){if(s[i]<'0'||s[i]>'9')return false;count=count*10U+(unsigned)(s[i]-'0');}
    return count>0U&&count<=200U;
}
bool vr_db_recommend_read_query(vr_db_recommend_read *r,vr_db_recommend_read_id id,
    int n,const char *const v[],vr_db_result **out,vr_error *e){
    const char *sql=NULL;int cols=0;bool optional=false;
    if(!r||!r->pool||!out||*out||n<0||(n&&!v))goto rejected;
    if(!rec_live(r)){rec_release(r,true);goto rejected;}
    if(r->kind==VR_DB_RECOMMEND_COOKIE){
        if(id!=VR_DB_RECOMMEND_READ_COOKIE||r->phase||n)goto rejected;
        sql=rec_cookie_sql;cols=1;
    }else switch(id){
    case VR_DB_RECOMMEND_READ_BOUNDS:
        if(r->phase||n!=1||!rec_task(v[0]))goto rejected;
        if(v[0])memcpy(r->task,v[0],strlen(v[0])+1U);
        sql=rec_bounds_sql;cols=1;break;
    case VR_DB_RECOMMEND_READ_PROFILE:
        if(r->phase!=1U||!r->bounds||n)goto rejected;
        sql=rec_profile_sql;cols=2;break;
    case VR_DB_RECOMMEND_READ_SELECTION:
        if(r->phase!=2U||n!=4)goto rejected;
        for(int i=0;i<4;i++)if(!rec_param(v[i]))goto rejected;
        for(int i=0;i<4;i++)memcpy(r->params[i],v[i],strlen(v[i])+1U);
        sql=rec_selection_sql;cols=4;break;
    case VR_DB_RECOMMEND_READ_CREDENTIAL:
        if(r->phase!=3U||!r->selected||n!=4)goto rejected;
        for(int i=0;i<4;i++)if(!rec_param(v[i])||strcmp(r->params[i],v[i]))goto rejected;
        sql=rec_credential_sql;cols=1;break;
    case VR_DB_RECOMMEND_READ_SUMMARY:
        if(r->phase!=4U||n!=1||!v[0]||!rec_task(v[0])||strcmp(r->task,v[0]))goto rejected;
        sql=rec_summary_sql;cols=2;optional=true;break;
    default:goto rejected;
    }
    PGresult *reply=NULL;
    if(!rec_wire(r,sql,n,v,PGRES_TUPLES_OK,NULL,&reply,e))return false;
    if(!rec_shape(reply,cols,optional)||PQtransactionStatus(r->pool->connections[0].connection)!=PQTRANS_INTRANS){
        PQclear(reply);rec_release(r,true);goto rejected;
    }
    if(id==VR_DB_RECOMMEND_READ_BOUNDS)r->bounds=rec_cell(reply,0,"t");
    if(id==VR_DB_RECOMMEND_READ_SELECTION)r->selected=rec_selected(reply);
    *out=wrap_result(NULL,0U,reply,VR_DB_RESULT_ROWS,false,e);
    if(!*out){rec_release(r,true);return false;}
    ++r->phase;vr_error_clear(e);return true;
rejected:
    rec_fail(e);return false;
}
bool vr_db_recommend_read_finish(vr_db_recommend_read **owned,vr_error *e){
    if(!owned||!*owned){rec_fail(e);return false;}
    vr_db_recommend_read *r=*owned;*owned=NULL;bool ok=false;
    if(r->pool){
        if(rec_live(r)&&rec_command(r,"ROLLBACK","ROLLBACK",e)){
            PGconn *c=r->pool->connections[0].connection;
            ok=PQtransactionStatus(c)==PQTRANS_IDLE&&PQstatus(c)==CONNECTION_OK&&
                PQsetnonblocking(c,0)==0&&rec_live(r);
        }
        rec_release(r,!ok);
    }
    free(r);
    if(ok)vr_error_clear(e);else rec_fail(e);
    return ok;
}
void vr_db_recommend_read_abort(vr_db_recommend_read **owned){
    if(!owned||!*owned)return;
    vr_error e={0};(void)vr_db_recommend_read_finish(owned,&e);
}

static bool pool_query(bool prepared, vr_db_pool *pool, const char *sql,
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
    if (!execute_query(&pool->connections[connection_index], prepared, sql,
                       parameter_count, values, &query_result, &kind, error)) {
        release_connection(pool, connection_index);
        return false;
    }
    *result = wrap_result(pool, connection_index, query_result, kind, true, error);
    return *result != NULL;
}

bool vr_db_query_params(vr_db_pool *pool, const char *sql,
                        int parameter_count, const char *const values[],
                        vr_db_result **result, vr_error *error) {
    return pool_query(false, pool, sql, parameter_count, values, result, error);
}

bool vr_db_query_prepared(vr_db_pool *pool, const char *sql,
                          int parameter_count, const char *const values[],
                          vr_db_result **result, vr_error *error) {
    return pool_query(true, pool, sql, parameter_count, values, result, error);
}

static bool begin_transaction(vr_db_pool *pool, vr_db_transaction **transaction,
                              bool read_only, vr_error *error) {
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
    result = PQexec(pool->connections[connection_index].connection,
                    read_only ? "BEGIN READ ONLY" : "BEGIN");
    if (result == NULL || PQresultStatus(result) != PGRES_COMMAND_OK) {
        const bool disconnected = !result || PQstatus(pool->connections[connection_index].connection) == CONNECTION_BAD;
        if (result != NULL) {
            PQclear(result);
        }
        release_connection(pool, connection_index);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to begin PostgreSQL transaction");
        if (error) error->db_fault = disconnected ? VR_DB_FAULT_CONNECTION : VR_DB_FAULT_QUERY;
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

bool vr_db_transaction_begin(vr_db_pool *pool, vr_db_transaction **transaction, vr_error *error) {
    return begin_transaction(pool, transaction, false, error);
}

bool vr_db_transaction_begin_read_only(vr_db_pool *pool, vr_db_transaction **transaction, vr_error *error) {
    return begin_transaction(pool, transaction, true, error);
}

static bool transaction_query(bool prepared, vr_db_transaction *transaction, const char *sql,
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
    if (!execute_query(&transaction->pool->connections[transaction->connection_index],
                       prepared, sql, parameter_count, values, &query_result, &kind, error)) {
        return false;
    }
    *result = wrap_result(transaction->pool, transaction->connection_index,
                          query_result, kind, false, error);
    return *result != NULL;
}

bool vr_db_transaction_query(vr_db_transaction *transaction, const char *sql,
                             int parameter_count, const char *const values[],
                             vr_db_result **result, vr_error *error) {
    return transaction_query(false, transaction, sql, parameter_count, values, result, error);
}

bool vr_db_transaction_query_prepared(vr_db_transaction *transaction, const char *sql,
                                      int parameter_count, const char *const values[],
                                      vr_db_result **result, vr_error *error) {
    return transaction_query(true, transaction, sql, parameter_count, values, result, error);
}

bool vr_db_transaction_commit(vr_db_transaction *transaction, vr_error *error) {
    return vr_db_transaction_commit_checked(transaction, NULL, error);
}

bool vr_db_transaction_commit_checked(vr_db_transaction *transaction, bool *unknown,
                                      vr_error *error) {
    PGresult *result;
    bool succeeded;
    if (unknown) *unknown = true;
    if (transaction == NULL || !transaction->active) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "PostgreSQL transaction is not active");
        return false;
    }
    PGconn *connection = transaction->pool->connections[transaction->connection_index].connection;
    result = PQexec(connection, "COMMIT");
    /* Only a COMMIT tag confirms success. A later ROLLBACK cannot establish
     * the outcome of a lost reply. Recognize explicit server rejection only
     * after ReadyForQuery, excluding connection and completion-unknown codes. */
    const bool command = result && PQresultStatus(result) == PGRES_COMMAND_OK;
    succeeded = command && strcmp(PQcmdStatus(result), "COMMIT") == 0;
    const char *state = result ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : NULL;
    const bool rejected = (command && strcmp(PQcmdStatus(result), "ROLLBACK") == 0) ||
        (state && PQresultStatus(result) == PGRES_FATAL_ERROR && connection_idle(connection) &&
         strncmp(state, "08", 2) != 0 && strcmp(state, "40003") != 0);
    const bool uncertain = !succeeded && !rejected;
    if (unknown) *unknown = uncertain;
    PQclear(result);
    transaction->active = false;
    release_connection_checked(transaction->pool, transaction->connection_index, uncertain);
    free(transaction);
    if (!succeeded) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to commit PostgreSQL transaction");
        if (error) error->db_fault = uncertain ? VR_DB_FAULT_COMMIT_UNKNOWN : VR_DB_FAULT_QUERY;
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

static vr_db_transaction *take_transaction(vr_db_transaction **transaction) {
    if (transaction == NULL) return NULL;
    vr_db_transaction *owned = *transaction;
    *transaction = NULL;
    return owned;
}

bool vr_db_transaction_commit_owned(vr_db_transaction **transaction, vr_error *error) {
    return vr_db_transaction_commit(take_transaction(transaction), error);
}

void vr_db_transaction_rollback_owned(vr_db_transaction **transaction) {
    vr_db_transaction_rollback(take_transaction(transaction));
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
