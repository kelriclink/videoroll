#define _POSIX_C_SOURCE 200809L
#include "standalone_preflight.h"
#include "videoroll/config.h"
#include "videoroll/management.h"
#include "videoroll/outbox_audit.h"
#include "videoroll/outbox_publish_dispatch.h"
#include "yyjson.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unicode/utf8.h>

static const struct { int64_t version; const char *checksum; } migrations[] = {
#include "vr_migrations.inc"
};
enum { MIGRATIONS = sizeof(migrations) / sizeof(migrations[0]) };

static const char counts_sql[] =
    "SELECT"
    " (SELECT count(*) FROM tasks WHERE runtime_owner IS DISTINCT FROM 'rust') AS legacy_tasks,"
    " (SELECT count(*) FROM pipeline_runs WHERE engine<>'rust-v2'"
    " AND state NOT IN ('succeeded','failed','canceled','completed','superseded')) AS legacy_workflows,"
    " (SELECT count(*) FROM operation_inbox i WHERE i.runtime_engine='python'"
    " AND (i.status NOT IN ('completed','succeeded','failed','canceled') OR i.lease_owner IS NOT NULL OR i.lease_until IS NOT NULL)"
    " AND NOT (i.status='processing' AND i.lease_owner='rust-v2'"
    " AND EXISTS(SELECT 1 FROM publish_jobs j JOIN tasks t ON t.id=j.task_id"
    " JOIN pipeline_runs w ON w.task_id=t.id AND w.engine='rust-v2'"
    " AND w.request_json->'bilibili_direct_v1'->>'publish_job_id'=j.id::text"
    " WHERE j.operation_key=i.operation_key AND j.platform::text='bilibili' AND t.runtime_owner='rust')))"
    " AS legacy_operations,"
    " (SELECT count(*) FROM render_executions WHERE runtime_engine='python'"
    " AND state NOT IN ('completed','failed','canceled','lost')"
    " AND NOT (state='succeeded' AND finished_at IS NOT NULL)) AS legacy_render_executions,"
    " (SELECT count(*) FROM publish_jobs WHERE state::text='unknown'"
    " OR (state::text='submitted' AND COALESCE(NULLIF(external_id,''),NULLIF(external_url,''),NULLIF(bvid,''),NULLIF(aid,'')) IS NULL)) AS uncertain_publications";

static bool flag(const char *name) {
    const char *value = getenv(name);
    return value && !strcmp(value, "true");
}

static bool allowed(const vr_config *cfg) {
    return flag("VIDEOROLL_V2_STANDALONE") && vr_outbox_publish_native_only() &&
           !cfg->legacy_publish_allowed && !cfg->compat_writes_allowed && !cfg->legacy_orchestrator_url &&
           !cfg->compat_orchestrator_url && !cfg->worker_gateway && !flag("VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX") &&
           (!cfg->social_publish_allowed || (cfg->social_publisher_url &&
            !strcmp(cfg->social_publisher_url, "http://127.0.0.1:18087")));
}

static bool secret_ready(const vr_config *cfg) {
    const char *s = cfg->legacy_internal_secret;
    size_t off, n;
    if (!s || !vr_management_trim_unicode_space(s, strlen(s), &off, &n) || n < 16) return false;
    for (int32_t i = 0; i < (int32_t)n;) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)s + off, i, (int32_t)n, cp);
        if (cp < 0) return false;
    }
    /* Longer values cannot equal either rejected development default. */
    if (n > 64) return true;
    char value[65];
    memcpy(value, s + off, n);
    value[n] = 0;
    vr_config trimmed = {.legacy_internal_secret = value};
    vr_error error;
    return vr_config_validate_internal_service(&trimmed, &error);
}

static bool query(vr_db_transaction *tx, const char *sql, vr_db_result **rows) {
    vr_error error;
    vr_db_result_free(*rows);
    *rows = NULL;
    return vr_db_transaction_query(tx, sql, 0, NULL, rows, &error);
}

static bool number(const char *s, int64_t *out) {
    if (!s || !*s) return false;
    errno = 0;
    char *end;
    intmax_t n = strtoimax(s, &end, 10);
    if (errno || *end || n < INT64_MIN || n > INT64_MAX) return false;
    *out = (int64_t)n;
    return true;
}

/* Invalid compiled versions come first in manifest order, then versions
 * unknown to the binary. SQLx stores SHA-384 over the original SQL bytes. */
