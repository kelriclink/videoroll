#include "task_ownership_audit.h"
#include "../services/subtitle_request.h"
#include "videoroll/task_publish_reconcile.h"
#include "yyjson.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char page_sql[] =
    "SELECT t.id,t.status::text,t.source_type::text,t.source_license::text"
    " FROM tasks t WHERE t.runtime_owner='python' AND ($1::uuid IS NULL OR t.id>$1)"
    " ORDER BY t.id LIMIT $2";

static const char note[] = "database preflight only; file verification and stopped-runtime "
                           "confirmation required for adoption";

const char *vr_ownership_stage(const char *status, const char *source) {
    if ((!strcmp(status, "created") || !strcmp(status, "ingested")) && !strcmp(source, "youtube"))
        return "download";
    if (!strcmp(status, "downloaded") || !strcmp(status, "audio_extracted") ||
        !strcmp(status, "asr_done") || !strcmp(status, "translated")) return "subtitle";
    if (!strcmp(status, "subtitle_ready")) return "render";
    return NULL;
}

static bool add_item(vr_db_transaction *tx, const vr_db_result *page, size_t row,
                     yyjson_mut_doc *doc, yyjson_mut_val *items, vr_error *error) {
    const char *id = vr_db_result_value(page, row, 0U, NULL);
    const char *status = vr_db_result_value(page, row, 1U, NULL);
    const char *source = vr_db_result_value(page, row, 2U, NULL);
    const char *license = vr_db_result_value(page, row, 3U, NULL);
    char reasons[512];
    if (!id || !status || !source ||
        !vr_task_ownership_blockers(tx, id, reasons, sizeof(reasons), error)) return false;

    /* As in Rust, do not consult publication evidence for an empty page or the lookahead. */
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(tx, "SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid)",
                                 1, &id, &result, error)) return false;
    const char *history = vr_db_result_value(result, 0U, 0U, NULL);
    const bool has_history = history && !strcmp(history, "t");
    const bool valid = has_history || (history && !strcmp(history, "f"));
    vr_db_result_free(result);
    if (!valid) return false;

    const char *stage = NULL;
    if (!*reasons && !has_history) {
        if (!license) return false;
        if (strcmp(license, "unknown")) stage = vr_ownership_stage(status, source);
    }

    yyjson_mut_val *item = yyjson_mut_arr_add_obj(doc, items);
    yyjson_mut_val *blockers = yyjson_mut_obj_add_arr(doc, item, "blockers");
    if (!blockers) return false;
    /* The shared read-only predicate returns fixed SQL reason codes separated by ", ". */
    for (const char *p = reasons; *p;) {
        const char *end = strstr(p, ", ");
        const size_t length = end ? (size_t)(end - p) : strlen(p);
        if (!yyjson_mut_arr_add_strncpy(doc, blockers, p, length)) return false;
        if (!end) break;
        p = end + 2;
    }
    return yyjson_mut_obj_add_bool(doc, item, "has_publish_history", has_history) &&
           (stage ? yyjson_mut_obj_add_str(doc, item, "resume_candidate", stage)
                  : yyjson_mut_obj_add_null(doc, item, "resume_candidate")) &&
           yyjson_mut_obj_add_str(doc, item, "status", status) &&
           yyjson_mut_obj_add_str(doc, item, "task_id", id);
}

