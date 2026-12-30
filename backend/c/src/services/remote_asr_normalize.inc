/* ASR response normalization shared by the subtitle worker and the
 * original gated admission diagnostics. Authority stays in each caller. */
#include "videoroll/subtitle_asr_semantic.h"
#include "videoroll/subtitle_asr_timing.h"
#include "videoroll/subtitle_asr_overlap.h"
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

#ifdef VR_NATIVE_EXTERNAL_NORMALIZE
#define NORM_SEGMENTS VR_ASR_OVERLAP_MAX_CUES
#define NORM_WORDS VR_SEMANTIC_MAX_TIMELINE_WORDS
#else
#define NORM_SEGMENTS 2048U
#define NORM_WORDS VR_SEMANTIC_MAX_WORDS
#endif
#define NORM_TEXT_BYTES (1024U*1024U)
typedef struct { bool present; double value; } norm_optional;
typedef struct {
    norm_optional confidence,no_speech,logprob,compression;
} norm_quality;
typedef struct {
    double start,end;
    char *text;
    norm_quality quality;
    size_t ordinal;
} norm_segment;
typedef struct {
    vr_semantic_word word;
    size_t ordinal;
} norm_word;
typedef enum { NORM_HELD,NORM_READY,NORM_SCHEMA,NORM_REJECTED,NORM_UNTIMED } norm_state;
/* Actual Rust SubtitleCue fields. Secondary text is always None here. */
typedef struct {
    uint64_t start_ms,end_ms;
    char *text,*secondary_text;
    norm_optional confidence;
} norm_cue;
typedef enum {WINDOW_NONE,WINDOW_HELD,WINDOW_READY,WINDOW_UNAVAILABLE} norm_window_state;
typedef enum {TIMING_NONE,TIMING_HELD,TIMING_READY,TIMING_LOCAL_REQUIRED} norm_timing_state;
typedef enum {CHECKPOINT_NONE,CHECKPOINT_HELD,CHECKPOINT_COMMITTED,CHECKPOINT_UNCERTAIN,CHECKPOINT_RESTORED} norm_checkpoint_state;
typedef enum {CACHE_NONE,CACHE_ABSENT,CACHE_EXISTING_MISS,CACHE_HELD,CACHE_UNCERTAIN,CACHE_RESTORED} norm_cache_state;
typedef enum {GLOBAL_NONE,GLOBAL_HELD,GLOBAL_ACCEPTED,GLOBAL_FINAL} norm_global_state;
struct vr_remote_asr_normalized {
    norm_state state;
#ifdef VR_NATIVE_EXTERNAL_NORMALIZE
    norm_segment *segments; size_t segment_count,segment_capacity;
    norm_word *words; size_t word_count,word_capacity;
#else
    norm_segment segments[NORM_SEGMENTS];size_t segment_count;
    norm_word words[NORM_WORDS];size_t word_count;
#endif
    bool has_words;
    char *text,*language;
    yyjson_val *timing_vad; /* borrowed exclusively from retained B198 document */
    norm_window_state window_state;
    norm_cue *cues;size_t cue_count;
    const char *window_error; /* original static Unavailable text, only if confirmed */
    norm_timing_state timing_state;
    vr_asr_timing_span *vad_spans;size_t vad_span_count;
    norm_checkpoint_state checkpoint_state;
    char checkpoint_name[32],checkpoint_temp[80],checkpoint_body_sha256[65];
    uint64_t checkpoint_dev,checkpoint_ino;int checkpoint_retained_fd;
    int checkpoint_walk_failed_close_fd,checkpoint_walk_retained_fd,checkpoint_temp_failed_close_fd;
    bool checkpoint_walk_uncertain,checkpoint_renamed,checkpoint_commit_ack;
    norm_cache_state cache_state;
    yyjson_doc *cache_doc; /* owns restored word strings */
    int cache_failed_close_fd,cache_pin_failed_close_fd,cache_proc_failed_close_fd,cache_pin_retained_fd;
    norm_global_state global_state;
    bool global_consumed;
};
static void norm_free(vr_remote_asr_normalized *n){
    if(!n)return;
    for(size_t i=0;i<n->segment_count;++i)free(n->segments[i].text);
    for(size_t i=0;i<n->cue_count;++i){free(n->cues[i].text);free(n->cues[i].secondary_text);}
#ifdef VR_NATIVE_EXTERNAL_NORMALIZE
    free(n->segments);free(n->words);
#endif
    free(n->vad_spans);free(n->cues);free(n->text);free(n->language);yyjson_doc_free(n->cache_doc);free(n);
}
#if defined(VR_NATIVE_EXTERNAL_NORMALIZE) || (defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_WIRE) && VR_WITH_UNQUALIFIED_REMOTE_ASR_WIRE == 1 && \
    defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1)