static bool check_schema(vr_db_transaction *tx, yyjson_mut_doc *doc, yyjson_mut_val *root, bool *valid) {
    vr_db_result *r = NULL;
    yyjson_mut_val *invalid = yyjson_mut_arr(doc), *missing = yyjson_mut_arr(doc);
    bool seen[MIGRATIONS] = {false}, bad[MIGRATIONS] = {false};
    bool ok = false;
    if (!invalid || !missing || !query(tx, "SELECT to_regclass('public._sqlx_migrations') IS NOT NULL", &r)) goto done;
    const char *present = vr_db_result_value(r, 0, 0, NULL);
    if (!present) goto done;
    if (!strcmp(present, "t")) {
        if (!query(tx, "SELECT version,success,encode(checksum,'hex') FROM public._sqlx_migrations LIMIT 4097", &r) ||
            vr_db_result_rows(r) > 4096) goto done;
        for (size_t i = 0; i < vr_db_result_rows(r); ++i) {
            int64_t version;
            if (!number(vr_db_result_value(r, i, 0, NULL), &version)) goto done;
            size_t j = 0;
            while (j < MIGRATIONS && migrations[j].version != version) ++j;
            if (j == MIGRATIONS) {
                if (!yyjson_mut_arr_add_sint(doc, invalid, version)) goto done;
                continue;
            }
            const char *success = vr_db_result_value(r, i, 1, NULL);
            const char *hash = vr_db_result_value(r, i, 2, NULL);
            bad[j] = seen[j] || !success || strcmp(success, "t") || !hash || strcmp(hash, migrations[j].checksum);
            seen[j] = true;
        }
    } else if (strcmp(present, "f")) goto done;
    size_t prefix = 0;
    for (size_t j = 0; j < MIGRATIONS; ++j) {
        if (!seen[j] && !yyjson_mut_arr_add_sint(doc, missing, migrations[j].version)) goto done;
        if (bad[j] && !yyjson_mut_arr_insert(invalid, yyjson_mut_sint(doc, migrations[j].version), prefix++))
            goto done;
    }
    *valid = !yyjson_mut_arr_size(invalid) && !yyjson_mut_arr_size(missing);
    ok = *valid || (yyjson_mut_obj_add_val(doc, root, "invalid_migrations", invalid) &&
         yyjson_mut_obj_add_val(doc, root, "missing_migrations", missing) &&
         yyjson_mut_obj_add_str(doc, root, "note", "explicit offline migration required; no schema writes performed") &&
         yyjson_mut_obj_add_bool(doc, root, "ready", false));
done:
    vr_db_result_free(r);
    return ok;
}

static bool optional(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, const char *value) {
    return value ? yyjson_mut_obj_add_strcpy(d, o, key, value) : yyjson_mut_obj_add_null(d, o, key);
}

