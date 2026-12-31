#define _GNU_SOURCE
#include "subtitle_asr_paths.h"
#include "subtitle_external_transcript.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include <unicode/uscript.h>

typedef struct vr_remote_asr_normalized vr_remote_asr_normalized;
#define VR_NATIVE_EXTERNAL_NORMALIZE
#include "remote_asr_normalize.inc"

bool vr_subtitle_hash(const void *bytes, size_t length, char hex[65]) {
    static const char digits[]="0123456789abcdef";
    unsigned char hash[32];
    if (!vr_crypto_sha256(bytes,length,hash)) return false;
    for (size_t i=0;i<sizeof(hash);++i) {
        hex[2U*i]=digits[hash[i]>>4U];hex[2U*i+1U]=digits[hash[i]&15U];
    }
    hex[64]=0;
    return true;
}

static bool nullable_string(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                            const char *key, const char *value) {
    return value ? yyjson_mut_obj_add_strcpy(doc,obj,key,value) : yyjson_mut_obj_add_null(doc,obj,key);
}

static bool nullable_real(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                          const char *key, bool present, double value) {
    return present ? yyjson_mut_obj_add_real(doc,obj,key,value) : yyjson_mut_obj_add_null(doc,obj,key);
}

yyjson_mut_val *vr_subtitle_cues_json(yyjson_mut_doc *doc, const vr_asr_overlap_cue *cues,
                                     size_t count, bool legacy) {
    yyjson_mut_val *array=yyjson_mut_arr(doc);
    if (!array) return NULL;
    for (size_t i=0;i<count;++i) {
        const vr_asr_overlap_cue *cue=&cues[i];
        yyjson_mut_val *row=yyjson_mut_obj(doc);
        if (!row || !yyjson_mut_arr_append(array,row)) return NULL;
        if (legacy) {
            if (cue->has_confidence && !yyjson_mut_obj_add_real(doc,row,"confidence",cue->confidence)) return NULL;
            if (!yyjson_mut_obj_add_real(doc,row,"end",(double)cue->end_ms/1000.0) ||
                (cue->secondary_text && *cue->secondary_text &&
                 !yyjson_mut_obj_add_strcpy(doc,row,"secondary_text",cue->secondary_text)) ||
                !yyjson_mut_obj_add_real(doc,row,"start",(double)cue->start_ms/1000.0) ||
                !yyjson_mut_obj_add_strcpy(doc,row,"text",cue->text)) return NULL;
        } else if (!yyjson_mut_obj_add_uint(doc,row,"start_ms",cue->start_ms) ||
                   !yyjson_mut_obj_add_uint(doc,row,"end_ms",cue->end_ms) ||
                   !yyjson_mut_obj_add_strcpy(doc,row,"text",cue->text) ||
                   !nullable_string(doc,row,"secondary_text",cue->secondary_text) ||
                   (cue->has_confidence && !yyjson_mut_obj_add_real(doc,row,"confidence",cue->confidence))) return NULL;
    }
    return array;
}