#ifndef VR_NATIVE_EXTERNAL_NORMALIZE
static bool norm_authority(void){return false;}
#endif
static bool norm_white(UChar32 c){
    return (c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static bool norm_bounds(const char *s,size_t n,size_t *lo,size_t *hi,size_t *scalars,size_t *nonwhite,bool *ascii){
    if(!s||n>NORM_TEXT_BYTES||memchr(s,0,n))return false;
    *lo=n;*hi=0;*scalars=0;*nonwhite=0;*ascii=true;
    for(int32_t i=0;(size_t)i<n;){int32_t pos=i;UChar32 c;U8_NEXT((const uint8_t *)s,i,(int32_t)n,c);
        if(c<0)return false;
        ++*scalars;if(c>=128)*ascii=false;
        if(!norm_white(c)){if(*lo==n)*lo=(size_t)pos;*hi=(size_t)i;++*nonwhite;}
    }
    if(!*hi)*lo=0;
    return true;
}
static char *norm_copy(const char *s,size_t n){
    size_t lo,hi,count,nonwhite;bool ascii;
    if(!norm_bounds(s,n,&lo,&hi,&count,&nonwhite,&ascii))return NULL;
    char *p=malloc(n+1);if(p){memcpy(p,s,n);p[n]=0;}return p;
}
/* Text modes: exact serde, Rust trim, or split_whitespace().join(" "). */
static char *norm_string(yyjson_val *v,unsigned mode){
    if(!yyjson_is_str(v))return norm_copy("",0);
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v),lo,hi,count,nonwhite;bool ascii;
    if(!norm_bounds(s,n,&lo,&hi,&count,&nonwhite,&ascii))return NULL;
    if(mode==0)return norm_copy(s,n);
    if(mode==1)return norm_copy(s+lo,hi-lo);
    char *p=malloc(n+1);if(!p)return NULL;
    size_t k=0;bool gap=false;
    for(int32_t i=(int32_t)lo;(size_t)i<hi;){int32_t pos=i;UChar32 c;U8_NEXT((const uint8_t *)s,i,(int32_t)n,c);
        if(norm_white(c)){gap=true;continue;}if(gap&&k)p[k++]=' ';gap=false;
        memcpy(p+k,s+pos,(size_t)(i-pos));k+=(size_t)(i-pos);
    }
    p[k]=0;return p;
}
static yyjson_val *norm_get(yyjson_val *v,const char *key){
    /* B198 canonicalizes serde-like Value before receipt; object only. */
    return yyjson_is_obj(v)?yyjson_obj_get(v,key):NULL;
}
static bool norm_number(yyjson_val *v,double *out){
    if(!yyjson_is_num(v))return false;
    *out=yyjson_get_num(v);return isfinite(*out);
}
static norm_optional norm_opt(yyjson_val *v,bool *valid){
    norm_optional o={0};if(!v||yyjson_is_null(v))return o;
    if(!norm_number(v,&o.value))*valid=false;else o.present=true;return o;
}
static norm_state norm_serde_segment(yyjson_val *v,norm_segment *s){
    if(!yyjson_is_obj(v))return yyjson_is_arr(v)?NORM_HELD:NORM_SCHEMA;
    if(!norm_number(norm_get(v,"start"),&s->start)||!norm_number(norm_get(v,"end"),&s->end)||
       !yyjson_is_str(norm_get(v,"text")))return NORM_SCHEMA;
    bool valid=true;
    s->quality.confidence=norm_opt(norm_get(v,"confidence"),&valid);
    s->quality.no_speech=norm_opt(norm_get(v,"no_speech_prob"),&valid);
    s->quality.logprob=norm_opt(norm_get(v,"avg_logprob"),&valid);
    s->quality.compression=norm_opt(norm_get(v,"compression_ratio"),&valid);
    if(!valid)return NORM_SCHEMA;
    s->text=norm_string(norm_get(v,"text"),0);return s->text?NORM_READY:NORM_HELD;
}
static bool norm_push(vr_remote_asr_normalized *n,norm_segment *s){
    if(!s->text||n->segment_count>=NORM_SEGMENTS){free(s->text);s->text=NULL;return false;}
#ifdef VR_NATIVE_EXTERNAL_NORMALIZE
    if(n->segment_count==n->segment_capacity){
        size_t cap=n->segment_capacity?n->segment_capacity*2U:32U;
        if(cap>NORM_SEGMENTS)cap=NORM_SEGMENTS;
        norm_segment *p=realloc(n->segments,cap*sizeof(*p));
        if(!p){free(s->text);s->text=NULL;return false;}
        n->segments=p;n->segment_capacity=cap;
    }
#endif
    s->ordinal=n->segment_count;n->segments[n->segment_count++]=*s;s->text=NULL;return true;
}
static bool norm_language(vr_remote_asr_normalized *n,yyjson_val *v){
    if(!yyjson_is_str(v))return true;
    n->language=norm_string(v,0);return n->language!=NULL;
}
static double norm_clamp(double x,double lo,double hi){return fmin(fmax(x,lo),hi);}
static norm_state norm_groq(yyjson_val *root,vr_remote_asr_normalized *n){
    if(!yyjson_is_obj(root))return yyjson_is_arr(root)?NORM_HELD:NORM_SCHEMA;
    yyjson_val *rows=norm_get(root,"segments"),*text=norm_get(root,"text"),*lang=norm_get(root,"language");
    if((rows&&!yyjson_is_arr(rows))||(text&&!yyjson_is_str(text))||
       (lang&&!yyjson_is_null(lang)&&!yyjson_is_str(lang)))return NORM_SCHEMA;
    n->text=norm_string(text,0);if(!n->text||!norm_language(n,lang))return NORM_HELD;
    n->timing_vad=norm_get(root,"timing_vad");
    if(yyjson_is_null(n->timing_vad))n->timing_vad=NULL;
    size_t i,max;yyjson_val *v;
    yyjson_arr_foreach(rows,i,max,v){
        norm_segment s={0};norm_state st=norm_serde_segment(v,&s);
        if(st!=NORM_READY)return st;
        if(!norm_push(n,&s))return NORM_HELD;
    }return NORM_READY;
}
/* Rust Cloudflare accepts finite numeric strings; never coerce malformed
 * strings. Unknown syntax outside bounded decimal grammar holds the response. */
#include <locale.h>
#include <errno.h>
static bool norm_cf_number(yyjson_val *v,double def,double *out){
    *out=def;double x;if(norm_number(v,&x)){*out=x;return true;}
    if(!yyjson_is_str(v))return true;
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v);
    if(n>256||memchr(s,0,n))return false;
    size_t i=0,digits=0;if(i<n&&(s[i]=='+'||s[i]=='-'))++i;
    while(i<n&&s[i]>='0'&&s[i]<='9'){++i;++digits;}
    if(i<n&&s[i]=='.'){++i;while(i<n&&s[i]>='0'&&s[i]<='9'){++i;++digits;}}
    if(i<n&&(s[i]=='e'||s[i]=='E')){
        ++i;if(i<n&&(s[i]=='+'||s[i]=='-'))++i;size_t begin=i;
        while(i<n&&s[i]>='0'&&s[i]<='9')++i;
        if(i==begin)return true;
    }
    if(!digits||i!=n)return true;
    locale_t loc=newlocale(LC_NUMERIC_MASK,"C",(locale_t)0);if(!loc)return false;
    char *end=NULL;x=strtod_l(s,&end,loc);freelocale(loc);
    if(end==s+n&&isfinite(x))*out=x;
    return true;
}
static norm_state norm_cf(yyjson_val *root,double duration,vr_remote_asr_normalized *n){
    if(!yyjson_is_obj(root)||yyjson_is_false(norm_get(root,"success")))return NORM_REJECTED;
    yyjson_val *result=norm_get(root,"result");if(!yyjson_is_obj(result))result=root;
    n->text=norm_copy("",0);if(!n->text||!norm_language(n,norm_get(result,"language")))return NORM_HELD;
    size_t i,max;yyjson_val *v;
    yyjson_arr_foreach(norm_get(result,"segments"),i,max,v){
        norm_segment s={0};s.text=norm_string(norm_get(v,"text"),2);if(!s.text)return NORM_HELD;
        if(!*s.text){free(s.text);continue;}
        if(!norm_cf_number(norm_get(v,"start"),0,&s.start)){free(s.text);return NORM_HELD;}
        s.start=norm_clamp(s.start,0,duration);
        if(!norm_cf_number(norm_get(v,"end"),s.start,&s.end)){free(s.text);return NORM_HELD;}
        s.end=norm_clamp(s.end,s.start,duration);
        if(s.end<=s.start){free(s.text);continue;}if(!norm_push(n,&s))return NORM_HELD;
    }
    if(!n->segment_count){
        norm_segment s={0};size_t used=0;bool seen=false;s.text=malloc(1);if(!s.text)return NORM_HELD;s.text[0]=0;
        yyjson_arr_foreach(norm_get(result,"words"),i,max,v){
            char *p=norm_string(norm_get(v,"word"),2);double start,end;
            if(!p||!norm_cf_number(norm_get(v,"start"),0,&start)){free(p);free(s.text);return NORM_HELD;}
            start=norm_clamp(start,0,duration);
            if(!norm_cf_number(norm_get(v,"end"),start,&end)){free(p);free(s.text);return NORM_HELD;}
            end=norm_clamp(end,start,duration);
            if(*p&&end>start){
                size_t k=strlen(p),gap=seen?1U:0U;if(gap>NORM_TEXT_BYTES-used||k>NORM_TEXT_BYTES-used-gap){free(p);free(s.text);return NORM_HELD;}
                char *next=realloc(s.text,used+gap+k+1);if(!next){free(p);free(s.text);return NORM_HELD;}s.text=next;
                if(seen)s.text[used++]=' ';else s.start=start;memcpy(s.text+used,p,k+1);used+=k;s.end=end;seen=true;
            }free(p);
        }
        if(seen&&s.end>s.start){if(!norm_push(n,&s))return NORM_HELD;}else free(s.text);
    }
    if(!n->segment_count){
        norm_segment s={.start=0,.end=duration,.text=norm_string(norm_get(result,"text"),2)};
        if(!s.text)return NORM_HELD;
        if(*s.text&&duration>0){if(!norm_push(n,&s))return NORM_HELD;}else free(s.text);
    }return NORM_READY;
}
static bool norm_words(yyjson_val *rows,double duration,norm_word *words,size_t capacity,size_t *count){
    *count=0;size_t i,max;yyjson_val *v;
    yyjson_arr_foreach(rows,i,max,v){
        yyjson_val *t=norm_get(v,"word");if(!yyjson_is_str(t))continue;
        const char *p=yyjson_get_str(t);size_t bytes=yyjson_get_len(t),lo,hi,scalars,nonwhite;bool ascii;
        if(!norm_bounds(p,bytes,&lo,&hi,&scalars,&nonwhite,&ascii))return false;
        if(!hi)continue;
        double start,end,prob;if(!norm_number(norm_get(v,"start"),&start)||!norm_number(norm_get(v,"end"),&end))continue;
        start=norm_clamp(start,0,duration);end=norm_clamp(end,0,duration);
        if(end<=start)continue;
        if(*count>=capacity||bytes>VR_SEMANTIC_MAX_WORD_BYTES)return false;
        bool has=norm_number(norm_get(v,"probability"),&prob);
        words[*count]=(norm_word){.word={.start=start,.end=end,.text=p,.bytes=bytes,.has_probability=has,
            .probability=has?norm_clamp(prob,0,1):0},.ordinal=i};
        ++*count;
    }return true;
}
static int norm_word_cmp(const void *a,const void *b){
    const norm_word *x=a,*y=b;
    if(x->word.start!=y->word.start)return x->word.start<y->word.start?-1:1;
    if(x->word.end!=y->word.end)return x->word.end<y->word.end?-1:1;
    return (x->ordinal>y->ordinal)-(x->ordinal<y->ordinal);
}
static unsigned norm_class(norm_quality q){
    return (q.no_speech.present&&q.no_speech.value>0.85?1U:0U)|
        (q.logprob.present&&q.logprob.value< -1?2U:0U)|
        (q.compression.present&&q.compression.value>3.5?4U:0U);
}
static bool norm_regroup(norm_word *words,size_t count,norm_quality q,double seconds,size_t chars,vr_remote_asr_normalized *n){
    if(!count)return true;
    qsort(words,count,sizeof(*words),norm_word_cmp);
    vr_semantic_word *plain=malloc(count*sizeof(*plain));
    vr_semantic_span *groups=malloc(count*sizeof(*groups));size_t groups_n=0;
    bool okay=false;
    if(!plain||!groups)goto done;
    for(size_t i=0;i<count;++i)plain[i]=words[i].word;
    if(!vr_semantic_groups(plain,count,seconds,chars,groups,&groups_n))goto done;
    size_t cursor=0;
    for(size_t i=0;i<groups_n;++i){
        if(groups[i].lo!=cursor||groups[i].hi<=cursor||groups[i].hi>count)goto done;
        vr_semantic_description d;if(!vr_semantic_describe(plain+cursor,groups[i].hi-cursor,&d))goto done;
        if(d.bytes){norm_segment s={.start=d.start,.end=d.end,.text=norm_copy(d.text,d.bytes),.quality=q};
            if(d.has_confidence)s.quality.confidence=(norm_optional){true,d.confidence};
            if(!norm_push(n,&s))goto done;}
        cursor=groups[i].hi;
    }
    okay=cursor==count;
done:
    free(plain);free(groups);return okay;
}
/* Rust's word join only changes spacing. Compare the alphanumeric
 * streams directly, including the lowercase expansion of U+0130. */
