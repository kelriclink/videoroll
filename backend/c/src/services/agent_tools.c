#include "agent_tools_internal.h"
#include "videoroll/agent_gate_fixture.h"
#include "videoroll/agent_terms_fixture.h"
#include "videoroll/agent_verification.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/specialist_action_fixture.h"
#include "videoroll/subtitle_knowledge_term.h"
#include "videoroll/translation_glossary.h"
#include <unicode/ucasemap.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

bool at_digest(const void *s, size_t n, char out[65]) {
    unsigned char hash[32];
    static const char hex[] = "0123456789abcdef";
    if (!vr_crypto_sha256(s, n, hash))
        return false;
    for (size_t i = 0; i < 32; i++) {
        out[i * 2] = hex[hash[i] >> 4];
        out[i * 2 + 1] = hex[hash[i] & 15];
    }
    out[64] = 0;
    return true;
}
bool vr_agent_provider_identity(const char *kind, const char *endpoint, const char *credential,
                                char out[65]) {
    if (!kind || !endpoint || !out)
        return false;
    const char *parts[] = {kind, endpoint, credential ? credential : ""};
    size_t n = 24;
    for (size_t i = 0; i < 3; i++) {
        if (strlen(parts[i]) > SIZE_MAX - n)
            return false;
        n += strlen(parts[i]);
    }
    unsigned char *b = malloc(n);
    if (!b)
        return false;
    size_t p = 0;
    for (size_t i = 0; i < 3; i++) {
        uint64_t len = strlen(parts[i]);
        for (int j = 7; j >= 0; j--)
            b[p++] = (unsigned char)(len >> (j * 8));
        memcpy(b + p, parts[i], len);
        p += len;
    }
    bool ok = at_digest(b, n, out);
    vr_crypto_clear(b, n);
    free(b);
    return ok;
}
yyjson_doc *at_serde(const char *s, size_t n) {
    char *canon = NULL;
    size_t len = 0;
    vr_error e = {0};
    if (!s || !vr_json_canonicalize_serde(s, n, 4 * 1024 * 1024, &canon, &len, &e))
        return NULL;
    yyjson_doc *d = yyjson_read(canon, len, 0);
    free(canon);
    return d;
}
yyjson_doc *vr_agent_response_json(yyjson_val *raw) {
    yyjson_val *v = yyjson_ptr_get(raw, "/choices/0/message/content");
    const char *s = at_string(v);
    size_t start, n;
    if (!s || !vr_management_trim_unicode_space(s, strlen(s), &start, &n))
        return NULL;
    s += start;
    size_t skip = n >= 7 && !memcmp(s, "```json", 7) ? 7 : n >= 3 && !memcmp(s, "```", 3) ? 3 : 0;
    s += skip;
    n -= skip;
    if (n >= 3 && !memcmp(s + n - 3, "```", 3))
        n -= 3;
    if (!vr_management_trim_unicode_space(s, n, &start, &n))
        return NULL;
    yyjson_doc *d = at_serde(s + start, n);
    if (!yyjson_is_obj(yyjson_doc_get_root(d))) {
        yyjson_doc_free(d);
        return NULL;
    }
    return d;
}
bool vr_agent_mentions(const char *s, const char *term) {
    vr_error e = {0};
    bool ok = false;
    return s && term && *term && vr_translation_mentions(s, strlen(s), term, strlen(term), &ok, &e) &&
           ok;
}
char *at_lower(const char *s) {
    UErrorCode err = U_ZERO_ERROR;
    UCaseMap *m = ucasemap_open("", 0, &err);
    if (!m)
        return NULL;
    int32_t n = ucasemap_utf8ToLower(m, NULL, 0, s, -1, &err);
    char *p = NULL;
    if (n >= 0 && n < INT32_MAX && (err == U_BUFFER_OVERFLOW_ERROR || U_SUCCESS(err))) {
        err = U_ZERO_ERROR;
        p = malloc((size_t)n + 1);
        if (p) {
            ucasemap_utf8ToLower(m, p, n + 1, s, -1, &err);
            if (U_FAILURE(err)) {
                free(p);
                p = NULL;
            }
        }
    }
    ucasemap_close(m);
    return p;
}
char *vr_agent_query_key(const char *action, const char *raw) {
    size_t start, n;
    if (!action || !raw || !vr_management_trim_unicode_space(raw, strlen(raw), &start, &n) || !n ||
        n > 1000)
        return NULL;
    const char *s = raw + start;
    char collapsed[1001];
    size_t used = 0, count = 0;
    bool gap = false;
    for (int32_t i = 0; i < (int32_t)n;) {
        int32_t a = i;
        UChar32 cp;
        U8_NEXT((const uint8_t *)s, i, (int32_t)n, cp);
        if (cp < 0 || u_charType(cp) == U_CONTROL_CHAR || ++count > 250)
            return NULL;
        if (u_isUWhiteSpace(cp)) {
            gap = true;
            continue;
        }
        if (gap)
            collapsed[used++] = ' ';
        gap = false;
        memcpy(collapsed + used, s + a, (size_t)(i - a));
        used += (size_t)(i - a);
    }
    collapsed[used] = 0;
    char *lower = at_lower(collapsed);
    if (!lower)
        return NULL;
    size_t len = strlen(action) + strlen(lower) + 2;
    char *key = malloc(len);
    if (key)
        snprintf(key, len, "%s:%s", action, lower);
    free(lower);
    return key;
}
yyjson_doc *vr_agent_gate_candidates(yyjson_val *raw, const char *source, yyjson_val *known) {
    vr_agent_gate_known rows[256];
    size_t i, n;
    yyjson_val *v;
    if (!source || yyjson_arr_size(known) > 256)
        return NULL;
    yyjson_arr_foreach(known, i, n, v) {
        const char *k = at_text(v, "kind"), *t = at_text(v, "title");
        rows[i] = (vr_agent_gate_known){
            {k, strlen(k)}, {t, strlen(t)}, yyjson_get_num(yyjson_obj_get(v, "score"))};
    }
    yyjson_mut_doc *d = NULL;
    vr_error e = {0};
    if (vr_agent_gate_fixture((vr_agent_gate_text){source, strlen(source)}, raw, rows,
                              yyjson_arr_size(known), &d, &e) != VR_AGENT_GATE_OK)
        return NULL;
    return at_finish(d, yyjson_mut_doc_get_root(d));
}
yyjson_doc *vr_agent_terms_from_result(yyjson_val *raw, const char *source) {
    yyjson_mut_doc *d = NULL;
    vr_error e = {0};
    if (!source || !vr_agent_terms_fixture(source, strlen(source), raw, NULL, &d, &e))
        return NULL;
    return at_finish(d, yyjson_mut_obj_get(yyjson_mut_doc_get_root(d), "accepted"));
}
yyjson_doc *vr_agent_specialist_decision(yyjson_val *raw, const char *term, bool can_search) {
    yyjson_mut_doc *d = NULL;
    vr_error e = {0};
    if (!term || !vr_specialist_action_fixture(raw, (vr_specialist_text){term, strlen(term)},
                                               can_search, &d, &e))
        return NULL;
    yyjson_mut_val *v = yyjson_mut_doc_get_root(d);
    return at_finish(d, yyjson_mut_obj_get(v, "error") ? NULL : v);
}
yyjson_doc *vr_agent_suppress_conflicts(yyjson_val *terms, yyjson_val *glossary, yyjson_val *reviewed) {
    if (!yyjson_is_arr(terms) || (reviewed && !yyjson_is_arr(reviewed)))
        return NULL;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *a = yyjson_mut_arr(d);
    size_t i, n;
    yyjson_val *v;
    vr_error e = {0};
    yyjson_arr_foreach(terms, i, n, v) {
        const char *s = at_string(yyjson_obj_get(v, "source"));
        bool has = false;
        if (!s || !vr_translation_glossary_contains(glossary, s, strlen(s), &has, &e))
            return at_finish(d, NULL);
        if (has)
            continue;
        char *norm = vr_knowledge_term_normalize(s);
        if (!norm)
            return at_finish(d, NULL);
        size_t j, m;
        yyjson_val *r;
        yyjson_arr_foreach(reviewed, j, m, r) {
            const char *key = at_string(yyjson_obj_get(r, "normalized_term"));
            if (!key) {
                free(norm);
                return at_finish(d, NULL);
            }
            if (!strcmp(norm, key)) {
                has = true;
                break;
            }
        }
        free(norm);
        if (!has && !yyjson_mut_arr_append(a, yyjson_val_mut_copy(d, v)))
            return at_finish(d, NULL);
    }
    return at_finish(d, a);
}
/* Saturating Unicode-scalar writer. Stops at the prompt cap, not a byte boundary. */
typedef struct {
    char *s;
    size_t bytes, chars, cap;
} writer;
size_t at_cut(const char *s, size_t limit) {
    size_t i = 0;
    while (s[i] && limit--) {
        i++;
        while (((unsigned char)s[i] & 192) == 128)
            i++;
    }
    return i;
}
static void add(writer *w, const char *s, size_t limit) {
    size_t n = 0;
    while (s[n] && w->chars < w->cap && limit--) {
        n++;
        while (((unsigned char)s[n] & 192) == 128)
            n++;
        w->chars++;
    }
    memcpy(w->s + w->bytes, s, n);
    w->bytes += n;
    w->s[w->bytes] = 0;
}
char *vr_agent_research_source(yyjson_val *cues) {
    if (!yyjson_is_arr(cues))
        return NULL;
    writer w = {calloc(14401, 1), 0, 0, 3600};
    if (!w.s)
        return NULL;
    size_t n = yyjson_arr_size(cues);
    for (size_t pass = 0; pass < 2; pass++) {
        size_t start = pass && n > 24 ? n - 24 : 0, end = pass || n < 24 ? n : 24;
        for (size_t i = start; i < end && w.chars < w.cap; i++) {
            yyjson_val *v = yyjson_arr_get(cues, i);
            const char *text = at_string(yyjson_is_obj(v) ? yyjson_obj_get(v, "text") : v);
            if (!text) {
                free(w.s);
                return NULL;
            }
            char *s = vr_knowledge_term_trim(text, strlen(text));
            if (!s) {
                free(w.s);
                return NULL;
            }
            if (*s) {
                if (w.bytes)
                    add(&w, "\n", 1);
                add(&w, s, 3600);
            }
            free(s);
        }
    }
    return w.s;
}
yyjson_doc *vr_agent_merge_result(yyjson_val *base, const char *source, yyjson_val *final,
                                  yyjson_val *web, yyjson_val *docs, bool parallel) {
    yyjson_doc *terms = vr_agent_terms_from_result(final, source);
    if (!terms)
        return NULL;
    char block[20001] = {0}, prompt[48001] = {0}, digest[65];
    writer b = {block, 0, 0, 5000}, p = {prompt, 0, 0, 12000};
    const char *summary = at_text(final, "summary");
    if (*summary) {
        add(&b, "\n【Agent 主题摘要（仅参考，不可代替字幕事实）】\n", 100);
        add(&b, summary, 1800);
    }
    size_t i, n;
    yyjson_val *v;
    yyjson_arr_foreach(yyjson_doc_get_root(terms), i, n, v) {
        if (!i)
            add(&b, "\n【Agent 术语映射（已检查出现在原始字幕中）】\n", 100);
        add(&b, at_text(v, "source"), 100);
        add(&b, " → ", 3);
        add(&b, at_text(v, "target"), 160);
        add(&b, "\n", 1);
    }
    yyjson_doc_free(terms);
    yyjson_arr_foreach(web, i, n, v) {
        if (i >= 4 || b.chars > 3900)
            break;
        size_t left = 4000 - b.chars;
        char num[] = {(char)('1' + i), 0};
        add(&b, "\n【公开检索资料 ", 100);
        add(&b, num, 1);
        add(&b, "】", 1);
        add(&b, at_text(v, "title"), 5000);
        add(&b, " (", 2);
        add(&b, at_text(v, "url"), 5000);
        add(&b, ")：", 2);
        add(&b, at_text(v, "snippet"), left < 700 ? left : 700);
        add(&b, "\n", 1);
    }
    add(&p, at_text(base, "prompt"), 12000);
    add(&p, block, 5000);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(d), *ids = yyjson_mut_arr(d);
    unsigned char seen[256][16];
    size_t count = 0;
    for (int pass = 0; pass < 2; pass++) {
        yyjson_val *rows = pass ? docs : yyjson_obj_get(base, "evidence_ids");
        yyjson_arr_foreach(rows, i, n, v) {
            if (pass && count >= 50)
                break;
            const char *id = at_string(pass ? yyjson_obj_get(v, "id") : v);
            if (!id || strlen(id) != 36 || count >= 256 || !vr_agent_uuid_parse(id, 36, seen[count]))
                return at_finish(d, NULL);
            size_t j = 0;
            while (j < count && memcmp(seen[count], seen[j], 16))
                j++;
            if (pass && j < count)
                continue;
            size_t left = 12000 - p.chars;
            if (pass && parallel && left < 100)
                break;
            if (!yyjson_mut_arr_add_strcpy(d, ids, id))
                return at_finish(d, NULL);
            count++;
            if (!pass || (!parallel && left <= 100))
                continue;
            add(&p, parallel ? "\n[子Agent检索 " : "\n[动态检索 ", 100);
            add(&p, id, 36);
            add(&p, "] ", 2);
            add(&p, at_text(v, "content"), left - 80 < 650 ? left - 80 : 650);
        }
    }
    if (!at_digest(prompt, p.bytes, digest) || !yyjson_mut_obj_add_strcpy(d, root, "prompt", prompt) ||
        !yyjson_mut_obj_add_strcpy(d, root, "digest", digest) ||
        !yyjson_mut_obj_add_val(d, root, "evidence_ids", ids))
        return at_finish(d, NULL);
    return at_finish(d, root);
}