static bool fingerprint_for(const vr_external_whisper *p,const char *digest,bool legacy,
    double duration, char hex[65], vr_error *error) {
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
    char *raw=NULL,*canonical=NULL;
    size_t length=0,canonical_length=0;
    if(!doc)return false;
    yyjson_mut_val *local=p->local?yyjson_val_mut_copy(doc,p->local):yyjson_mut_null(doc);
    if(p->local&&local){
        yyjson_mut_obj_remove_key(local,"gpu_burst");
        yyjson_mut_obj_remove_key(local,"durable_batch_checkpoint");
        yyjson_mut_obj_remove_key(local,"timing_vad_threshold");
        if(p->backend==VR_ASR_OV&&!legacy){
            yyjson_mut_obj_remove_key(local,"num_workers");yyjson_mut_obj_remove_key(local,"cpu_threads");
            yyjson_mut_obj_remove_key(local,"compute_type");
        }
    }
    bool okay=obj && yyjson_mut_obj_add_uint(doc,obj,"checkpoint_version",10) &&
        yyjson_mut_obj_add_uint(doc,obj,"timing_refine_revision",2) &&
        yyjson_mut_obj_add_uint(doc,obj,"semantic_word_revision",2) &&
        yyjson_mut_obj_add_uint(doc,obj,"local_word_revision",3) &&
        yyjson_mut_obj_add_uint(doc,obj,"cuda_asr_runtime_revision",6) &&
        yyjson_mut_obj_add_strcpy(doc,obj,"video_sha256",digest) &&
        yyjson_mut_obj_add_strcpy(doc,obj,"model",p->model) &&
        nullable_string(doc,obj,"asr_endpoint",p->endpoint) &&
        yyjson_mut_obj_add_val(doc,obj,"local_asr",local) &&
        yyjson_mut_obj_add_val(doc,obj,"asr_request_options",p->options?yyjson_val_mut_copy(doc,p->options):yyjson_mut_null(doc)) &&
        yyjson_mut_obj_add_strcpy(doc,obj,"language",p->language) &&
        yyjson_mut_obj_add_uint(doc,obj,"duration_ms",norm_u64(round(duration*1000.0))) &&
        yyjson_mut_obj_add_real(doc,obj,"window_seconds",p->window>0?p->window:duration) &&
        yyjson_mut_obj_add_real(doc,obj,"overlap_seconds",p->overlap) &&
        yyjson_mut_obj_add_bool(doc,obj,"cloudflare_asr",p->backend==VR_ASR_CF);
    const char *native=vr_asr_native_path();
    bool timing_vad=vr_asr_vad_enabled();
    if(okay&&(timing_vad||p->backend==VR_ASR_OV)){
        const char *ov=getenv("VIDEOROLL_V2_OPENVINO_RUNTIME"),*silero=getenv("VIDEOROLL_V2_SILERO_RUNTIME");
        yyjson_mut_val *rev=yyjson_mut_obj_add_obj(doc,obj,"native_inference_revision");
        okay=rev&&yyjson_mut_obj_add_str(doc,rev,"backend","c-openvino-v1")&&
            yyjson_mut_obj_add_str(doc,rev,"executable",native)&&
            yyjson_mut_obj_add_str(doc,rev,"openvino",ov?ov:"/opt/videoroll/runtime/openvino-2026.4.1")&&
            yyjson_mut_obj_add_str(doc,rev,"silero",silero?silero:"/opt/videoroll/runtime/silero-v6-ort-1.30.0");
        /* OV always has a native revision, even without timing VAD. Bind both
         * current and migration keys so prior ambiguous checkpoints miss. */
        if(okay&&p->backend==VR_ASR_OV)okay=yyjson_mut_obj_add_bool(doc,rev,"timing_vad_enabled",timing_vad);
    }
    if (okay) {
        yyjson_mut_doc_set_root(doc,obj);
        raw=yyjson_mut_write(doc,0,&length);
    }
    okay=raw && vr_json_canonicalize_serde(raw,length,65536U,&canonical,&canonical_length,error) &&
        vr_subtitle_hash(canonical,canonical_length,hex);
    if (!okay && error->code==VR_ERROR_NONE) vr_error_set(error,VR_ERROR_INTERNAL,"could not encode subtitle checkpoint identity");
    free(raw);free(canonical);yyjson_mut_doc_free(doc);
    return okay;
}

bool vr_external_transcript_fingerprint(const vr_external_whisper *p,const char *digest,
    double duration,char hex[65],vr_error *e){
    return fingerprint_for(p,digest,false,duration,hex,e);
}
bool vr_asr_legacy_fingerprint(const vr_external_whisper *p,const char *digest,
    double duration,char hex[65],vr_error *e){
    return fingerprint_for(p,digest,true,duration,hex,e);
}

static void segmentation(const vr_external_whisper *p, double *seconds, size_t *chars) {
    if(p->backend!=VR_ASR_EXTERNAL){*seconds=12.0;*chars=120;return;}
    *seconds=norm_clamp(yyjson_get_num(norm_get(p->options,"max_segment_seconds")),1.0,30.0);
    uint64_t n=yyjson_get_uint(norm_get(p->options,"max_segment_chars"));
    *chars=n<10U?10U:n>500U?500U:(size_t)n;
}

static bool refine(vr_asr_overlap_cue *rows,size_t n,vr_asr_timing_span *spans,size_t count,uint64_t end){
    if(!count||!n)return true;
    vr_asr_timing_span *times=malloc(n*sizeof(*times));
    if(!times)return false;
    for(size_t i=0;i<n;i++)times[i]=(vr_asr_timing_span){rows[i].start_ms,rows[i].end_ms};
    bool ok=vr_asr_timing_refine(times,n,spans,count,end);
    if(ok)for(size_t i=0;i<n;i++){rows[i].start_ms=times[i].start_ms;rows[i].end_ms=times[i].end_ms;}
    free(times);return ok;
}