typedef struct {const char *text;int32_t at,len;bool dot;} norm_letters;
static UChar32 norm_next_letter(norm_letters *it){
    if(it->dot){it->dot=false;return 0x307;}
    while(it->at<it->len){
        UChar32 c;U8_NEXT((const uint8_t *)it->text,it->at,it->len,c);
        int8_t type=u_charType(c);
        if(!u_hasBinaryProperty(c,UCHAR_ALPHABETIC)&&type!=U_DECIMAL_DIGIT_NUMBER&&
           type!=U_LETTER_NUMBER&&type!=U_OTHER_NUMBER)continue;
        if(c==0x130){it->dot=true;return 'i';}
        return u_tolower(c);
    }
    return -1;
}
static bool norm_complete(norm_word *words,size_t count,yyjson_val *raw,const char *text,bool *complete){
    *complete=false;if(!yyjson_is_arr(raw)||!count||count!=yyjson_arr_size(raw))return true;
    norm_letters a={.text=text,.len=(int32_t)strlen(text)};
    for(size_t i=0;i<count;++i){
        norm_letters b={.text=words[i].word.text,.len=(int32_t)words[i].word.bytes};
        UChar32 c;
        while((c=norm_next_letter(&b))>=0)if(norm_next_letter(&a)!=c)return true;
    }
    *complete=norm_next_letter(&a)<0;return true;
}
static bool norm_append_words(norm_word *dst,size_t *count,const norm_word *src,size_t size){
    if(size>NORM_WORDS-*count)return false;
    for(size_t i=0;i<size;++i){dst[*count]=src[i];dst[*count].ordinal=*count;++*count;}return true;
}
static int norm_segment_cmp(const void *a,const void *b){
    const norm_segment *x=a,*y=b;
    if(x->start!=y->start)return x->start<y->start?-1:1;
    if(x->end!=y->end)return x->end<y->end?-1:1;
    return (x->ordinal>y->ordinal)-(x->ordinal<y->ordinal);
}
typedef struct {char *s[NORM_SEGMENTS];size_t len[NORM_SEGMENTS],count;} norm_chunks;
/* Emit into the final merged list exactly as external_text_chunks:
 * test candidate with a space, but concatenate without that space. */
