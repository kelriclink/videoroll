#include "videoroll/asr_virtual_receipts.h"
#include "videoroll/subtitle_asr_success.h"
#include "yyjson.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Fixed fictional response markers only. */
static const char *json_marker(vr_avr_body body) {
    switch (body) {
    case VR_AVR_SCALAR: return "null";
    case VR_AVR_SEGMENTS: return "{\"segments\":[{\"start\":0.5,\"end\":2.0,\"text\":\" fixture  one \"}]}";
    case VR_AVR_EMPTY: return "{}";
    case VR_AVR_WORDS: return "{\"words\":[{\"word\":\"fixture\",\"start\":0,\"end\":1},{\"word\":\"two\",\"start\":1,\"end\":2}]}";
    case VR_AVR_TEXT: return "{\"text\":\" fixture  text \"}";
    case VR_AVR_CF_ZERO_RESULT: return "{\"success\":0,\"result\":{\"text\":\"fixture nested\"}}";
    case VR_AVR_CF_STRING_RESULT: return "{\"success\":\"false\",\"result\":{\"text\":\"fixture nested\"}}";
    case VR_AVR_CF_RESULT_LIST: return "{\"result\":[1],\"text\":\"fixture outer\"}";
    default: return NULL;
    }
}

static const char *cf_false_error(vr_avr_body body) {
    switch (body) {
    case VR_AVR_CF_FALSE_ABSENT:
    case VR_AVR_CF_FALSE_NULL: return "null";
    case VR_AVR_CF_FALSE_ARRAY: return "[{\"message\":\"fixture\"}]";
    case VR_AVR_CF_FALSE_OBJECT: return "{\"a\":1,\"z\":\"fixture\"}";
    case VR_AVR_CF_FALSE_STRING: return "\"fixture\"";
    default: return NULL;
    }
}

static bool failure(vr_asr_test_kind mode, uint64_t elapsed, const char *message, char **out) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    if (!d) return false;
    yyjson_mut_val *obj = yyjson_mut_obj(d);
    bool ok = obj != NULL;
    if (ok) {
        yyjson_mut_doc_set_root(d, obj);
        ok = yyjson_mut_obj_add_bool(d,obj,"ok",false) &&
             yyjson_mut_obj_add_null(d,obj,"status_code") &&
             yyjson_mut_obj_add_uint(d,obj,"elapsed_ms",elapsed) &&
             yyjson_mut_obj_add_str(d,obj,"text","") &&
             yyjson_mut_obj_add_uint(d,obj,"segments",0) &&
             yyjson_mut_obj_add_str(d,obj,"error",message);
    }
    if (ok && mode == VR_ASR_TEST_EXTERNAL) {
        ok = yyjson_mut_obj_add_real(d,obj,"longest_segment_seconds",0.0) &&
             yyjson_mut_obj_add_uint(d,obj,"longest_segment_chars",0);
    }
    *out = ok ? yyjson_mut_write(d,0,NULL) : NULL;
    yyjson_mut_doc_free(d);
    return *out != NULL;
}

static bool status_valid(uint64_t status) {return status >= 100U && status <= 999U;}
static bool cloudflare(vr_asr_test_kind mode) {return mode == VR_ASR_TEST_CLOUDFLARE;}

/* Qualified error-text marker projects the first 500 Unicode scalars.
 * 499 multibyte scalars, then a four-byte scalar, then a discarded scalar.
 * A failed fictional text read has the same empty content as the original. */
static bool capped_text(vr_avr_body body, char text[1510]) {
    size_t n = 0;
    switch (body) {
    case VR_AVR_TEXT_READ_ERROR:
    case VR_AVR_TEXT_EMPTY: break;
    case VR_AVR_TEXT_499:
    case VR_AVR_TEXT_500:
    case VR_AVR_TEXT_501:
        for (size_t i=0; i<499U; ++i) {
            memcpy(text+n,"界",3U);
            n+=3U;
        }
        if (body != VR_AVR_TEXT_499) {
            memcpy(text+n,"😀",4U);
            n+=4U;
        }
        break;
    default: return false;
    }
    text[n]='\0';
    return true;
}

static bool project(vr_asr_test_kind mode, uint64_t elapsed, const vr_avr_event *event, char **out) {
    char message[2048];
    if (event->kind == VR_AVR_RENDERED_ERROR)
        return failure(mode,elapsed,"fixture-rendered-error",out);
    if (event->kind != VR_AVR_HTTP || !status_valid(event->status)) return false;
    if (event->status < 200U || event->status > 299U) {
        int n;
        if (cloudflare(mode)) {
            n=snprintf(message,sizeof(message),
                "stage is not available: Cloudflare Workers AI request failed (status=%" PRIu64 ")",event->status);
        } else {
            char text[1510];
            if (!capped_text(event->body,text)) return false;
            n=snprintf(message,sizeof(message),
                "stage is not available: Whisper API failed (status=%" PRIu64 "): %s",event->status,text);
        }
        return n>=0 && (size_t)n<sizeof(message) && failure(mode,elapsed,message,out);
    }
    if (event->body == VR_AVR_MALFORMED) {
        return failure(mode,elapsed,cloudflare(mode) ?
            "invalid input: Cloudflare Workers AI returned invalid JSON" :
            "invalid input: Whisper API returned invalid JSON",out);
    }
    if (event->body == VR_AVR_SCALAR && !cloudflare(mode))
        return failure(mode,elapsed,"invalid input: Whisper API response must be an object",out);
    const char *cf_error = cf_false_error(event->body);
    if (cf_error) {
        if (!cloudflare(mode)) return false;
        int n=snprintf(message,sizeof(message),"invalid input: Cloudflare Workers AI request failed: %s",cf_error);
        return n>=0 && (size_t)n<sizeof(message) && failure(mode,elapsed,message,out);
    }
    const char *json = json_marker(event->body);
    if (!json || (!cloudflare(mode) && event->body >= VR_AVR_CF_ZERO_RESULT)) return false;
    int status=vr_subtitle_asr_success(mode,json,strlen(json),elapsed,out);
    if (status!=200) {free(*out);*out=NULL;return false;}
    return true;
}

bool vr_asr_virtual_receipts(vr_asr_test_kind mode, uint64_t elapsed_hi,
                              uint64_t elapsed_lo, const vr_avr_event *events,
                              size_t count, vr_avr_result *out) {
    if (!out) return false;
    *out=(vr_avr_result){0};
    if (mode<VR_ASR_TEST_EXTERNAL || mode>VR_ASR_TEST_CLOUDFLARE ||
        count<1U || count>2U || !events) return false;
    const vr_avr_event *selected=&events[0];
    size_t consumed=1U;
    if (mode==VR_ASR_TEST_EXTERNAL && selected->kind==VR_AVR_HTTP &&
        (selected->status==400U || selected->status==422U)) {
        if (count<2U) return false;
        selected=&events[1];
        consumed=2U;
    }
    /* Rust elapsed as u64 truncates (not saturates); high limb inert. */
    (void)elapsed_hi;
    if (!project(mode,elapsed_lo,selected,&out->body)) return false;
    out->consumed=consumed;
    return true;
}