static bool suspicious(yyjson_val *row){
    yyjson_val *prob=norm_get(row,"no_speech_prob"),*logp=norm_get(row,"avg_logprob");
    if(!yyjson_is_num(prob)||!yyjson_is_num(logp)||yyjson_get_num(prob)<0.6||yyjson_get_num(logp)>-1.2)return false;
    size_t i,n;yyjson_val *word;
    yyjson_arr_foreach(norm_get(row,"words"),i,n,word)if(yyjson_get_num(norm_get(word,"probability"))>=0.75)return false;
    return true;
}

static norm_state normalize_response(yyjson_val *root,vr_asr_backend backend,double duration,double seconds,
    size_t chars,vr_remote_asr_normalized *n,yyjson_doc **filtered){
    if(!yyjson_is_obj(root))return NORM_SCHEMA;
    if(backend==VR_ASR_CF)return norm_cf(root,duration,n);
    if(backend!=VR_ASR_EXTERNAL&&backend!=VR_ASR_CUDA)return norm_groq(root,n);
    if(backend==VR_ASR_CUDA){
        yyjson_val *arr=norm_get(root,"segments"),*row;size_t i,len;bool good=false,bad=false;
        yyjson_arr_foreach(arr,i,len,row){
            if(suspicious(row))bad=true;
            else if(!good){
                yyjson_val *text=norm_get(row,"text");size_t lo,hi,count,nonwhite;bool ascii;
                good=norm_bounds(yyjson_get_str(text),yyjson_get_len(text),&lo,&hi,&count,&nonwhite,&ascii)&&nonwhite;
            }
        }
        if(bad&&good){
            yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
            if(!d)return NORM_HELD;
            yyjson_mut_val *obj=yyjson_val_mut_copy(d,root),*rows=yyjson_mut_obj_get(obj,"segments");
            size_t pos=0;
            yyjson_arr_foreach(arr,i,len,row){if(suspicious(row))yyjson_mut_arr_remove(rows,pos);else pos++;}
            yyjson_mut_doc_set_root(d,obj);*filtered=yyjson_mut_doc_imut_copy(d,NULL);yyjson_mut_doc_free(d);
            if(!*filtered)return NORM_HELD;
            root=yyjson_doc_get_root(*filtered);
        }
    }
    return norm_external(root,duration,seconds,chars,n);
}

