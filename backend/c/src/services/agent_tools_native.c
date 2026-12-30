#include "agent_provider_cache.h"
#include "videoroll/rag_lexical_score.h"
#include "videoroll/rag_synthetic_rank.h"

/* Tool calls pass embedding=None (even if the initial RAG context used a vector). */
static bool score(PGresult *r, int i, const char *q, vr_rag_rank_row *row) {
    for (int j = 0; j < 7; j++)
        if (PQgetisnull(r, i, j))
            return false;
    const char *title = PQgetvalue(r, i, 2), *body = PQgetvalue(r, i, 3);
    char text[20502];
    int len = snprintf(text, sizeof(text), "%s\n%s", title, body);
    if (len < 0 || (size_t)len >= sizeof(text))
        return false;
    yyjson_doc *d = at_read(PQgetvalue(r, i, 4));
    if (!d)
        return false;
    yyjson_val *keywords = yyjson_doc_get_root(d), *v;
    vr_rag_score_span spans[30];
    size_t used = 0, j, n;
    bool ok = yyjson_arr_size(keywords) <= 30;
    yyjson_arr_foreach(keywords, j, n, v) {
        if (!ok)
            break;
        if (!yyjson_is_str(v))
            continue;
        if (yyjson_get_len(v) > 100) {
            ok = false;
            break;
        }
        spans[used++] = (vr_rag_score_span){yyjson_get_str(v), yyjson_get_len(v)};
    }
    vr_rag_lexical_score_result result;
    ok = ok && vr_rag_lexical_score((vr_rag_score_span){q, strlen(q)},
                                    (vr_rag_score_span){text, (size_t)len}, spans, used, &result);
    yyjson_doc_free(d);
    if (!ok)
        return false;
    char *end = NULL;
    row->confidence = strtof(PQgetvalue(r, i, 5), &end);
    row->term = !strcmp(PQgetvalue(r, i, 1), "term");
    row->lexical = result.score;
    return end != PQgetvalue(r, i, 5) && !*end;
}
yyjson_doc *at_native_hits(at_session *s, const char *collection, const char *query) {
    if (!query || !*query || strlen(query) > 6000 || !collection || !*collection || strlen(collection) > 96)
        return NULL;
    PGresult *r =
        at_sql(s,
               "SELECT id,kind,CASE WHEN octet_length(title)<=500 THEN title END,CASE WHEN "
               "octet_length(content)<=20000 THEN content END,CASE WHEN "
               "octet_length(keywords::text)<=20000 THEN keywords::text END,confidence,scope,CASE WHEN "
               "octet_length(source_ref)<=2048 THEN source_ref END FROM vr2_knowledge_items WHERE "
               "collection=$1 AND (scope='global' OR (scope='task' AND task_id=$2)) AND (retain_until "
               "IS NULL OR retain_until>now()) ORDER BY updated_at DESC LIMIT 1500",
               2, (const char *[]){collection, s->job->task_id});
    if (!r)
        return NULL;
    int count = PQntuples(r);
    vr_rag_rank_row *rows = calloc((size_t)count + 1, sizeof(*rows));
    vr_rag_rank_query q = {.has_limit = true, .limit = 5};
    vr_rag_rank_result result = {0};
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *a = yyjson_mut_arr(d);
    bool ok = false;
    if (!rows || !a)
        goto done;
    for (int i = 0; i < count; i++)
        if (!score(r, i, query, &rows[i]) || (i % 128 == 0 && !at_live(s)))
            goto done;
    if (!at_live(s) || vr_rag_synthetic_rank(&q, rows, (size_t)count, &result) != VR_RAG_RANK_OK)
        goto done;
    for (size_t j = 0; j < result.count; j++) {
        int i = (int)result.items[j].index;
        yyjson_mut_val *obj = yyjson_mut_obj(d);
        if (!obj || !yyjson_mut_obj_add_strcpy(d, obj, "id", PQgetvalue(r, i, 0)) ||
            !yyjson_mut_obj_add_strcpy(d, obj, "kind", PQgetvalue(r, i, 1)) ||
            !yyjson_mut_obj_add_strcpy(d, obj, "title", PQgetvalue(r, i, 2)) ||
            !yyjson_mut_obj_add_strcpy(d, obj, "content", PQgetvalue(r, i, 3)) ||
            !yyjson_mut_obj_add_real(d, obj, "score", result.items[j].score) ||
            !yyjson_mut_obj_add_strcpy(d, obj, "scope", PQgetvalue(r, i, 6)) ||
            !yyjson_mut_obj_add_val(d, obj, "source_ref",
                                    PQgetisnull(r, i, 7) ? yyjson_mut_null(d)
                                                         : yyjson_mut_strcpy(d, PQgetvalue(r, i, 7))) ||
            !yyjson_mut_arr_append(a, obj))
            goto done;
    }
    ok = true;
done:
    free(rows);
    PQclear(r);
    return at_finish(d, ok ? a : NULL);
}