static bool norm_chunk_add(norm_chunks *c,const char *p,size_t bytes,size_t chars,size_t max){
    if(!bytes)return true;
    if(c->count&&c->len[c->count-1]+1+chars<=max){
        size_t i=c->count-1,n=strlen(c->s[i]);
        if(bytes>NORM_TEXT_BYTES-n)return false;
        char *q=realloc(c->s[i],n+bytes+1);if(!q)return false;
        memcpy(q+n,p,bytes);q[n+bytes]=0;c->s[i]=q;c->len[i]+=chars;return true;
    }
    if(c->count>=NORM_SEGMENTS)return false;
    char *q=norm_copy(p,bytes);if(!q)return false;
    c->s[c->count]=q;c->len[c->count++]=chars;return true;
}
static bool norm_text_unit(norm_chunks *c,const char *p,size_t n,size_t max){
    size_t lo,hi,chars,nonwhite;bool ascii;
    if(!norm_bounds(p,n,&lo,&hi,&chars,&nonwhite,&ascii))return false;
    if(!hi)return true;
    p+=lo;n=hi-lo;
    if(!norm_bounds(p,n,&lo,&hi,&chars,&nonwhite,&ascii))return false;
    if(chars<=max)return norm_chunk_add(c,p,n,chars,max);
    if(chars==nonwhite){
        int32_t start=0;size_t k=0;
        for(int32_t i=0;(size_t)i<n;){UChar32 cp;U8_NEXT((const uint8_t *)p,i,(int32_t)n,cp);
            if(++k==max||(size_t)i==n){
                if(!norm_chunk_add(c,p+start,(size_t)(i-start),k,max))return false;
                start=i;k=0;
            }
        }return true;
    }
    /* For whitespace-bearing units, the source keeps an overlong single
     * token intact and builds other parts with a single separating space. */
    char *part=malloc(n+1);if(!part)return false;size_t part_bytes=0,part_chars=0;
    int32_t i=0;bool ok=true;
    while((size_t)i<n){
        int32_t start=i,after=i;UChar32 cp;U8_NEXT((const uint8_t *)p,after,(int32_t)n,cp);
        if(norm_white(cp)){i=after;continue;}
        size_t token_chars=0;
        while((size_t)i<n){
            after=i;U8_NEXT((const uint8_t *)p,after,(int32_t)n,cp);
            if(norm_white(cp))break;
            i=after;++token_chars;
        }
        size_t token_bytes=(size_t)(i-start);
        if(part_bytes&&part_chars+1+token_chars>max){
            if(!norm_chunk_add(c,part,part_bytes,part_chars,max)){ok=false;break;}
            part_bytes=0;part_chars=0;
        }
        if(part_bytes){part[part_bytes++]=' ';++part_chars;}
        memcpy(part+part_bytes,p+start,token_bytes);part_bytes+=token_bytes;part_chars+=token_chars;
    }
    if(ok&&part_bytes)ok=norm_chunk_add(c,part,part_bytes,part_chars,max);
    free(part);return ok;
}
static bool norm_fallback_split(vr_remote_asr_normalized *n,const norm_segment *seg,const char *text,size_t chars){
    norm_chunks *c=calloc(1,sizeof(*c));if(!c)return false;
    size_t bytes=strlen(text),total=0;int32_t start=0;bool ok=true;
    for(int32_t i=0;(size_t)i<bytes;){UChar32 cp;U8_NEXT((const uint8_t *)text,i,(int32_t)bytes,cp);
        if(cp==0x3002||cp==0xff01||cp==0xff1f||cp=='!'||cp=='?'||cp==0xff1b||cp==';'||cp==0xff1a||cp==':'){
            if(!norm_text_unit(c,text+start,(size_t)(i-start),chars)){ok=false;break;}start=i;
        }
    }
    if(ok&&(size_t)start<bytes)ok=norm_text_unit(c,text+start,bytes-(size_t)start,chars);
    size_t weights[NORM_SEGMENTS];
    for(size_t i=0;ok&&i<c->count;++i){
        size_t lo,hi,scalar,weight;bool ascii;
        if(!norm_bounds(c->s[i],strlen(c->s[i]),&lo,&hi,&scalar,&weight,&ascii)){ok=false;break;}
        weights[i]=weight?weight:1;total+=weights[i];
    }
    if(ok&&c->count){
        size_t consumed=0;double cursor=seg->start;
        for(size_t i=0;i<c->count;++i){
            consumed+=weights[i];
            double end=i+1==c->count?seg->end:fmin(seg->end,seg->start+(seg->end-seg->start)*((double)consumed/(double)total));
            norm_segment x={.start=cursor,.end=fmax(cursor,end),.text=c->s[i],.quality=seg->quality};
            c->s[i]=NULL;if(!norm_push(n,&x)){ok=false;break;}cursor=end;
        }
    }
    for(size_t i=0;i<c->count;++i)free(c->s[i]);
    free(c);return ok;
}
static norm_state norm_external_project(yyjson_val *root,double duration,double seconds,size_t chars,
    vr_remote_asr_normalized *n,norm_word *pending,norm_word *row,size_t row_cap){
    char *top=norm_string(norm_get(root,"text"),1);if(!top)return NORM_HELD;n->text=top;
    if(!norm_language(n,norm_get(root,"language")))return NORM_HELD;
    yyjson_val *rows=norm_get(root,"segments");size_t count=0,row_n=0;
    norm_quality quality={0};n->has_words=true;
    size_t i,max;yyjson_val *v;
    yyjson_arr_foreach(rows,i,max,v){
        yyjson_val *raw=norm_get(v,"words");
        if(!norm_words(raw,duration,row,row_cap,&row_n))return NORM_HELD;
        norm_segment seg={0};norm_state typed=norm_serde_segment(v,&seg);
        if(typed==NORM_HELD&&!yyjson_is_arr(v))return NORM_HELD;
        norm_quality next=typed==NORM_READY?seg.quality:(norm_quality){0};
        char *text=norm_string(norm_get(v,"text"),1);
        if(!text){free(seg.text);return NORM_HELD;}
        if(n->has_words){
            unsigned cls=norm_class(next);
            if(!*text){if(row_n)n->has_words=false;}
            else if(!((cls&2U)&&(cls&5U))){
                bool complete=false;
                if(!norm_complete(row,row_n,raw,text,&complete)){free(text);free(seg.text);return NORM_HELD;}
                if(!complete)n->has_words=false;
                else if(!norm_append_words(n->words,&n->word_count,row,row_n)){free(text);free(seg.text);return NORM_HELD;}
            }
        }
        if(count&&(!row_n||norm_class(next)!=norm_class(quality))){
            if(!norm_regroup(pending,count,quality,seconds,chars,n)){free(text);free(seg.text);return NORM_HELD;}count=0;
        }
        if(row_n){
            if(!count)quality=next;
            if(!norm_append_words(pending,&count,row,row_n)){free(text);free(seg.text);return NORM_HELD;}
        }else if(typed==NORM_READY&&*text){
            seg.start=norm_clamp(seg.start,0,duration);seg.end=norm_clamp(seg.end,0,duration);
            size_t lo,hi,scalars,nonwhite;bool ascii;
            if(!norm_bounds(text,strlen(text),&lo,&hi,&scalars,&nonwhite,&ascii)){free(text);free(seg.text);return NORM_HELD;}
            if(seg.end>seg.start){
                if(seg.end-seg.start>seconds*2||scalars>chars*2){
                    if(!norm_fallback_split(n,&seg,text,chars)){free(text);free(seg.text);return NORM_HELD;}
                }else{
                    free(seg.text);seg.text=text;text=NULL;
                    if(!norm_push(n,&seg)){free(text);return NORM_HELD;}
                }
            }
        }free(text);free(seg.text);
    }
    if(count&&!norm_regroup(pending,count,quality,seconds,chars,n))return NORM_HELD;
    if(!norm_words(norm_get(root,"words"),duration,row,row_cap,&row_n))return NORM_HELD;
    if(!yyjson_arr_size(rows)){
        if(*top){bool complete;
            if(!norm_complete(row,row_n,norm_get(root,"words"),top,&complete))return NORM_HELD;
            n->has_words=complete;
        }else if(row_n)n->has_words=row_n==yyjson_arr_size(norm_get(root,"words"));
        if(n->has_words&&!norm_append_words(n->words,&n->word_count,row,row_n))return NORM_HELD;
    }
    if(!n->has_words)n->word_count=0;
    else if(n->word_count>1U)qsort(n->words,n->word_count,sizeof(*n->words),norm_word_cmp);
    if(!n->segment_count&&!norm_regroup(row,row_n,(norm_quality){0},seconds,chars,n))return NORM_HELD;
    if(n->segment_count>1U)qsort(n->segments,n->segment_count,sizeof(*n->segments),norm_segment_cmp);
    if(!n->segment_count&&*top){
        if(duration>seconds)return NORM_UNTIMED;
        norm_segment s={.start=0,.end=duration,.text=norm_copy(top,strlen(top))};
        if(!norm_push(n,&s))return NORM_HELD;
    }
    if(!*top){
        size_t bytes=0;for(size_t j=0;j<n->segment_count;++j){
            size_t k=strlen(n->segments[j].text);if(k>NORM_TEXT_BYTES-bytes)return NORM_HELD;bytes+=k;}
        char *p=malloc(bytes+1);if(!p)return NORM_HELD;size_t cursor=0;
        for(size_t j=0;j<n->segment_count;++j){size_t k=strlen(n->segments[j].text);memcpy(p+cursor,n->segments[j].text,k);cursor+=k;}
        p[cursor]=0;free(n->text);n->text=p;
    }return NORM_READY;
}
static norm_state norm_external(yyjson_val *root,double duration,double seconds,size_t chars,vr_remote_asr_normalized *n){
#ifdef VR_NATIVE_EXTERNAL_NORMALIZE
    size_t top=yyjson_arr_size(norm_get(root,"words")),total=0,largest=top,i,max;
    yyjson_val *item;
    yyjson_arr_foreach(norm_get(root,"segments"),i,max,item){
        size_t len=yyjson_arr_size(norm_get(item,"words"));
        if(len>NORM_WORDS-total)return NORM_HELD;
        total+=len;if(len>largest)largest=len;
    }
    if(top>NORM_WORDS)return NORM_HELD;
    size_t cap=total>top?total:top;
    n->words=calloc(cap?cap:1U,sizeof(*n->words));
    n->word_capacity=cap;
    norm_word *pending=calloc(total?total:1U,sizeof(*pending));
    norm_word *row=calloc(largest?largest:1U,sizeof(*row));
    norm_state st=!n->words||!pending||!row?NORM_HELD:
        norm_external_project(root,duration,seconds,chars,n,pending,row,largest);
    free(pending);free(row);return st;
#else
    norm_word pending[NORM_WORDS],row[NORM_WORDS];
    return norm_external_project(root,duration,seconds,chars,n,pending,row,NORM_WORDS);
#endif
}
/* B226: Rust normalize_asr, applied only after an accepted B218 receipt.
 * Preserve complete overlap: original caller supplies keep_after_ms=0.
 * The separate authority stays hard false; a future owner must bind these
 * geometry inputs to the same media generation and original window. */
