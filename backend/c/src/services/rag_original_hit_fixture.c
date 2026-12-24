#include "videoroll/rag_original_hit_fixture.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/ucasemap.h>
#include <unicode/utf8.h>

#define SPAN(s) ((vr_rag_original_span){(s), sizeof(s) - 1U})

static bool valid_span(vr_rag_original_span s) {
    if (!s.data || s.length > VR_RAG_ORIGINAL_ROW_LIMIT) return false;
    int32_t end = (int32_t)s.length;
    for (int32_t i = 0; i < end;) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)s.data, i, end, cp);
        if (cp < 0) return false;
    }
    return true;
}

/* Rust char::is_whitespace uses Unicode White_Space, not isspace(),
 * ICU's Java whitespace or the C locale. */
static bool rust_space(UChar32 cp) {
    return (cp >= 0x0009 && cp <= 0x000d) || cp == 0x0020 ||
           cp == 0x0085 || cp == 0x00a0 || cp == 0x1680 ||
           (cp >= 0x2000 && cp <= 0x200a) ||
           cp == 0x2028 || cp == 0x2029 || cp == 0x202f ||
           cp == 0x205f || cp == 0x3000;
}

static bool qualified(UChar32 cp) {
    return (cp >= 0 && cp <= 0x00ff) || cp == 0x0130 || cp == 0x0131 ||
           (cp >= 0x0300 && cp <= 0x03ff) ||
           (cp >= 0x3400 && cp <= 0x9fff) ||
           (cp >= 0xff21 && cp <= 0xff5a) ||
           cp == 0x200b || cp == 0x2010 || cp == 0x2013 ||
           cp == 0x2014 || cp == 0x2019 || cp == 0x1f600 ||
           rust_space(cp);
}

bool vr_rag_original_normalize(vr_rag_original_span s, char **out, size_t *out_len) {
    if (!out || !out_len) return false;
    *out = NULL;
    *out_len = 0U;
    if (!valid_span(s)) return false;

    /* Rust trims before whole-string default lowercase. Keep the entire
     * trimmed string together for contextual mappings (notably final sigma). */
    int32_t end = (int32_t)s.length, first = end, last = end;
    bool found = false;
    for (int32_t i = 0; i < end;) {
        int32_t start = i;
        UChar32 cp;
        U8_NEXT((const uint8_t *)s.data, i, end, cp);
        if (!qualified(cp)) return false;
        if (!rust_space(cp)) {
            if (!found) first = start;
            found = true;
            last = i;
        }
    }

    UErrorCode err = U_ZERO_ERROR;
    UCaseMap *map = ucasemap_open("", 0, &err);
    char *lower = NULL, *result = NULL;
    bool ok = false;
    if (!map || U_FAILURE(err)) goto done;
    int32_t need = ucasemap_utf8ToLower(map, NULL, 0, s.data + first, last - first, &err);
    if (need < 0 || (size_t)need > 3U * VR_RAG_ORIGINAL_ROW_LIMIT ||
        (err != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(err))) goto done;
    lower = malloc((size_t)need + 1U);
    if (!lower) goto done;
    err = U_ZERO_ERROR;
    int32_t got = ucasemap_utf8ToLower(map, lower, need + 1,
                                     s.data + first, last - first, &err);
    if (U_FAILURE(err) || got != need) goto done;
    result = malloc((size_t)got + 1U);
    if (!result) goto done;

    size_t used = 0U;
    bool separator = false;
    for (int32_t i = 0; i < got;) {
        int32_t start = i;
        UChar32 cp;
        U8_NEXT((const uint8_t *)lower, i, got, cp);
        if (cp < 0) goto done;
        if (rust_space(cp) || cp == '-' || cp == '_') {
            separator = used > 0U;
            continue;
        }
        if (separator) result[used++] = ' ';
        separator = false;
        size_t width = (size_t)(i - start);
        memcpy(result + used, lower + start, width);
        used += width;
    }
    result[used] = '\0';
    *out = result;
    *out_len = used;
    result = NULL;
    ok = true;
done:
    free(result);
    free(lower);
    if (map) ucasemap_close(map);
    return ok;
}

void vr_rag_original_hit_clear(vr_rag_original_hit *hit) {
    if (!hit) return;
    free(hit->owned_content);
    free(hit->owned_key);
    memset(hit, 0, sizeof(*hit));
}

bool vr_rag_original_project(const vr_rag_original_row *row, bool reviewed,
                             vr_rag_original_hit *out) {
    if (!row || !out || out->owned_content || out->owned_key ||
        !isfinite(row->score)) return false;

    const vr_rag_original_span inputs[] = {
        row->item_type, row->term, row->translation, row->title, row->content,
        row->description, row->domain
    };
    size_t bytes = 0U;
    for (size_t i = 0; i < sizeof(inputs) / sizeof(*inputs); ++i) {
        if (!valid_span(inputs[i]) || inputs[i].length > VR_RAG_ORIGINAL_ROW_LIMIT - bytes)
            return false;
        bytes += inputs[i].length;
    }

    bool is_term = row->item_type.length == 4U &&
                   memcmp(row->item_type.data, "term", 4U) == 0;
    const vr_rag_original_span pieces[] = {
        is_term ? SPAN("术语：") : SPAN("标题："), is_term ? row->term : row->title,
        is_term ? SPAN("\n译法：") : SPAN("\n领域："), is_term ? row->translation : row->domain,
        is_term ? SPAN("\n领域：") : SPAN("\n正文："), is_term ? row->domain : row->content,
        SPAN("\n说明："), row->description
    };

    /* Each raw field appears at most once. Four constant labels and three
     * literal newlines cannot overflow the bounded aggregate input. */
    size_t content_len = 0U;
    for (size_t i = 0; i < sizeof(pieces) / sizeof(*pieces); ++i)
        content_len += pieces[i].length;

    vr_rag_original_hit hit = {0};
    hit.owned_content = malloc(content_len + 1U);
    if (!hit.owned_content) return false;
    size_t used = 0U;
    for (size_t i = 0; i < sizeof(pieces) / sizeof(*pieces); ++i) {
        memcpy(hit.owned_content + used, pieces[i].data, pieces[i].length);
        used += pieces[i].length;
    }
    hit.owned_content[used] = '\0';
    hit.content = (vr_rag_original_span){hit.owned_content, used};

    if (reviewed) {
        size_t key_len = 0U;
        if (!vr_rag_original_normalize(row->term, &hit.owned_key, &key_len)) {
            vr_rag_original_hit_clear(&hit);
            return false;
        }
        hit.key = (vr_rag_original_span){hit.owned_key, key_len};
    }

    memcpy(hit.id, row->id, sizeof(hit.id));
    hit.kind = is_term ? SPAN("term") : SPAN("passage");
    hit.title = is_term ? row->term : row->title;
    hit.source_ref = SPAN("translation_knowledge_items");
    hit.score = row->score;
    hit.scope = SPAN("global");
    *out = hit;
    return true;
}