static bool checks(vr_db_transaction *tx, const vr_config *cfg, bool startup, bool storage,
                   yyjson_mut_doc *d, yyjson_mut_val *root, bool *ready) {
    vr_db_result *r = NULL;
    yyjson_doc *audit = NULL;
    char *text = NULL;
    vr_error error;
    bool ok = false, ledger = false, historical = true, legacy_clear = true;
    bool needs_sau = cfg->social_publish_allowed;
    yyjson_mut_val *collation = yyjson_mut_obj_add_obj(d, root, "database_collation");
    yyjson_mut_val *counts = yyjson_mut_obj_add_obj(d, root, "historical_blockers");
    if (!collation || !counts || !query(tx,
        "SELECT datcollversion,pg_database_collation_actual_version(oid) FROM pg_database"
        " WHERE datname=current_database()", &r) || vr_db_result_rows(r) != 1) goto done;
    const char *recorded = vr_db_result_value(r, 0, 0, NULL);
    const char *actual = vr_db_result_value(r, 0, 1, NULL);
    bool compatible = recorded && actual ? !strcmp(recorded, actual) : recorded == actual;
    if (!optional(d, collation, "actual", actual) ||
        !yyjson_mut_obj_add_bool(d, collation, "compatible", compatible) ||
        !optional(d, collation, "recorded", recorded)) goto done;

    /* Emit keys in serde_json map order, not SQL projection order. */
    static const int order[] = {2, 3, 0, 1, 4};
    if (!query(tx, counts_sql, &r) || vr_db_result_rows(r) != 1 || vr_db_result_columns(r) != 5) goto done;
    for (size_t i = 0; i < 5; ++i) {
        int64_t value;
        size_t col = (size_t)order[i];
        const char *name = vr_db_result_column_name(r, col);
        if (!name || !number(vr_db_result_value(r, 0, col, NULL), &value) || value < 0 ||
            !yyjson_mut_obj_add(counts, yyjson_mut_strcpy(d, name), yyjson_mut_sint(d, value))) goto done;
        if (value && !(startup && col == 4)) historical = false;
    }
    if (!vr_outbox_audit_snapshot(tx, &text, &ledger, &error)) goto done;
    audit = yyjson_read(text, strlen(text), 0);
    yyjson_val *outbox = yyjson_doc_get_root(audit);
    yyjson_val *groups = yyjson_obj_get(outbox, "groups"), *group;
    if (!yyjson_is_arr(groups)) goto done;
    size_t i, n;
    yyjson_arr_foreach(groups, i, n, group) {
        const char *status = yyjson_get_str(yyjson_obj_get(group, "status"));
        const char *kind = yyjson_get_str(yyjson_obj_get(group, "disposition"));
        if (!status || !kind) goto done;
        if (!strcmp(kind, "native_sau_queue")) needs_sau = true;
        if (!strcmp(kind, "legacy_unattempted") ||
            (!strcmp(kind, "requires_reconciliation") && strncmp(status, "native_", 7))) legacy_clear = false;
    }
    bool secret = secret_ready(cfg);
    bool sau = !needs_sau || (flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH") &&
                              flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK"));
    *ready = historical && (startup ? legacy_clear : ledger) && storage && secret && sau && compatible;
    ok = yyjson_mut_obj_add_bool(d, root, "internal_secret_configured", secret) &&
         yyjson_mut_obj_add_str(d, root, "mode", startup ? "startup" : "cutover") &&
         yyjson_mut_obj_add_bool(d, root, "native_sau_configured_if_required", sau) &&
         yyjson_mut_obj_add_str(d, root, "note", "read-only admission, not proof of external runtime shutdown, "
                                "credential validity, GPU availability or platform parity") &&
         yyjson_mut_obj_add_val(d, root, "outbox", yyjson_val_mut_copy(d, outbox)) &&
         yyjson_mut_obj_add_bool(d, root, "ready", *ready) &&
         yyjson_mut_obj_add_bool(d, root, "storage_directory_exists", storage);
done:
    yyjson_doc_free(audit);
    free(text);
    vr_db_result_free(r);
    return ok;
}

static char *preflight(vr_db_pool *db, const vr_config *cfg, bool startup, bool *ready) {
    vr_error error;
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    bool valid = false;
    char *output = NULL;
    struct stat st;
    bool storage = cfg->storage_root[0] == '/' && !stat(cfg->storage_root, &st) && S_ISDIR(st.st_mode);
    if (!root || !vr_db_transaction_begin_read_only(db, &tx, &error)) goto done;
    yyjson_mut_doc_set_root(doc, root);
    bool ok = query(tx, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY", &r) &&
              query(tx, "SELECT set_config('row_security','off',true),set_config('statement_timeout','10s',true),"
                        "set_config('lock_timeout','500ms',true)", &r) &&
              check_schema(tx, doc, root, &valid) &&
              (!valid || checks(tx, cfg, startup, storage, doc, root, ready));
    if (vr_db_transaction_rollback_checked(tx) && ok)
        output = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES, NULL);
done:
    vr_db_result_free(r);
    yyjson_mut_doc_free(doc);
    return output;
}

/* A cutover expects legacy rows. Check configuration and the two schema
 * prerequisites, not the standalone startup readiness checks. */
bool vr_ownership_bulk_preflight(vr_db_pool *db, const vr_config *cfg) {
    if (!allowed(cfg)) return false;
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL;
    vr_error error;
    bool valid = false, ok = false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    if (root && vr_db_transaction_begin_read_only(db, &tx, &error)) {
        ok = query(tx, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY", &r) &&
             query(tx, "SET LOCAL row_security=off", &r) &&
             query(tx, "SET LOCAL statement_timeout='10s'", &r) &&
             query(tx, "SET LOCAL lock_timeout='500ms'", &r) &&
             check_schema(tx, doc, root, &valid) && valid &&
             query(tx, "SELECT datcollversion IS NOT DISTINCT FROM pg_database_collation_actual_version(oid)"
                       " FROM pg_database WHERE datname=current_database()", &r);
        const char *compatible = ok && vr_db_result_rows(r) == 1 ? vr_db_result_value(r, 0, 0, NULL) : NULL;
        ok = compatible && !strcmp(compatible, "t");
        ok = vr_db_transaction_rollback_checked(tx) && ok;
    }
    vr_db_result_free(r);
    yyjson_mut_doc_free(doc);
    return ok;
}

int vr_standalone_preflight(bool startup) {
    vr_config cfg;
    vr_db_pool *db = NULL;
    vr_error error;
    bool ready = false;
    if (!vr_config_load(&cfg, &error) || !*cfg.database_url || !allowed(&cfg)) {
        fputs("standalone-preflight requires valid standalone and native-only configuration\n", stderr);
        return 1;
    }
    if (!vr_db_pool_open(cfg.database_url, 1, 10, &db, &error)) {
        fputs("standalone-preflight: database unavailable\n", stderr);
        return 1;
    }
    char *report = preflight(db, &cfg, startup, &ready);
    vr_db_pool_close(db);
    bool printed = report && puts(report) != EOF && fflush(stdout) == 0;
    free(report);
    if (!printed) fputs("standalone-preflight: no reliable report\n", stderr);
    else if (!ready) fputs("Error: standalone deployment preflight failed\n", stderr);
    return printed && ready ? 0 : 1;
}