bool vr_external_transcript_checkpoint(yyjson_val *response, const vr_external_whisper *provider,
    double duration, const char *fingerprint, vr_asr_timing_request timing, void *context,
    char **bytes, size_t *size, vr_error *error) {
    *bytes=NULL;*size=0;
    bool okay=false;
    vr_remote_asr_normalized *n=calloc(1,sizeof(*n));
    yyjson_doc *filtered=NULL,*timing_doc=NULL;
    yyjson_mut_doc *doc=NULL;
    vr_asr_overlap_cue *cues=NULL;
    double seconds;size_t chars;
    if (!n) goto allocation;
    segmentation(provider,&seconds,&chars);
    n->state=normalize_response(response,provider->backend,duration,seconds,chars,n,&filtered);
    if (n->state!=NORM_READY) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"%s",n->state==NORM_UNTIMED?
            "ASR returned text without segment timestamps":"ASR response schema or bounds invalid");
        goto done;
    }
    n->window_state=norm_window_cues(n,provider->total>0?provider->total:duration,provider->start,0);
    if (n->window_state!=WINDOW_READY) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"%s",n->window_error?n->window_error:"ASR subtitle normalization failed");
        goto done;
    }
    cues=calloc(n->cue_count?n->cue_count:1U,sizeof(*cues));
    doc=yyjson_mut_doc_new(NULL);
    if (!cues || !doc) goto allocation;
    for (size_t i=0;i<n->cue_count;++i) {
        const norm_cue *c=&n->cues[i];
        cues[i]=(vr_asr_overlap_cue){c->start_ms,c->end_ms,c->text,NULL,c->confidence.present,c->confidence.value};
    }
    uint64_t offset=norm_u64(round(provider->start*1000.0)),ms=norm_u64(round(duration*1000.0));
    vr_asr_timing_span spans[VR_ASR_TIMING_MAX_SPANS];size_t ns=0;
    yyjson_val *vad=norm_get(response,"timing_vad");
    if(timing&&provider->backend!=VR_ASR_CUDA&&n->cue_count&&!yyjson_is_true(norm_get(vad,"available"))){
        if(!timing(context,&timing_doc,error))goto done;
        vad=yyjson_doc_get_root(timing_doc);
    }
    if(provider->backend!=VR_ASR_CUDA&&n->cue_count&&vad&&vr_asr_timing_parse_value(vad,offset,ms,spans,&ns)){
        if(!refine(cues,n->cue_count,spans,ns,offset+ms))goto allocation;
    }else ns=0;
    yyjson_mut_val *ranges=yyjson_mut_arr(doc);
    for(size_t i=0;i<ns;i++){
        yyjson_mut_val *pair=yyjson_mut_arr(doc);
        if(!yyjson_mut_arr_append(ranges,pair)||!yyjson_mut_arr_add_uint(doc,pair,spans[i].start_ms)||
           !yyjson_mut_arr_add_uint(doc,pair,spans[i].end_ms))goto allocation;
    }
    yyjson_mut_val *obj=yyjson_mut_obj(doc),*words=n->has_words?yyjson_mut_arr(doc):yyjson_mut_null(doc);
    yyjson_mut_val *rows=vr_subtitle_cues_json(doc,cues,n->cue_count,false);
    if (!obj || !words || !rows || !yyjson_mut_obj_add_uint(doc,obj,"revision",8) ||
        !yyjson_mut_obj_add_strcpy(doc,obj,"fingerprint",fingerprint) ||
        !yyjson_mut_obj_add_uint(doc,obj,"offset_ms",offset) || !yyjson_mut_obj_add_val(doc,obj,"cues",rows) ||
        !yyjson_mut_obj_add_val(doc,obj,"words",words) || !yyjson_mut_obj_add_val(doc,obj,"vad_spans",ranges) ||
        !nullable_string(doc,obj,"language",n->language)) goto allocation;
    const char *registry=yyjson_get_str(yyjson_obj_get(provider->local,"model_registry_revision"));
    if(registry&&!yyjson_mut_obj_add_strcpy(doc,obj,"model_registry_revision",registry))goto allocation;
    for (size_t i=0;i<n->word_count;++i) {
        const vr_semantic_word *w=&n->words[i].word;
        yyjson_mut_val *row=yyjson_mut_obj(doc);
        if (!row || !yyjson_mut_arr_append(words,row) || !yyjson_mut_obj_add_real(doc,row,"start",w->start) ||
            !yyjson_mut_obj_add_real(doc,row,"end",w->end) ||
            !yyjson_mut_obj_add_strncpy(doc,row,"text",w->text,w->bytes) ||
            !nullable_real(doc,row,"probability",w->has_probability,w->probability)) goto allocation;
    }
    yyjson_mut_doc_set_root(doc,obj);
    *bytes=yyjson_mut_write(doc,0,size);
    if (!*bytes) goto allocation;
    if (*size>VR_SUBTITLE_CHECKPOINT_LIMIT) {
        free(*bytes);*bytes=NULL;*size=0;
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"subtitle checkpoint exceeds safe size");
        goto done;
    }
    okay=true;
    goto done;
allocation:
    vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"could not encode subtitle checkpoint");
done:
    free(cues);yyjson_mut_doc_free(doc);yyjson_doc_free(timing_doc);yyjson_doc_free(filtered);norm_free(n);
    return okay;
}

static bool typed_string(yyjson_val *v, bool optional, size_t limit, char **out) {
    if (optional && (!v || yyjson_is_null(v))) { *out=NULL;return true; }
    if (!yyjson_is_str(v) || yyjson_get_len(v)>limit) return false;
    *out=norm_string(v,0);
    return *out!=NULL;
}

