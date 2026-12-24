#include "videoroll/subtitle_asr_success.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define ASR_INPUT_MAX (2U * 1024U * 1024U)
#define ASR_OUTPUT_MAX (4U * 1024U * 1024U)
#define ASR_VALUE_NODES 65536U
#define ASR_EXACT_INTEGER UINT64_C(9007199254740991)

typedef struct {
    char *text;
    size_t length, capacity, count, longest_chars;
    double longest_seconds;
} aggregate;

/* serde Value decodes all members, including duplicate values before
 * retaining the last key. Keep number spellings for bounded exact
 * serde_json::de parser semantics, rather than round arbitrary doubles
 * differently. Integers <=2^53-1 are exact; short base-10 decimals have
 * exact integer significand/denominator before one f64 division. Exponent
 * spellings, longer numbers and excess depth/node budgets are held. */
static bool raw_number(const yyjson_val *value, double *out) {
    const char *s = yyjson_get_raw(value);
    size_t n = yyjson_get_len(value), i = 0U, digits = 0U, fraction = 0U;
    bool negative = false, decimal = false;
    uint64_t magnitude = 0U, denominator = 1U;
    if (s == NULL || n == 0U) return false;
    if (s[i] == '-') { negative = true; ++i; }
    for (; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.' && !decimal && digits != 0U) { decimal = true; continue; }
        if (c < '0' || c > '9') return false;
        unsigned int digit = (unsigned int)(c - '0');
        if (magnitude > (ASR_EXACT_INTEGER - digit)/10U || ++digits > 16U) return false;
        magnitude = magnitude*10U + digit;
        if (decimal) {
            if (++fraction > 15U) return false;
            denominator *= 10U;
        }
    }
    if (digits == 0U || (decimal && (digits > 15U || fraction == 0U))) return false;
    double x = (double)magnitude/(double)denominator;
    if (out != NULL) *out = negative ? -x : x;
    return true;
}
static bool qualify(yyjson_val *value, unsigned int depth, size_t *nodes) {
    if (++*nodes > ASR_VALUE_NODES) return false;
    if (yyjson_is_raw(value)) return raw_number(value, NULL);
    if (!yyjson_is_obj(value) && !yyjson_is_arr(value)) return true;
    if (depth >= 127U) return false;
    yyjson_val *key, *item;
    size_t i, n;
    if (yyjson_is_obj(value)) {
        yyjson_obj_foreach(value,i,n,key,item) {
            if (!qualify(item, depth+1U, nodes)) return false;
        }
    } else {
        yyjson_arr_foreach(value,i,n,item) {
            if (!qualify(item, depth+1U, nodes)) return false;
        }
    }
    return true;
}
static yyjson_val *last(yyjson_val *root, const char *name) {
    yyjson_val *key, *v, *result = NULL;
    size_t i, n, len = strlen(name);
    if (yyjson_is_obj(root)) {
        yyjson_obj_foreach(root,i,n,key,v) {
            if (yyjson_get_len(key) == len && memcmp(yyjson_get_str(key),name,len) == 0)
                result = v;
        }
    }
    return result;
}
static double time_value(yyjson_val *row, const char *name, double fallback) {
    double v;
    return raw_number(last(row,name), &v) ? v : fallback;
}
static bool append(aggregate *a, const char *s, size_t n) {
    if (a->length > a->capacity || n > a->capacity-a->length) return false;
    memcpy(a->text+a->length,s,n);
    a->length += n;
    return true;
}
/* Rust str::split_whitespace (Unicode White_Space) followed by join(" ").
 * Preserve explicit UTF-8 lengths, including embedded NUL and non-space
 * format characters. Insert a between-segment space only after finding
 * a nonempty normalized string; the returned scalar count excludes it. */
static bool append_normalized(aggregate *a, yyjson_val *value, size_t *chars) {
    *chars = 0U;
    const char *s = yyjson_get_str(value);
    size_t n = yyjson_get_len(value);
    if (s == NULL || n == 0U) return true;
    bool have = false, pending = false;
    for (int32_t i = 0; i < (int32_t)n;) {
        int32_t start = i;
        UChar32 cp;
        U8_NEXT((const uint8_t *)s,i,(int32_t)n,cp);
        if (cp < 0) return false;
        if (u_isUWhiteSpace(cp)) { if (have) pending = true; continue; }
        if (!have) {
            if (a->length != 0U && !append(a," ",1U)) return false;
            have = true;
        } else if (pending) {
            if (!append(a," ",1U)) return false;
            ++*chars;
        }
        pending = false;
        if (!append(a,s+(size_t)start,(size_t)(i-start))) return false;
        ++*chars;
    }
    return true;
}
static void segment(aggregate *a, double start, double end, size_t chars) {
    ++a->count;
    if (chars > a->longest_chars) a->longest_chars = chars;
    double duration = end-start;
    if (duration > a->longest_seconds) a->longest_seconds = duration;
}
/* Original parse_segments:
 * 1. Any nonempty segment text wins, in supplied order.
 * 2. Else one joined words segment from first kept start to LAST kept end
 *    (not temporal min/max; an inverted interval contributes max(0,duration)).
 * 3. Else plain text at fixed 0..1, otherwise empty success. */
