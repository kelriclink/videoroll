#include "videoroll/asr_option_diagnostic.h"

#include <stdio.h>

typedef enum {ABSENT, NULL_VALUE, BOOL_VALUE, INTEGER, REAL, STRING_VALUE, OTHER} scalar_type;
typedef struct {
    scalar_type type;
    const char *wire;
    double number;
} scalar;

/* Exact fixed Rust Value::Number::to_string specimens only; never
 * approximate arbitrary decimal formatting or accept arbitrary strings. */
static const scalar markers[VR_AOD_MARKER_COUNT]={
    {ABSENT,NULL,0},{NULL_VALUE,NULL,0},{BOOL_VALUE,"false",0},{BOOL_VALUE,"true",0},
    {INTEGER,"0",0},{REAL,"0.0",0},{REAL,"-0.0",-0.0},{INTEGER,"1",1},{REAL,"1.0",1},
    {INTEGER,"32",32},{INTEGER,"50",50},{INTEGER,"400",400},{INTEGER,"2000",2000},
    {INTEGER,"5000",5000},{REAL,"0.1",0.1},{REAL,"0.5",0.5},{REAL,"0.95",0.95},
    {REAL,"1.5",1.5},{INTEGER,"10",10},{INTEGER,"500",500},{INTEGER,"30",30},
    {INTEGER,"33",33},{REAL,"0.05",0.05},{REAL,"1.01",1.01},{INTEGER,"49",49},
    {INTEGER,"5001",5001},{INTEGER,"2001",2001},{INTEGER,"31",31},{INTEGER,"9",9},
    {INTEGER,"501",501},{STRING_VALUE,"",0},{STRING_VALUE," fixture marker ",0},
    {OTHER,NULL,0},{OTHER,NULL,0},{INTEGER,"-1",-1},{REAL,"-1.0",-1}
};

typedef struct {const char *key;double low,high;bool boolean;} spec;
static const spec specs[8]={
    {"batch_size",1,32,false},{"vad_enabled",0,0,true},{"vad_threshold",0.1,0.95,false},
    {"min_silence_ms",50,5000,false},{"speech_pad_ms",0,2000,false},
    {"condition_on_previous_text",0,0,true},{"max_segment_seconds",1,30,false},
    {"max_segment_chars",10,500,false}
};

static bool marker_valid(vr_aod_marker marker) {
    return marker>=VR_AOD_ABSENT && marker<VR_AOD_MARKER_COUNT;
}
static bool nullish(scalar value) {return value.type==ABSENT || value.type==NULL_VALUE;}
static bool numeric(scalar value) {return value.type==INTEGER || value.type==REAL;}

static const char *option(vr_aod_marker supplied,vr_aod_marker stored,const char *fallback) {
    scalar value=markers[supplied];
    if (nullish(value)) value=markers[stored];
    /* Nonnull object/array does not consult stored even though it defaults. */
    return value.wire?value.wire:fallback;
}

static const char *validation_error(size_t index, scalar v) {
    if (nullish(v)) return NULL;
    const spec *s=&specs[index];
    if (s->boolean) return v.type==BOOL_VALUE?NULL:"must be boolean";
    if (!numeric(v)) return "must be numeric";
    return v.number<s->low || v.number>s->high?"out of range":NULL;
}

static bool stored_qualified(size_t index,scalar v) {
    if (nullish(v) || validation_error(index,v)) return false;
    if (specs[index].boolean) return v.type==BOOL_VALUE;
    /* Already-projected view has integer batch/min/pad and f64 threshold. */
    return index==2U?v.type==REAL:v.type==INTEGER;
}

static void pair(vr_aod_result *out,const char *label,const char *value) {
    out->pairs[out->count++]=(vr_aod_pair){label,value};
}

bool vr_asr_option_diagnostic(const vr_aod_input *input,vr_aod_result *out) {
    if (!out) return false;
    *out=(vr_aod_result){0};
    if (!input || input->mode<VR_AOD_TYPED_EXTERNAL || input->mode>VR_AOD_MINIMAL) return false;
    for (size_t i=0;i<8U;++i) if (!marker_valid(input->supplied[i])) return false;
    for (size_t i=0;i<6U;++i) if (!marker_valid(input->stored[i])) return false;

    if (input->mode==VR_AOD_TYPED_EXTERNAL) {
        static const size_t order[]={0,2,3,4,6,7,1,5};
        for (size_t at=0;at<sizeof(order)/sizeof(order[0]);++at) {
            size_t i=order[at];
            const char *error=validation_error(i,markers[input->supplied[i]]);
            if (error) {
                int n=snprintf(out->error,sizeof(out->error),"invalid input: %s %s",specs[i].key,error);
                if (n<0 || (size_t)n>=sizeof(out->error)) return false;
                out->scope="typed_invalid";
                return true;
            }
        }
        /* Original input checks precede load/view; only projected typed
         * setting specimens qualify as a typed diagnostic afterwards. */
        for (size_t i=0;i<6U;++i)
            if (!stored_qualified(i,markers[input->stored[i]])) return false;
        out->scope="typed_diagnostic";
    } else if (input->mode==VR_AOD_HELPER_ONLY) {
        out->scope="helper_diagnostic";
    } else {
        out->scope=input->mode==VR_AOD_MINIMAL?"minimal_diagnostic":"nonexternal_diagnostic";
    }

    pair(out,"model","fixture-model");
    pair(out,"response_format","verbose_json");
    if (input->mode==VR_AOD_MINIMAL) return true;
    pair(out,"temperature","0");
    if (input->mode==VR_AOD_NONEXTERNAL) return true;

    pair(out,"beam_size","5");
    pair(out,"batch_size",option(input->supplied[0],input->stored[0],"1"));
    pair(out,"word_timestamps","true");
    pair(out,"vad_filter",option(input->supplied[1],input->stored[1],"true"));
    pair(out,"vad_threshold",option(input->supplied[2],input->stored[2],"0.5"));
    pair(out,"min_silence_duration_ms",option(input->supplied[3],input->stored[3],"2000"));
    pair(out,"speech_pad_ms",option(input->supplied[4],input->stored[4],"400"));
    pair(out,"condition_on_previous_text",option(input->supplied[5],input->stored[5],"true"));
    pair(out,"no_speech_threshold","0.6");
    pair(out,"log_prob_threshold","-1.0");
    pair(out,"compression_ratio_threshold","2.4");
    return true;
}