bool vr_subtitle_read_cues(yyjson_val *array, uint64_t clip, vr_asr_overlap_cue **out, size_t *count) {
    if (!yyjson_is_arr(array) || yyjson_arr_size(array)>VR_ASR_OVERLAP_MAX_CUES) return false;
    size_t n=yyjson_arr_size(array),i,max;
    vr_asr_overlap_cue *rows=calloc(n?n:1U,sizeof(*rows));
    yyjson_val *row;
    if (!rows) return false;
    yyjson_arr_foreach(array,i,max,row) {
        vr_asr_overlap_cue *cue=&rows[i];
        yyjson_val *a=norm_get(row,"start_ms"),*b=norm_get(row,"end_ms");
        if (!yyjson_is_uint(a) || !yyjson_is_uint(b)) goto bad;
        cue->start_ms=yyjson_get_uint(a);cue->end_ms=yyjson_get_uint(b);
        bool valid=true;
        norm_optional confidence=norm_opt(norm_get(row,"confidence"),&valid);
        if (!valid || cue->start_ms>=cue->end_ms || cue->end_ms>clip ||
            !typed_string(norm_get(row,"text"),false,20000U,&cue->text) ||
            !typed_string(norm_get(row,"secondary_text"),true,20000U,&cue->secondary_text)) goto bad;
        cue->has_confidence=confidence.present;cue->confidence=confidence.value;
    }
    *out=rows;*count=n;return true;
bad:
    vr_asr_overlap_typed_free(rows,n);return false;
}

static bool checkpoint_words(yyjson_val *array, double duration, vr_semantic_word **out, size_t *count) {
    if (!array || yyjson_is_null(array)) return true;
    if (!yyjson_is_arr(array) || yyjson_arr_size(array)>VR_SEMANTIC_MAX_TIMELINE_WORDS) return false;
    size_t n=yyjson_arr_size(array),i,max;
    vr_semantic_word *words=calloc(n?n:1U,sizeof(*words));
    if (!words) return false;
    yyjson_val *row;
    yyjson_arr_foreach(array,i,max,row) {
        vr_semantic_word *word=&words[i];
        yyjson_val *text=norm_get(row,"text");
        bool valid=true;
        norm_optional probability=norm_opt(norm_get(row,"probability"),&valid);
        if (!valid || !yyjson_is_str(text) || yyjson_get_len(text)>VR_SEMANTIC_MAX_WORD_BYTES ||
            !norm_number(norm_get(row,"start"),&word->start) || !norm_number(norm_get(row,"end"),&word->end) ||
            word->start<0.0 || word->end>duration || word->end<=word->start ||
            (i && words[i-1].start>word->start)) {free(words);return false;}
        word->text=yyjson_get_str(text);word->bytes=yyjson_get_len(text);
        word->has_probability=probability.present;word->probability=probability.value;
    }
    *out=words;*count=n;return true;
}

static bool finish_words(const vr_semantic_word *words, size_t count, const vr_external_whisper *provider,
    vr_asr_overlap_cue **result, size_t *result_count) {
    vr_semantic_span *groups=malloc(count*sizeof(*groups));
    vr_asr_overlap_cue *merged=NULL;
    size_t n=0;
    double seconds;size_t chars;
    segmentation(provider,&seconds,&chars);
    bool okay=groups && vr_semantic_groups(words,count,seconds,chars,groups,&n) && n<=VR_ASR_OVERLAP_MAX_CUES;
    if (okay) { merged=calloc(n?n:1U,sizeof(*merged));okay=merged!=NULL; }
    for (size_t i=0;okay && i<n;++i) {
        vr_semantic_description d;
        okay=vr_semantic_describe(words+groups[i].lo,groups[i].hi-groups[i].lo,&d);
        if (okay) {
            merged[i]=(vr_asr_overlap_cue){norm_u64(round(d.start*1000.0)),norm_u64(round(d.end*1000.0)),
                norm_copy(d.text,d.bytes),NULL,d.has_confidence,d.confidence};
            okay=merged[i].text!=NULL;
        }
    }
    if (okay) okay=vr_asr_overlap_reconcile_typed(merged,n,result,result_count);
    vr_asr_overlap_typed_free(merged,n);free(groups);
    return okay;
}

#include "asr_word_splice.inc"

static void truncate_words(vr_asr_timeline *t,size_t keep){
    while(t->word_count>keep)free((char *)t->words[--t->word_count].text);
}
void vr_asr_timeline_clear(vr_asr_timeline *t){
    truncate_words(t,0);
    free(t->words);free(t->spans);free(t->language);
    vr_asr_overlap_typed_free(t->cues,t->count);*t=(vr_asr_timeline){0};
}

