#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_receipt_resolve.h"
#include "videoroll/agent_verification.h"
#include "sau_receipt_reconcile.h"
#include <yyjson.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BODY_LIMIT (2U * 1024U * 1024U)

typedef struct {
    yyjson_val *platform, *external, *evidence;
    bool confirmed;
    char account[37];
} receipt_input;

static bool uuid(const char *text, size_t length, char out[37]) {
    unsigned char bytes[16];
    if (!vr_agent_uuid_parse(text, length, bytes)) return false;
    static const char hex[] = "0123456789abcdef";
    size_t i = 0;
    for (size_t j = 0; j < sizeof(bytes); ++j) {
        if (j == 4 || j == 6 || j == 8 || j == 10) out[i++] = '-';
        out[i++] = hex[bytes[j] >> 4];
        out[i++] = hex[bytes[j] & 15U];
    }
    out[i] = '\0';
    return true;
}

static bool enabled(void) {
    static const char *const keys[] = {"VIDEOROLL_V2_NATIVE_OUTBOX_ONLY",
        "VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH", "VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); ++i) {
        const char *value = getenv(keys[i]);
        if (!value || strcmp(value, "true")) return false;
    }
    return true;
}

static bool string_eq(yyjson_val *v, const char *s) {
    return yyjson_is_str(v) && yyjson_get_len(v) == strlen(s) &&
        !memcmp(yyjson_get_str(v), s, strlen(s));
}

static bool read_input(yyjson_val *root, receipt_input *in) {
    static const char *const names[] = {"platform", "account_id", "external_id", "evidence", "confirmed_in_creator_center"};
    yyjson_val *fields[5] = {0};
    if (yyjson_is_obj(root) && yyjson_obj_size(root) == 5) {
        size_t i, max;
        yyjson_val *key, *value;
        yyjson_obj_foreach(root, i, max, key, value) {
            size_t j = 0;
            while (j < 5 && !string_eq(key, names[j])) ++j;
            if (j == 5 || fields[j]) return false;
            fields[j] = value;
        }
    } else if (yyjson_is_arr(root) && yyjson_arr_size(root) == 5) {
        for (size_t i = 0; i < 5; ++i) fields[i] = yyjson_arr_get(root, i);
    } else return false;
    for (size_t i = 0; i < 4; ++i) if (!yyjson_is_str(fields[i])) return false;
    if (!yyjson_is_bool(fields[4]) ||
        !uuid(yyjson_get_str(fields[1]), yyjson_get_len(fields[1]), in->account)) return false;
    in->platform = fields[0];
    in->external = fields[2];
    in->evidence = fields[3];
    in->confirmed = yyjson_get_bool(fields[4]);
    return true;
}

static bool trim(yyjson_val *v, const char **text, size_t *length, size_t *chars, bool controls) {
    const uint8_t *s = (const uint8_t *)yyjson_get_str(v);
    const size_t n = yyjson_get_len(v);
    if (!s || n > BODY_LIMIT || memchr(s, 0, n)) return false;
    int32_t begin = -1, end = 0;
    size_t count = 0, first = 0, last = 0;
    for (int32_t i = 0; i < (int32_t)n;) {
        const int32_t start = i;
        UChar32 cp;
        U8_NEXT(s, i, (int32_t)n, cp);
        if (cp < 0) return false;
        ++count;
        if (!u_isUWhiteSpace(cp)) {
            if (begin < 0) { begin = start; first = count; }
            end = i;
            last = count;
        }
    }
    if (begin < 0) return false;
    if (controls) {
        for (int32_t i = begin; i < end;) {
            UChar32 cp;
            U8_NEXT(s, i, end, cp);
            if ((cp < 32 || (cp >= 127 && cp <= 159)) && cp != '\n') return false;
        }
    }
    *text = (const char *)s + begin;
    *length = (size_t)(end - begin);
    *chars = last - first + 1U;
    return true;
}