static uint64_t norm_u64(double v){
    if(!(v>0.0))return 0;
    /* Rust f64 -> u64 saturating cast; 2^64 is exactly representable. */
    if(v>=0x1p64)return UINT64_MAX;
    return (uint64_t)v;
}
static uint64_t norm_sat_add(uint64_t a,uint64_t b){
    return b>UINT64_MAX-a?UINT64_MAX:a+b;
}
static void norm_drop_cues(norm_cue *cues,size_t count){
    for(size_t i=0;i<count;++i)free(cues[i].text);
    free(cues);
}
static norm_window_state norm_window_cues(vr_remote_asr_normalized *n,double duration,
        double start_at,uint64_t keep_after_ms){
    if(!n||n->state!=NORM_READY||!isfinite(duration)||!isfinite(start_at)||
       duration<=0||start_at<0||start_at>=duration||
       n->cues||n->cue_count||n->window_state!=WINDOW_NONE)return WINDOW_HELD;
    /* Original caller: offset is rounded, whole source duration truncated.
     * Bound total duration to avoid Rust midpoint addition overflow. */
    uint64_t duration_ms=norm_u64(duration*1000.0);
    uint64_t offset_ms=norm_u64(round(start_at*1000.0));
    if(duration_ms>UINT64_MAX/2||keep_after_ms>duration_ms)return WINDOW_HELD;
    size_t lo,hi,chars,nonwhite;bool ascii;
    if(!n->segment_count){
        if(!n->text||!norm_bounds(n->text,strlen(n->text),&lo,&hi,&chars,&nonwhite,&ascii))return WINDOW_HELD;
        if(hi>lo){
            n->window_error="ASR returned text without segment timestamps";
            return WINDOW_UNAVAILABLE;
        }
        return WINDOW_READY;
    }
    norm_cue *cues=calloc(n->segment_count,sizeof(*cues));if(!cues)return WINDOW_HELD;
    bool *reject=calloc(n->segment_count,sizeof(*reject));size_t count=0,accepted=0;
    if(!reject){free(cues);return WINDOW_HELD;}
    for(size_t i=0;i<n->segment_count;++i){
        const norm_segment *s=&n->segments[i];
        if(!isfinite(s->start)||!isfinite(s->end)||s->start<0.0||s->end<=s->start)continue;
        uint64_t start=norm_sat_add(offset_ms,norm_u64(round(s->start*1000.0)));
        uint64_t end=norm_sat_add(offset_ms,norm_u64(round(s->end*1000.0)));
        if(end>duration_ms)end=duration_ms;
        if(start>=end||(start+end)/2<keep_after_ms)continue;
        if(!s->text||!norm_bounds(s->text,strlen(s->text),&lo,&hi,&chars,&nonwhite,&ascii)){
            free(reject);norm_drop_cues(cues,count);return WINDOW_HELD;
        }
        if(hi<=lo)continue;
        /* Rust checks raw scalar count before trim, only for usable timings. */
        if(chars>5000U){
            free(reject);norm_drop_cues(cues,count);
            n->window_error="ASR segment exceeds safe length";
            return WINDOW_UNAVAILABLE;
        }
        char *text=norm_copy(s->text+lo,hi-lo);
        if(!text){free(reject);norm_drop_cues(cues,count);return WINDOW_HELD;}
        norm_optional confidence=s->quality.confidence;
        if(!confidence.present&&s->quality.no_speech.present)
            confidence=(norm_optional){true,1.0-s->quality.no_speech.value};
        if(confidence.present){
            if(!isfinite(confidence.value))confidence=(norm_optional){0};
            else confidence.value=round(norm_clamp(confidence.value,0,1)*10000.0)/10000.0;
        }
        /* Corresponds to raw fallback first, then correlated indicators. */
        unsigned flags=norm_class(s->quality);
        reject[count]=(flags&2U)&&(flags&5U);
        if(!reject[count])++accepted;
        cues[count++]=(norm_cue){.start_ms=start,.end_ms=end,.text=text,.secondary_text=NULL,.confidence=confidence};
    }
    if(accepted){
        size_t kept=0;
        for(size_t i=0;i<count;++i){
            if(reject[i])free(cues[i].text);
            else cues[kept++]=cues[i];
        }
        count=kept;
    }
    /* If all valid rows were rejected, retain complete original valid
     * timeline, without resurrecting invalid times or missing text. */
    free(reject);n->cues=cues;n->cue_count=count;
    return WINDOW_READY;
}
#ifndef VR_NATIVE_EXTERNAL_NORMALIZE
static bool norm_window_authority(void){return false;}
static norm_window_state norm_window_project(vr_remote_asr_normalized *n,
        const vr_remote_asr_wire_owner *o,uint64_t keep_after_ms){
    if(!norm_window_authority()||!o||!o->normalized_window_owned||
       o->audio_duration>o->source_duration-o->window_start)return WINDOW_HELD;
    return norm_window_cues(n,o->source_duration,o->window_start,keep_after_ms);
}
/* B232 retained provider VAD only. Missing local invocation result is
 * a held dependency, not a fabricated empty/failed VAD observation. */