/* Validate the entire window before mutating the accumulated timeline, so
 * a corrupt cache entry can be replaced without replaying earlier windows. */
bool vr_asr_timeline_append(vr_asr_timeline *t,yyjson_val *root,const vr_external_whisper *p,
    double seconds,const char *fingerprint,vr_error *error){
    yyjson_val *revision=norm_get(root,"revision"),*offset=norm_get(root,"offset_ms");
    yyjson_val *hash=norm_get(root,"fingerprint"),*ranges=norm_get(root,"vad_spans"),*words=norm_get(root,"words");
    uint64_t start=norm_u64(round(p->start*1000)),end=start+norm_u64(round(seconds*1000));
    vr_asr_overlap_cue *rows=NULL;vr_semantic_word *next=NULL;
    size_t count=0,n=0,ns=yyjson_arr_size(ranges),i,max;
    char *lang=NULL;bool ok=false;
    vr_asr_timing_span spans[VR_ASR_TIMING_MAX_SPANS];
    if(!fingerprint||strlen(fingerprint)!=64||!yyjson_is_uint(revision)||yyjson_get_uint(revision)!=8||!yyjson_is_uint(offset)||yyjson_get_uint(offset)!=start||
       !yyjson_is_str(hash)||yyjson_get_len(hash)!=64||memcmp(yyjson_get_str(hash),fingerprint,64)||
       (ranges&&!yyjson_is_arr(ranges))||ns>VR_ASR_TIMING_MAX_SPANS||
       !vr_subtitle_read_cues(norm_get(root,"cues"),norm_u64(round(p->total*1000)),&rows,&count)||
       !checkpoint_words(words,seconds,&next,&n)||!typed_string(norm_get(root,"language"),true,1024,&lang))goto invalid;
    for(i=0;i<count;i++)if(rows[i].start_ms<start||rows[i].start_ms>=end)goto invalid;
    yyjson_val *pair;
    yyjson_arr_foreach(ranges,i,max,pair){
        yyjson_val *a=yyjson_arr_get(pair,0),*b=yyjson_arr_get(pair,1);
        if(yyjson_arr_size(pair)!=2||!yyjson_is_uint(a)||!yyjson_is_uint(b)||yyjson_get_uint(a)<start||
           yyjson_get_uint(a)>=yyjson_get_uint(b)||yyjson_get_uint(b)>end)goto invalid;
        spans[i]=(vr_asr_timing_span){yyjson_get_uint(a),yyjson_get_uint(b)};
    }
    if(count>VR_ASR_OVERLAP_MAX_CUES-t->count){vr_error_set(error,VR_ERROR_UNAVAILABLE,"ASR timeline exceeds cue limit");goto done;}
    if(count){
        vr_asr_overlap_cue *more=realloc(t->cues,(t->count+count)*sizeof(*more));
        if(!more)goto oom;
        t->cues=more;memcpy(t->cues+t->count,rows,count*sizeof(*rows));t->count+=count;
        free(rows);rows=NULL;count=0;
        if(!lang||!lang[strspn(lang," \t\r\n")]||!strcmp(lang,"auto"))t->missing_language=true;
        else{
            for(char *v=lang;*v;v++)if(*v>='A'&&*v<='Z')*v=(char)(*v-'A'+'a');
            if(!t->language){t->language=lang;lang=NULL;}
            else if(strcmp(lang,t->language))t->mixed_languages=true;
        }
    }
    size_t keep=0,skip=0;
    for(i=0;i<n;i++){next[i].start+=p->start;next[i].end+=p->start;}
    if(!t->fallback&&(!yyjson_is_arr(words)||n>VR_SEMANTIC_MAX_TIMELINE_WORDS-t->word_count||
       global_splice(t->words,t->word_count,next,n,p->start,p->overlap,&keep,&skip)!=SPLICE_ACCEPTED)){
        t->fallback=true;truncate_words(t,0);
    }
    if(!t->fallback&&n){
        truncate_words(t,keep);
        vr_semantic_word *more=realloc(t->words,(keep+n-skip)*sizeof(*more));
        if(!more)goto oom;
        t->words=more;
        for(i=skip;i<n;i++){
            char *copy=norm_copy(next[i].text,next[i].bytes);
            if(!copy)goto oom;
            next[i].text=copy;t->words[t->word_count++]=next[i];
        }
    }
    if(!t->fallback&&ns){
        if(t->span_count+ns>VR_SEMANTIC_MAX_TIMELINE_WORDS)goto oom;
        vr_asr_timing_span *more=realloc(t->spans,(t->span_count+ns)*sizeof(*more));
        if(!more)goto oom;
        t->spans=more;memcpy(more+t->span_count,spans,ns*sizeof(*more));t->span_count+=ns;
    }
    ok=true;goto done;
invalid:
    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"subtitle checkpoint does not match the recognition window");goto done;