static bool external_id(const receipt_input *in, char out[65]) {
    const char *s;
    size_t n, chars;
    if (!trim(in->external, &s, &n, &chars, false)) return false;
    (void)chars;
    const bool dy = string_eq(in->platform, "douyin");
    const bool xhs = string_eq(in->platform, "xiaohongshu");
    const bool ks = string_eq(in->platform, "kuaishou");
    if ((!dy && !xhs && !ks) || (dy && (n < 12 || n > 32)) ||
        (xhs && n != 24) || (ks && (n < 6 || n > 64))) return false;
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)s[i];
        const bool digit = c >= '0' && c <= '9';
        const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if ((dy && !digit) || (xhs && !digit && !(c >= 'a' && c <= 'f') && !(c >= 'A' && c <= 'F')) ||
            (ks && !digit && !alpha && c != '_' && c != '-')) return false;
        out[i] = xhs && c >= 'A' && c <= 'F' ? (char)(c + ('a' - 'A')) : (char)c;
    }
    out[n] = '\0';
    return true;
}

static char *attestation(const char *platform, const char *account, const char *external,
                         const char *evidence, size_t length) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
    char *result = NULL;
    if (root) {
        yyjson_mut_doc_set_root(doc, root);
        if (yyjson_mut_obj_add_str(doc, root, "source", "operator_creator_center") &&
            yyjson_mut_obj_add_str(doc, root, "platform", platform) &&
            yyjson_mut_obj_add_str(doc, root, "account_id", account) &&
            yyjson_mut_obj_add_str(doc, root, "external_id", external) &&
            yyjson_mut_obj_add_strn(doc, root, "evidence", evidence, length) &&
            yyjson_mut_obj_add_bool(doc, root, "confirmed_in_creator_center", true))
            result = yyjson_mut_write(doc, 0, NULL);
    }
    yyjson_mut_doc_free(doc);
    return result;
}

static bool col(vr_db_result *r, size_t i, const char *s) {
    const char *value = vr_db_result_value(r, 0, i, NULL);
    return value && !strcmp(value, s);
}

static bool query(vr_db_transaction *tx, const char *sql, int count,
                  const char *const params[], vr_db_result **r, vr_error *e) {
    vr_db_result_free(*r);
    *r = NULL;
    return vr_db_transaction_query(tx, sql, count, params, r, e);
}

/* The job and task are locked before checking the immutable terminal receipts.
 * Compare the complete expected target ledger before allowing replay or update. */
static const char proof_sql[] =
    "SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key=$1 AND runtime_engine='rust-sau-publish'"
    " AND status='completed' AND lease_owner IS NULL AND lease_until IS NULL AND request_json->>'job_id'=$2"
    " AND result_json->>'job_id'=$2 AND result_json->>'status' IN ('submitted','unknown'))"
    " AND (SELECT count(*) FROM outbox_events WHERE operation_key=$1)=1"
    " AND EXISTS(SELECT 1 FROM outbox_events WHERE operation_key=$1 AND aggregate_id=$2"
    " AND task_name='social_publisher.process_job' AND status='native_completed' AND lease_owner IS NULL AND lease_until IS NULL)";

static const char targets_sql[] =
    "WITH b AS (SELECT expected_targets FROM publish_batches WHERE id=$1::uuid AND task_id=$2::uuid),"
    " raw AS (SELECT x FROM b,LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(expected_targets)='array'"
    " THEN expected_targets ELSE '[]'::jsonb END) AS e(x)),"
    " k AS (SELECT x,CASE WHEN x->>'platform' IN ('bilibili','douyin','xiaohongshu','kuaishou')"
    " THEN (x->>'platform')||':'||(CASE WHEN jsonb_typeof(x->'account_id')='string' AND x->>'account_id'<>''"
    " THEN x->>'account_id' ELSE 'default' END) END AS key FROM raw),"
    " j AS (SELECT platform::text||':'||COALESCE(account_id::text,'default') AS key"
    " FROM publish_jobs WHERE task_id=$2::uuid AND batch_id=$1::uuid)"
    " SELECT (SELECT count(*) FROM k) BETWEEN 1 AND 64"
    " AND (SELECT count(DISTINCT key) FROM k)=(SELECT count(*) FROM k)"
    " AND NOT EXISTS(SELECT 1 FROM k WHERE jsonb_typeof(x->'key')='string' AND x->>'key'<>'' AND x->>'key'<>key),"
    " EXISTS(SELECT 1 FROM k WHERE key=$3::text||':'||($4::uuid)::text),"
    " (SELECT count(*) FROM j)=(SELECT count(*) FROM k)"
    " AND (SELECT count(DISTINCT key) FROM j)=(SELECT count(*) FROM k)"
    " AND NOT EXISTS(SELECT 1 FROM k WHERE NOT EXISTS(SELECT 1 FROM j WHERE j.key=k.key))";