static bool norm_timing_authority(void){return false;}
static norm_timing_state norm_timing_project(vr_remote_asr_normalized *n,
    const vr_remote_asr_wire_owner *o,vr_wire_timing_lexical lexical){
    if(!norm_timing_authority()||!n||n->window_state!=WINDOW_READY||!o||
       n->timing_state!=TIMING_NONE||n->vad_spans||n->vad_span_count)return TIMING_HELD;
    /* Exact Rust short-circuit before environment selection. */
    if(!n->cue_count)return TIMING_READY;
    if(!o->timing_config_owned)return TIMING_HELD;
    if(!o->local_inference_configured||o->cuda_asr_selected)return TIMING_READY;
    if(!yyjson_is_true(norm_get(n->timing_vad,"available")))
        return TIMING_LOCAL_REQUIRED;
    /* available=true selects the retained Value even if its spans are
     * invalid. Never fall back to local VAD in this branch. */
    if(lexical==VR_TIMING_LEXICAL_UNKNOWN)return TIMING_HELD;
    if(lexical==VR_TIMING_LEXICAL_INVALID)return TIMING_READY;
    if(lexical!=VR_TIMING_LEXICAL_UNSIGNED)return TIMING_HELD;
    uint64_t offset=norm_u64(round(o->window_start*1000.0));
    uint64_t duration=norm_u64(round(o->audio_duration*1000.0));
    vr_asr_timing_span spans[VR_ASR_TIMING_MAX_SPANS];size_t count=0;
    if(!vr_asr_timing_parse_value(n->timing_vad,offset,duration,spans,&count))
        return TIMING_READY; /* Rust None: retain raw times, no fallback. */
    if(!count)return TIMING_READY; /* Rust Some([]) */
    vr_asr_timing_span *evidence=malloc(count*sizeof(*evidence));
    vr_asr_timing_span *times=malloc(n->cue_count*sizeof(*times));
    if(!evidence||!times){free(evidence);free(times);return TIMING_HELD;}
    memcpy(evidence,spans,count*sizeof(*evidence));
    for(size_t i=0;i<n->cue_count;++i)
        times[i]=(vr_asr_timing_span){n->cues[i].start_ms,n->cues[i].end_ms};
    if(!vr_asr_timing_refine(times,n->cue_count,evidence,count,norm_sat_add(offset,duration))){
        free(times);free(evidence);return TIMING_HELD;
    }
    /* The existing core restores all original times on contradiction.
     * Accepted spans remain source evidence even on that rollback. */
    for(size_t i=0;i<n->cue_count;++i){
        n->cues[i].start_ms=times[i].start_ms;n->cues[i].end_ms=times[i].end_ms;
    }
    free(times);n->vad_spans=evidence;n->vad_span_count=count;
    return TIMING_READY;
}
#include "remote_asr_checkpoint.inc"
#include "remote_asr_cache_restore.inc"
#include "remote_asr_global.inc"
/* One-use stack receipt. Only the actual B198 confirmed branch can mint.
 * Its scope ends before returning to any caller, so no public raw Value
 * can be replayed or used to fabricate a normalized response. */