static char *audit(vr_db_pool *pool, const char *after, unsigned int limit) {
    vr_db_transaction *tx = NULL;
    vr_db_result *isolation = NULL, *settings = NULL, *page = NULL, *count = NULL;
    vr_error error;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_val *items = yyjson_mut_obj_add_arr(doc, root, "items");
    char *report = NULL;
    char fetch[8];
    (void)snprintf(fetch, sizeof(fetch), "%u", limit + 1U);
    if (!items || !vr_db_transaction_begin_read_only(pool, &tx, &error)) goto done;
    yyjson_mut_doc_set_root(doc, root);
    if (!vr_db_transaction_query(tx, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY",
                                  0, NULL, &isolation, &error) ||
        !vr_db_transaction_query(tx, "SELECT set_config('statement_timeout','30s',true),"
                                      "set_config('row_security','off',true),"
                                      "set_config('lock_timeout','1s',true)", 0, NULL, &settings, &error) ||
        !vr_db_transaction_query(tx, page_sql, 2, (const char *const[]){after, fetch}, &page, &error) ||
        !vr_db_transaction_query(tx, "SELECT count(*) FROM tasks WHERE runtime_owner='python'",
                                  0, NULL, &count, &error)) goto done;

    const size_t n = vr_db_result_rows(page);
    const char *raw = vr_db_result_value(count, 0U, 0U, NULL);
    if (!raw || vr_db_result_columns(page) != 4U || n > limit + 1U) goto done;
    char *end = NULL;
    errno = 0;
    const intmax_t total = strtoimax(raw, &end, 10);
    if (errno || end == raw || *end || total < (intmax_t)n || total > INT64_MAX) goto done;
    for (size_t row = 0U; row < n && row < limit; ++row) {
        if (!add_item(tx, page, row, doc, items, &error)) goto done;
    }
    const char *next = n > limit ? vr_db_result_value(page, limit - 1U, 0U, NULL) : NULL;
    if (!(next ? yyjson_mut_obj_add_str(doc, root, "next_after", next)
               : yyjson_mut_obj_add_null(doc, root, "next_after")) ||
        !yyjson_mut_obj_add_str(doc, root, "note", note) ||
        !yyjson_mut_obj_add_sint(doc, root, "python_owned_total", (int64_t)total)) goto done;
    const bool committed = vr_db_transaction_commit(tx, &error);
    tx = NULL;
    if (committed) report = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES, NULL);
done:
    if (tx) vr_db_transaction_rollback(tx);
    yyjson_mut_doc_free(doc);
    vr_db_result_free(count);
    vr_db_result_free(page);
    vr_db_result_free(settings);
    vr_db_result_free(isolation);
    return report;
}

static bool parse_limit(const char *text, unsigned int *limit) {
    const char *digits = text + (*text == '+' || *text == '-');
    if (!*digits || digits[strspn(digits, "0123456789")]) return false;
    errno = 0;
    const intmax_t value = strtoimax(text, NULL, 10);
    if (errno || value < INT64_MIN || value > INT64_MAX) return false;
    *limit = value < 1 ? 1U : value > 1000 ? 1000U : (unsigned int)value;
    return true;
}

int vr_task_ownership_audit_main(int argc, char **argv) {
    static const char usage[] = "Usage: task-ownership-audit [--after <UUID>] [--limit <LIMIT>]\n";
    char after[37];
    unsigned int limit = 100U;
    bool has_after = false, has_limit = false;
    for (int i = 2; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
            (void)fputs(usage, stdout);
            (void)puts("Read-only paginated historical task ownership inventory. Default limit: 100.");
            return 0;
        }
        if (!strcmp(arg, "--") && i == argc - 1) break;
        const bool cursor = !strncmp(arg, "--after", 7U);
        if ((!cursor && strncmp(arg, "--limit", 7U)) || (cursor ? has_after : has_limit)) goto invalid;
        const char *value;
        if (arg[7] == '=') value = arg + 8;
        else if (!arg[7] && ++i < argc && argv[i][0] != '-') value = argv[i];
        else goto invalid;
        if (cursor) {
            if (!vr_subtitle_uuid(value, strlen(value), after)) goto invalid;
            has_after = true;
        } else {
            if (!parse_limit(value, &limit)) goto invalid;
            has_limit = true;
        }
    }

    const char *url = getenv("DATABASE_URL");
    vr_db_pool *pool = NULL;
    vr_error error;
    if (!url || !*url || !vr_db_pool_open(url, 1U, 10U, &pool, &error)) {
        (void)fputs("task-ownership-audit: unable to connect using DATABASE_URL\n", stderr);
        return 1;
    }
    char *report = audit(pool, has_after ? after : NULL, limit);
    vr_db_pool_close(pool);
    if (!report) {
        (void)fputs("task-ownership-audit: unable to read ownership inventory\n", stderr);
        return 1;
    }
    const bool written = puts(report) != EOF && fflush(stdout) == 0;
    free(report);
    if (!written) (void)fputs("task-ownership-audit: unable to write report\n", stderr);
    return written ? 0 : 1;
invalid:
    (void)fputs(usage, stderr);
    return 2;
}