int vr_sau_receipt_resolve(vr_db_pool *db, const char *task, const char *job,
                           const char *body, size_t length, const atomic_bool *cancel,
                           char **response, bool *plain_error, vr_error *error) {
    *response = NULL;
    *plain_error = false;
    vr_error_clear(error);
    if (length > BODY_LIMIT) {
        *plain_error = true;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Failed to buffer the request body: length limit exceeded");
        return 413;
    }
    yyjson_doc *doc = body && length ? yyjson_read(body, length, 0) : NULL;
    if (!doc) {
        *plain_error = true;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Failed to parse the request body as JSON");
        return 400;
    }
    receipt_input in;
    if (!read_input(yyjson_doc_get_root(doc), &in)) {
        yyjson_doc_free(doc);
        *plain_error = true;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Failed to deserialize the JSON body into the target type");
        return 422;
    }
    int status = 409;
    const char *message = "native mixed publication is not enabled";
    const char *prefix = "conflict: ";
    char external[65], active_batch[37], batch[37], key[64];
    char task_id[37], job_id[37];
    char *attest = NULL, *reply = NULL;
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL;
    if (!enabled()) goto done;
    status = 400;
    prefix = "invalid input: ";
    message = "invalid platform work ID; use the original creator-center ID, not a URL";
    if (!external_id(&in, external)) goto done;
    const char *evidence;
    size_t evidence_len, chars;
    message = "explicit creator-center confirmation and 12–2000 characters of evidence required";
    if (!in.confirmed || !trim(in.evidence, &evidence, &evidence_len, &chars, true) || chars < 12 || chars > 2000) goto done;
    status = 500;
    if (!task || !job || !uuid(task, strlen(task), task_id) || !uuid(job, strlen(job), job_id)) goto done;
    const char *platform = yyjson_get_str(in.platform);
    attest = attestation(platform, in.account, external, evidence, evidence_len);
    if (!attest || !vr_db_transaction_begin(db, &tx, error) ||
        !query(tx, "SET LOCAL statement_timeout='5000ms'", 0, NULL, &r, error)) goto done;
    if (cancel && atomic_load(cancel)) goto done;
    if (!query(tx, "SELECT status::text,runtime_owner,COALESCE(active_publish_batch_id::text,'') FROM tasks WHERE id=$1::uuid FOR UPDATE",
        1, (const char *const[]){task_id}, &r, error)) goto done;
    if (vr_db_result_rows(r) == 0) { status = 404; message = "task not found"; goto done; }
    if (!col(r, 0, "canceled") && col(r, 1, "rust")) {
        const char *a = vr_db_result_value(r, 0, 2, NULL);
        if (!a || strlen(a) >= sizeof(active_batch)) goto done;
        (void)snprintf(active_batch, sizeof(active_batch), "%s", a);
    } else { status = 409; message = "task is not an active Rust-owned publication"; goto done; }
    if (!query(tx, "SELECT id FROM accounts WHERE id=$1::uuid AND platform::text=$2 FOR UPDATE",
        2, (const char *const[]){in.account, platform}, &r, error)) goto done;
    if (vr_db_result_rows(r) == 0) { status = 409; message = "receipt account/platform mismatch"; goto done; }
    if (!query(tx,
        "SELECT platform::text,account_id::text,batch_id::text,operation_key,"
        " started_at IS NOT NULL AND isfinite(started_at) AND lease_owner IS NULL AND lease_until IS NULL,"
        " state::text='published' AND external_id=$4 AND response_json->'operator_receipt'=$3::jsonb,"
        " state::text IN ('submitted','unknown') AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL"
        " AND response_json->'runtime'='\"rust\"'::jsonb AND response_json->'driver'='\"sau\"'::jsonb"
        " AND response_json->'receipt_verified'='false'::jsonb AND NOT (response_json ? 'operator_receipt')"
        " FROM publish_jobs WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE",
        4, (const char *const[]){job_id, task_id, attest, external}, &r, error)) goto done;
    if (vr_db_result_rows(r) == 0) { status = 404; message = "original publish job not found"; goto done; }
    if (!col(r, 0, platform) || !col(r, 1, in.account)) { status = 409; message = "receipt job identity mismatch"; goto done; }
    const char *b = vr_db_result_value(r, 0, 2, NULL);
    if (!b) { status = 409; message = "only original native mixed batches are supported"; goto done; }
    if (strcmp(b, active_batch)) { status = 409; message = "publication batch no longer owns this task"; goto done; }
    if (strlen(b) != 36U) goto done;
    (void)snprintf(batch, sizeof(batch), "%s", b);
    (void)snprintf(key, sizeof(key), "publish-job:%s", job_id);
    if (!col(r, 3, key)) { status = 409; message = "original SAU operation key mismatch"; goto done; }
    const bool started = col(r, 4, "t"), replay = col(r, 5, "t"), eligible = col(r, 6, "t");
    if (!query(tx, proof_sql, 2, (const char *const[]){key, job_id}, &r, error)) goto done;
    if (!started || !col(r, 0, "t")) { status = 409; message = "original browser execution has not settled or lacks start evidence"; goto done; }
    if (!query(tx, "SELECT request_json->'runtime'='\"rust-mixed-v1\"'::jsonb FROM publish_batches WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE",
        2, (const char *const[]){batch, task_id}, &r, error) || vr_db_result_rows(r) != 1) goto done;
    const bool mixed = col(r, 0, "t");
    if (!query(tx, targets_sql, 4, (const char *const[]){batch, task_id, platform, in.account}, &r, error)) goto done;
    if (!col(r, 0, "t")) { status = 409; message = "invalid original publish target ledger"; goto done; }
    if (!mixed || !col(r, 1, "t")) { status = 409; message = "receipt is not an expected native mixed target"; goto done; }
    if (!col(r, 2, "t")) { status = 409; message = "mixed target ledger incomplete or duplicated"; goto done; }
    if (!replay) {
        if (!eligible) { status = 409; message = "only an unresolved native SAU receipt can be attested once"; goto done; }
        char advisory[128];
        (void)snprintf(advisory, sizeof(advisory), "videoroll:sau-receipt:%s:%s", platform, external);
        if (!query(tx, "SELECT pg_advisory_xact_lock(hashtextextended($1,0))", 1, (const char *const[]){advisory}, &r, error) ||
            !query(tx, "SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE platform::text=$1 AND external_id=$2 AND id<>$3::uuid)",
                3, (const char *const[]){platform, external, job_id}, &r, error)) goto done;
        if (col(r, 0, "t")) { status = 409; message = "platform work ID already belongs to another original publish job"; goto done; }
        if (cancel && atomic_load(cancel)) goto done;
        if (!query(tx, "UPDATE publish_jobs SET state='published',external_id=$2,"
            " response_json=response_json||jsonb_build_object('operator_receipt',$3::jsonb,'operator_confirmed_at',"
            " to_char(clock_timestamp() AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')),"
            " finished_at=now(),updated_at=now() WHERE id=$1::uuid",
            3, (const char *const[]){job_id, external, attest}, &r, error)) goto done;
        unsigned long affected = 0;
        if (!vr_db_result_affected_rows(r, &affected) || affected != 1) goto done;
        if (!vr_publish_sau_receipt_reconcile(tx, task_id, batch, error)) {
            if (error && error->code == VR_ERROR_CONFLICT) {
                status = 409;
                message = error->message;
            }
            goto done;
        }
    }
    char json[300];
    int n = snprintf(json, sizeof(json), "{\"job_id\":\"%s\",\"batch_id\":\"%s\",\"state\":\"published\",\"external_id\":\"%s\",\"verification\":\"operator_creator_center\"}",
        job_id, batch, external);
    if (n < 0 || (size_t)n >= sizeof(json) || !(reply = strdup(json))) goto done;
    if (cancel && atomic_load(cancel)) goto done;
    const bool committed = vr_db_transaction_commit(tx, error);
    tx = NULL;
    if (committed) { *response = reply; reply = NULL; status = 200; }

done:
    vr_db_result_free(r);
    if (tx && !vr_db_transaction_rollback_checked(tx)) status = 500;
    yyjson_doc_free(doc);
    free(attest);
    free(reply);
    if (status == 409) {
        /* The shared reducer can put the reason in this same error buffer. */
        char detail[256];
        (void)snprintf(detail, sizeof(detail), "conflict: %.245s", message);
        vr_error_set(error, VR_ERROR_CONFLICT, "%s", detail);
    } else if (status == 404) vr_error_set(error, VR_ERROR_NOT_FOUND, "resource not found: %s", message);
    else if (status == 400) vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s%s", prefix, message);
    else if (status == 500) vr_error_set(error, VR_ERROR_INTERNAL, "internal server error");
    return status;
}