oom:
    vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"ASR timeline allocation failed");
done:
    free(lang);free(next);vr_asr_overlap_typed_free(rows,count);return ok;
}

static int span_order(const void *left,const void *right){
    const vr_asr_timing_span *a=left,*b=right;
    return (a->start_ms>b->start_ms)-(a->start_ms<b->start_ms);
}
/* The sparse-speech heuristic needs speech units, not a dictionary tokenizer.
 * Count CJK letters individually even when ASR omits every space. */
static bool cjk_letter(UChar32 c){
    if(!u_isalpha(c))return false;
    int32_t script=u_getIntPropertyValue(c,UCHAR_SCRIPT);
    return script==USCRIPT_HAN||script==USCRIPT_HIRAGANA||script==USCRIPT_KATAKANA||script==USCRIPT_HANGUL;
}
static void credible_openvino(vr_asr_overlap_cue *rows,size_t *count){
    size_t total=0,kept=0;bool credible=false;
    for(size_t i=0;i<*count;i++){
        const uint8_t *text=(const uint8_t *)rows[i].text;
        int32_t length=(int32_t)strlen(rows[i].text);size_t letters=0,words=0;bool in_word=false;
        for(int32_t j=0;j<length;){
            UChar32 c;U8_NEXT(text,j,length,c);
            if(u_isUAlphabetic(c))letters++;
            if(cjk_letter(c)){words++;in_word=false;}
            else if(norm_white(c))in_word=false;
            else if(!in_word&&u_isalnum(c)){words++;in_word=true;}
        }
        total+=letters;credible|=letters>=2||total>=8;
        uint64_t ms=rows[i].end_ms-rows[i].start_ms;
        if((ms>=8000&&words<=3)||(ms>=4000&&words<=1)){
            free(rows[i].text);free(rows[i].secondary_text);
        }else rows[kept++]=rows[i];
    }
    if(!credible)while(kept){--kept;free(rows[kept].text);free(rows[kept].secondary_text);}
    *count=kept;
}

bool vr_asr_timeline_finish(vr_asr_timeline *t,const vr_external_whisper *p,
    vr_asr_overlap_cue **rows,size_t *count,char **language,vr_error *error){
    *rows=NULL;*count=0;*language=NULL;
    if(t->word_count){
        if(!finish_words(t->words,t->word_count,p,rows,count))goto failed;
        if(t->span_count){
            qsort(t->spans,t->span_count,sizeof(*t->spans),span_order);
            size_t used=0;
            for(size_t i=0;i<t->span_count;i++){
                vr_asr_timing_span v=t->spans[i];
                if(!used||v.start_ms>t->spans[used-1].end_ms)t->spans[used++]=v;
                else if(v.end_ms>t->spans[used-1].end_ms)t->spans[used-1].end_ms=v.end_ms;
            }
            if(!refine(*rows,*count,t->spans,used,norm_u64(p->total*1000)))goto failed;
        }
    }
    if(!*count){
        free(*rows);*rows=NULL;
        if(!vr_asr_overlap_reconcile_typed(t->cues,t->count,rows,count))goto failed;
    }
    if(p->backend==VR_ASR_OV)credible_openvino(*rows,count);
    if(t->mixed_languages)return true;
    if(!t->missing_language&&t->language){*language=t->language;t->language=NULL;}
    else if(*p->language&&strcmp(p->language,"auto")&&!(*language=strdup(p->language)))goto failed;
    return true;
failed:
    vr_asr_overlap_typed_free(*rows,*count);*rows=NULL;*count=0;
    vr_error_set(error,VR_ERROR_UNAVAILABLE,"ASR subtitle timing reconciliation failed");return false;
}