static bool parse_segments(yyjson_val *data, aggregate *a) {
    yyjson_val *items = last(data,"segments"), *row;
    size_t i,n;
    if (yyjson_is_arr(items)) {
        yyjson_arr_foreach(items,i,n,row) {
            size_t chars;
            if (!append_normalized(a,last(row,"text"),&chars)) return false;
            if (chars == 0U) continue;
            double start = fmax(time_value(row,"start",0.0),0.0);
            double end = fmax(time_value(row,"end",start),start);
            segment(a,start,end,chars);
        }
    }
    if (a->count != 0U) return true;
    items = last(data,"words");
    size_t words = 0U, total_chars = 0U;
    double first_start = 0.0, last_end = 0.0;
    if (yyjson_is_arr(items)) {
        yyjson_arr_foreach(items,i,n,row) {
            size_t chars;
            if (!append_normalized(a,last(row,"word"),&chars)) return false;
            if (chars == 0U) continue;
            double start = fmax(time_value(row,"start",0.0),0.0);
            double end = fmax(time_value(row,"end",start),start);
            if (words == 0U) first_start = start;
            else ++total_chars;
            ++words;
            total_chars += chars;
            last_end = end;
        }
    }
    if (words != 0U) {
        segment(a,first_start,last_end,total_chars);
        return true;
    }
    size_t chars;
    if (!append_normalized(a,last(data,"text"),&chars)) return false;
    if (chars != 0U) segment(a,0.0,1.0,chars);
    return true;
}
int vr_subtitle_asr_success(vr_asr_test_kind kind, const char *body,
                             size_t length, uint64_t elapsed_ms, char **response) {
    if (response != NULL) *response = NULL;
    if (response == NULL || body == NULL ||
        (kind != VR_ASR_TEST_EXTERNAL && kind != VR_ASR_TEST_GROQ &&
         kind != VR_ASR_TEST_CLOUDFLARE)) return 400;
    if (length == 0U || length > ASR_INPUT_MAX) return 503;
    yyjson_doc *input = yyjson_read(body,length,YYJSON_READ_NUMBER_AS_RAW);
    if (input == NULL) return 503;
    yyjson_val *data = yyjson_doc_get_root(input);
    size_t nodes = 0U;
    int status = 503;
    aggregate a = {0};
    yyjson_mut_doc *output = NULL;
    if (!qualify(data,0U,&nodes)) goto done;
    /* post_audio requires an object. Cloudflare accepts any Value unless
     * the last success is exactly false; unwrap result only if object. */
    if (kind == VR_ASR_TEST_CLOUDFLARE) {
        yyjson_val *success = last(data,"success");
        if (yyjson_is_bool(success) && !yyjson_get_bool(success)) goto done;
        yyjson_val *result = last(data,"result");
        if (yyjson_is_obj(result)) data = result;
    } else if (!yyjson_is_obj(data)) goto done;
    a.capacity = length;
    a.text = malloc(length+1U);
    if (a.text == NULL) { status=500; goto done; }
    if (!parse_segments(data,&a)) goto done;
    a.text[a.length] = '\0';
    output = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj = output != NULL ? yyjson_mut_obj(output) : NULL;
    status = 500;
    if (obj == NULL) goto done;
    yyjson_mut_doc_set_root(output,obj);
    if (!yyjson_mut_obj_add_bool(output,obj,"ok",true) ||
        !yyjson_mut_obj_add_null(output,obj,"status_code") ||
        !yyjson_mut_obj_add_uint(output,obj,"elapsed_ms",elapsed_ms) ||
        !yyjson_mut_obj_add_strncpy(output,obj,"text",a.text,a.length) ||
        !yyjson_mut_obj_add_uint(output,obj,"segments",(uint64_t)a.count) ||
        !yyjson_mut_obj_add_null(output,obj,"error")) goto done;
    if (kind == VR_ASR_TEST_EXTERNAL &&
        (!yyjson_mut_obj_add_real(output,obj,"longest_segment_seconds",a.longest_seconds) ||
         !yyjson_mut_obj_add_uint(output,obj,"longest_segment_chars",(uint64_t)a.longest_chars)))
        goto done;
    size_t bytes = 0U;
    *response = yyjson_mut_write(output,0U,&bytes);
    if (*response == NULL) goto done;
    if (bytes > ASR_OUTPUT_MAX) {
        free(*response); *response = NULL; status = 503; goto done;
    }
    status = 200;
done:
    free(a.text);
    yyjson_mut_doc_free(output);
    yyjson_doc_free(input);
    return status;
}