typedef struct {
    vr_remote_asr_admission *admission;
    const vr_remote_asr_wire_owner *owner;
    const yyjson_doc *doc;uint64_t sequence;
    vr_wire_timing_lexical timing_lexical;
    const atomic_bool *cancel;
    bool consumed;
} norm_receipt;
static vr_remote_asr_normalized *norm_consume(norm_receipt *r){
    if(!norm_authority()||!r||r->consumed)return NULL;
    r->consumed=true;
    vr_remote_asr_admission *a=r->admission;const vr_remote_asr_wire_owner *o=r->owner;
    if(!a||!o||!r->doc||!thread_owner(a)||!a->terminal||a->poisoned||a->running||a->locked||
       a->sequence!=r->sequence||a->wire_claimed_sequence!=r->sequence||
       !r->sequence||o->admission!=a||o->lease_owner!=a->owner||o->kind!=a->owner->kind||
       !atomic_load(&o->consumed)||!o->normalized_options_owned||!isfinite(o->audio_duration)||
       o->audio_duration<=0||o->audio_duration>65536||!isfinite(o->max_segment_seconds)||
       o->max_segment_seconds<1||o->max_segment_seconds>30||o->max_segment_chars<10||o->max_segment_chars>500)return NULL;
    vr_remote_asr_normalized *n=calloc(1,sizeof(*n));if(!n)return NULL;
    yyjson_val *root=yyjson_doc_get_root((yyjson_doc *)r->doc);
    norm_state st=NORM_HELD;
    if(o->kind==VR_REMOTE_ASR_GROQ)st=norm_groq(root,n);
    else if(o->kind==VR_REMOTE_ASR_CLOUDFLARE)st=norm_cf(root,o->audio_duration,n);
    else if(o->kind==VR_REMOTE_ASR_EXTERNAL)st=norm_external(root,o->audio_duration,o->max_segment_seconds,o->max_segment_chars,n);
    if(st!=NORM_READY){norm_free(n);n=calloc(1,sizeof(*n));if(!n)return NULL;}
    n->state=st;
    if(st==NORM_READY&&norm_window_authority())
        n->window_state=norm_window_project(n,o,0); /* exact original caller */
    if(n->window_state==WINDOW_READY&&norm_timing_authority())
        n->timing_state=norm_timing_project(n,o,r->timing_lexical);
    if(n->timing_state==TIMING_READY&&checkpoint_authority())
        n->checkpoint_state=checkpoint_write(n,a,o,r->cancel);
    return n;
}
#endif
#endif
