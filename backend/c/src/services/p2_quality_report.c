#include "videoroll/p2_quality_report.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#define INPUT_MAX (4U*1024U*1024U)
#define NODE_MAX 200000U
#define ROW_MAX 512U
#define TEXT_MAX 8192U
#define TOTAL_TEXT_MAX 65536U
#define ISSUE_MAX 30U
typedef struct {const char *s;size_t n;} span;
typedef struct {span *v;size_t n,cap;} words;
typedef struct {uint64_t start,end;size_t han;words reference;} cue_value;
typedef struct {double start,end;span source,target;size_t han;} segment_value;
typedef struct {yyjson_mut_doc *doc;yyjson_mut_val *rows;size_t count;} issue_list;
typedef struct {uint64_t magnitude,denominator;bool negative,decimal;} numeric_value;
static int fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);
    return status;
}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool eq(span s,const char *b){size_t n=strlen(b);return s.s&&s.n==n&&!memcmp(s.s,b,n);}
static yyjson_val *last(yyjson_val *obj,const char *name){
    yyjson_val *key,*v,*out=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,key,v){if(eq(string(key),name))out=v;}}
    return out;
}
static bool digit(unsigned char c){return c>='0'&&c<='9';}
static bool read_number(yyjson_val *v,numeric_value *out){
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0U,digits=0U,fraction=0U;
    numeric_value x={.denominator=1U};if(!s||!n)return false;
    if(s[i]=='-'){x.negative=true;++i;}
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!x.decimal&&digits){x.decimal=true;continue;}
        if(!digit(c))return false;
        unsigned int d=(unsigned int)(c-'0');if(x.magnitude>(UINT64_MAX-d)/10U||++digits>20U)return false;
        x.magnitude=x.magnitude*10U+d;
        if(x.decimal){if(++fraction>15U)return false;x.denominator*=10U;}
    }
    if(!digits||(x.decimal&&(digits>15U||!fraction))||(!x.decimal&&x.negative&&x.magnitude>UINT64_C(9223372036854775808)))return false;
    if(out)*out=x;
    return true;
}
static bool qualify(yyjson_val *v,unsigned int depth,size_t *count){
    if(++*count>NODE_MAX)return false;
    if(yyjson_is_raw(v))return read_number(v,NULL);
    if(!yyjson_is_obj(v)&&!yyjson_is_arr(v))return true;
    if(depth>=127U)return false;
    yyjson_val *key,*item;size_t i,n;
    if(yyjson_is_arr(v)){yyjson_arr_foreach(v,i,n,item){if(!qualify(item,depth+1U,count))return false;}}
    else{yyjson_obj_foreach(v,i,n,key,item){if(!qualify(item,depth+1U,count))return false;}}
    return true;
}
static bool uint_value(yyjson_val *v,uint64_t *out){
    numeric_value x;if(!read_number(v,&x)||x.negative||x.decimal)return false;
    *out=x.magnitude;return true;
}
static bool real_value(yyjson_val *v,double *out){
    numeric_value x;if(!read_number(v,&x))return false;
    double d=(double)x.magnitude/(double)x.denominator;*out=x.negative?-d:d;return true;
}
static double row_time(yyjson_val *v){double x;return (real_value(v,&x)?x:-1.0)*1000.0;}
static bool optional(yyjson_val *v){return !v||yyjson_is_null(v);}
static bool white(UChar32 c){
    return (c>=9&&c<=13)||c==0x20||c==0x85||c==0xa0||c==0x1680||
           (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static bool nonblank(span s){
    for(int32_t i=0;i<(int32_t)s.n;){
        UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);
        if(!white(c))return true;
    }
    return false;
}
static size_t han(span s){
    size_t n=0U;
    for(int32_t i=0;i<(int32_t)s.n;){
        UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);
        if(c>=0x3400&&c<=0x9fff)++n;
    }
    return n;
}
static bool text_budget(span s,size_t *total){
    if(s.n>TEXT_MAX||s.n>TOTAL_TEXT_MAX-*total)return false;
    *total+=s.n;return true;
}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static bool ascii_alnum(unsigned char c){
    return digit(c)||(c>='A'&&c<='Z')||(c>='a'&&c<='z');
}
static int compare_word(const void *left,const void *right){
    const span *a=left,*b=right;size_t n=a->n<b->n?a->n:b->n;
    for(size_t i=0U;i<n;++i){
        unsigned char x=lower((unsigned char)a->s[i]),y=lower((unsigned char)b->s[i]);
        if(x!=y)return x<y?-1:1;
    }
    return a->n<b->n?-1:a->n>b->n?1:0;
}
static bool append_word(words *w,span s){
    if(w->n==w->cap){
        size_t cap=w->cap?w->cap*2U:8U;
        if(cap>TEXT_MAX)cap=TEXT_MAX;
        if(cap==w->n)return false;
        span *p=realloc(w->v,cap*sizeof(*p));if(!p)return false;
        w->v=p;w->cap=cap;
    }
    w->v[w->n++]=s;return true;
}
static bool extract_words(span s,words *w){
    size_t i=0U;
    while(i<s.n){
        if(!ascii_alnum((unsigned char)s.s[i])){++i;continue;}
        size_t begin=i;
        do{++i;}while(i<s.n&&ascii_alnum((unsigned char)s.s[i]));
        if(i-begin>2U&&!append_word(w,(span){s.s+begin,i-begin}))return false;
    }
    return true;
}
static bool next_line(span text,size_t *pos,span *line){
    if(*pos>=text.n)return false;
    size_t begin=*pos,end=begin;
    while(end<text.n&&text.s[end]!='\n')++end;
    *pos=end<text.n?end+1U:end;
    size_t n=end-begin;
    if(end<text.n&&n&&text.s[end-1U]=='\r')--n;
    *line=(span){text.s+begin,n};return true;
}
static bool reference_words(span s,words *w){
    size_t pos=0U;span line;
    while(next_line(s,&pos,&line)){
        if(!han(line)&&!extract_words(line,w))return false;
    }
    return true;
}
static bool word_present(const words *sorted,span w){
    return sorted->n&&bsearch(&w,sorted->v,sorted->n,sizeof(*sorted->v),compare_word)!=NULL;
}
static double rmin(double a,double b){return a<b?a:b;}
static double rmax(double a,double b){return a>b?a:b;}
static double overlap_ms(double start,double end,const cue_value *cue){
    return rmax(rmin(end,(double)cue->end)-rmax(start,(double)cue->start),0.0);
}
static double cue_duration(const cue_value *cue){
    uint64_t n=cue->end-cue->start;return (double)(n?n:1U);
}
static double clamp01(double x){return x<0.0?0.0:x>1.0?1.0:x;}
/* Count all issues in original order, allocate only the first 30. */
static bool begin_issue(issue_list *is,const char *reason,yyjson_mut_val **out){
    *out=NULL;
    if(is->count++>=ISSUE_MAX)return true;
    yyjson_mut_val *o=yyjson_mut_obj(is->doc);
    if(!o||!yyjson_mut_obj_add_strcpy(is->doc,o,"reason",reason)||
       !yyjson_mut_arr_append(is->rows,o))return false;
    *out=o;return true;
}
static bool issue_invalid(issue_list *is,double start){
    yyjson_mut_val *o;
    return begin_issue(is,"invalid_transcript",&o)&&(!o||yyjson_mut_obj_add_real(is->doc,o,"start_ms",start));
}
static bool issue_short(issue_list *is,double start,double expected,size_t translated){
    yyjson_mut_val *o;
    return begin_issue(is,"short_translation",&o)&&(!o||
      (yyjson_mut_obj_add_real(is->doc,o,"start_ms",start)&&yyjson_mut_obj_add_real(is->doc,o,"reference_chars",round(expected))&&
       yyjson_mut_obj_add_uint(is->doc,o,"translated_chars",translated)));
}
static bool issue_mismatch(issue_list *is,double start,size_t hits,size_t reference){
    yyjson_mut_val *o;
    return begin_issue(is,"source_transcript_mismatch",&o)&&(!o||
      (yyjson_mut_obj_add_real(is->doc,o,"start_ms",start)&&yyjson_mut_obj_add_uint(is->doc,o,"matched_words",hits)&&
       yyjson_mut_obj_add_uint(is->doc,o,"reference_words",reference)));
}
static bool issue_uncovered(issue_list *is,uint64_t start){
    yyjson_mut_val *o;
    return begin_issue(is,"uncovered_subtitle_cue",&o)&&(!o||yyjson_mut_obj_add_uint(is->doc,o,"start_ms",start));
}
static int report(yyjson_val *root,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    yyjson_val *rows=last(root,"rows"),*cues=last(root,"cues"),*v;
    size_t nc=yyjson_arr_size(cues),ns=yyjson_arr_size(rows),i,n,total=0U;
    if(!yyjson_is_arr(cues)||nc>ROW_MAX||ns>ROW_MAX)return fail(e,503,"synthetic quality rows outside qualified bounds");
    cue_value *cv=calloc(nc?nc:1U,sizeof(*cv));
    segment_value *sv=calloc(ns?ns:1U,sizeof(*sv));
    if(!cv||!sv){free(cv);free(sv);return fail(e,500,"unable to allocate synthetic quality rows");}
    int status=200;
    yyjson_arr_foreach(cues,i,n,v){
        span text=string(last(v,"text"));
        yyjson_val *secondary=last(v,"secondary_text"),*confidence=last(v,"confidence");
        double ignored;
        if(!yyjson_is_obj(v)||!text.s||
           !uint_value(last(v,"start_ms"),&cv[i].start)||!uint_value(last(v,"end_ms"),&cv[i].end)||
           cv[i].end<cv[i].start||!text_budget(text,&total)||
           (!optional(secondary)&&!yyjson_is_str(secondary))||(!optional(confidence)&&!real_value(confidence,&ignored))){
            status=503;goto done;
        }
        cv[i].han=han(text);
        if(!reference_words(text,&cv[i].reference)){status=500;goto done;}
    }
    if(!yyjson_is_arr(rows)||!ns){
        *body=yyjson_mut_obj(d);
        if(!*body||!yyjson_mut_obj_add_strcpy(d,*body,"status","needs_review")||
           !yyjson_mut_obj_add_strcpy(d,*body,"reason","missing_segment_transcripts"))status=500;
        goto done;
    }
    yyjson_arr_foreach(rows,i,n,v){
        segment_value *s=&sv[i];
        s->start=row_time(last(v,"start"));s->end=row_time(last(v,"end"));
        s->source=string(last(v,"src"));s->target=string(last(v,"text"));
        if(!text_budget(s->source,&total)||!text_budget(s->target,&total)||!isfinite(s->start)||!isfinite(s->end)){
            status=503;goto done;
        }
        s->han=han(s->target);
    }
    issue_list is={.doc=d,.rows=yyjson_mut_arr(d)};
    if(!is.rows){status=500;goto done;}
    size_t target_chars=0U,ref_chars=0U;double covered=0.0;
    for(i=0U;i<ns;++i){
        const segment_value *s=&sv[i];
        if(s->start<0.0||s->end<=s->start||!nonblank(s->source)||!nonblank(s->target)){
            if(!issue_invalid(&is,s->start)){status=500;goto done;}
            continue;
        }
        target_chars+=s->han;
        words observed={0};
        if(!extract_words(s->source,&observed)){free(observed.v);status=500;goto done;}
        if(observed.n>1U)qsort(observed.v,observed.n,sizeof(*observed.v),compare_word);
        double expected=0.0;
        size_t reference=0U,hits=0U;
        for(size_t j=0U;j<nc;++j){
            const cue_value *c=&cv[j];
            double overlap=overlap_ms(s->start,s->end,c),duration=cue_duration(c);
            if(overlap>0.0){
                expected+=(double)c->han*overlap/duration;
                if(overlap/duration>=0.75){
                    reference+=c->reference.n;
                    for(size_t k=0U;k<c->reference.n;++k)
                        if(word_present(&observed,c->reference.v[k]))++hits;
                }
            }
        }
        bool ok=true;
        if(expected>=14.0&&(double)s->han<expected*0.5)ok=issue_short(&is,s->start,expected,s->han);
        if(ok&&reference>=8U&&observed.n>=3U&&(double)hits<(double)reference*0.45)
            ok=issue_mismatch(&is,s->start,hits,reference);
        free(observed.v);
        if(!ok){status=500;goto done;}
    }
    for(i=0U;i<nc;++i){
        const cue_value *c=&cv[i];
        ref_chars+=c->han;
        double overlap=0.0;
        /* Original coverage pass includes invalid transcript rows. */
        for(size_t j=0U;j<ns;++j)overlap+=overlap_ms(sv[j].start,sv[j].end,c);
        double ratio=clamp01(overlap/cue_duration(c));
        covered+=(double)c->han*ratio;
        if(c->han>=8U&&ratio<0.4&&!issue_uncovered(&is,c->start)){status=500;goto done;}
    }
    double coverage=ref_chars?covered/(double)ref_chars:0.0;
    if(!ref_chars||coverage<0.85||(double)target_chars<(double)ref_chars*0.55){
        yyjson_mut_val *ignored;
        if(!begin_issue(&is,"insufficient_global_coverage",&ignored)){status=500;goto done;}
    }
    *body=yyjson_mut_obj(d);
    if(!*body||!yyjson_mut_obj_add_strcpy(d,*body,"status",is.count?"needs_review":"passed")||
       !yyjson_mut_obj_add_strcpy(d,*body,"method","timeline_lexical_v1")||
       !yyjson_mut_obj_add_val(d,*body,"issues",is.rows)||!yyjson_mut_obj_add_uint(d,*body,"issue_count",is.count)||
       !yyjson_mut_obj_add_uint(d,*body,"reference_chars",ref_chars)||!yyjson_mut_obj_add_uint(d,*body,"translated_chars",target_chars)||
       !yyjson_mut_obj_add_real(d,*body,"coverage",coverage))status=500;
done:
    for(i=0U;i<nc;++i)free(cv[i].reference.v);
    free(cv);free(sv);
    if(status==503)return fail(e,503,"synthetic quality cue/text outside qualified bounds");
    if(status==500)return fail(e,500,"unable to allocate synthetic quality report");
    return status;
}
int vr_p2_quality_report(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic quality input outside qualified bounds");
    yyjson_doc *input=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!input)return fail(error,400,"synthetic quality JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(input);size_t count=0U;
    int status=503;yyjson_mut_doc *out=NULL;yyjson_mut_val *body=NULL;
    if(!qualify(root,0U,&count)){status=fail(error,503,"synthetic quality Value outside qualified bounds");goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out){status=fail(error,500,"unable to allocate synthetic quality report");goto done;}
    status=report(root,out,&body,error);if(status!=200)goto done;
    yyjson_mut_doc_set_root(out,body);
    *response=yyjson_mut_write(out,0U,NULL);
    if(!*response){status=fail(error,500,"unable to encode synthetic quality report");goto done;}
    vr_error_clear(error);
done:
    yyjson_mut_doc_free(out);yyjson_doc_free(input);return status;
}
