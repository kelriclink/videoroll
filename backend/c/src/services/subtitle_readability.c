#include "videoroll/subtitle_readability.h"
#include "readability_unicode_table.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#define INPUT_MAX (8U*1024U*1024U)
#define OUTPUT_MAX (32U*1024U*1024U)
#define MAX_NODES 1000000U
#define MAX_INPUT_CUES 10000U
#define MAX_OUTPUT_CUES 100000U
#define MAX_TEXT 65536U
#define WORK_MAX 50000000U
typedef struct {const char *s;size_t n;} span;
typedef struct {char *s;size_t n,cap;} buffer;
typedef struct {size_t remaining;int status;} work;
typedef struct {uint64_t magnitude,denominator;bool negative,decimal;} number;
typedef struct {
    uint64_t start,end;span text,secondary;char *owned,*aux_owned;
    size_t ordinal;bool has_confidence;double confidence;
} cue;
typedef struct {double max_width,target_cps,min_display,max_extension;} profile;
typedef struct {size_t input,output,wrapped,split,extended;double before,after;} stats;
typedef struct {span raw;size_t n,*offsets;UChar32 *chars;double *widths;} text_index;
typedef struct {span *v;size_t n,cap;} pieces;
static int fail(vr_error *e,int status,const char *detail){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);return status;
}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool same(span a,span b){return a.n==b.n&&(a.s==NULL)==(b.s==NULL)&&(!a.n||!memcmp(a.s,b.s,a.n));}
static bool eq(span s,const char *b){size_t n=strlen(b);return s.s&&s.n==n&&!memcmp(s.s,b,n);}
static yyjson_val *last(yyjson_val *obj,const char *name){
    yyjson_val *key,*v,*r=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,key,v)if(eq(string(key),name))r=v;}
    return r;
}
static bool read_number(yyjson_val *v,number *out){
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0U,digits=0U,fraction=0U;
    number x={.denominator=1U};if(!s||!n)return false;
    if(s[i]=='-'){x.negative=true;++i;}
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!x.decimal&&digits){x.decimal=true;continue;}
        if(c<'0'||c>'9')return false;
        unsigned int d=(unsigned int)(c-'0');if(x.magnitude>(UINT64_MAX-d)/10U||++digits>20U)return false;
        x.magnitude=x.magnitude*10U+d;if(x.decimal){if(++fraction>15U)return false;x.denominator*=10U;}
    }
    if(!digits||(x.decimal&&(digits>15U||!fraction))||(!x.decimal&&x.negative&&x.magnitude>UINT64_C(9223372036854775808)))return false;
    if(out)*out=x;
    return true;
}
static bool qualify(yyjson_val *v,unsigned int depth,size_t *nodes){
    if(++*nodes>MAX_NODES)return false;
    if(yyjson_is_raw(v))return read_number(v,NULL);
    if(!yyjson_is_obj(v)&&!yyjson_is_arr(v))return true;
    if(depth>=127U)return false;
    yyjson_val *key,*item;size_t i,n;
    if(yyjson_is_obj(v)){yyjson_obj_foreach(v,i,n,key,item){if(!qualify(item,depth+1U,nodes))return false;}}
    else{yyjson_arr_foreach(v,i,n,item){if(!qualify(item,depth+1U,nodes))return false;}}
    return true;
}
static bool u64(yyjson_val *v,uint64_t *out){number x;if(!read_number(v,&x)||x.negative||x.decimal)return false;*out=x.magnitude;return true;}
static bool real(yyjson_val *v,double *out){
    number x;if(!read_number(v,&x))return false;
    double d=(double)x.magnitude/(double)x.denominator;*out=x.negative?-d:d;return true;
}
static bool optional(yyjson_val *v){return !v||yyjson_is_null(v);}
static bool typed_cue(yyjson_val *row,cue *c){
    if(!yyjson_is_obj(row)||!u64(last(row,"start_ms"),&c->start)||!u64(last(row,"end_ms"),&c->end))return false;
    yyjson_val *s=last(row,"secondary_text"),*conf=last(row,"confidence");
    c->text=string(last(row,"text"));c->secondary=string(s);c->has_confidence=!optional(conf);
    return c->text.s&&(optional(s)||c->secondary.s)&&(!c->has_confidence||real(conf,&c->confidence));
}
static uint64_t min64(uint64_t a,uint64_t b){return a<b?a:b;}
static uint64_t max64(uint64_t a,uint64_t b){return a>b?a:b;}
static uint64_t add64(uint64_t a,uint64_t b){return a>UINT64_MAX-b?UINT64_MAX:a+b;}
static uint64_t sub64(uint64_t a,uint64_t b){return a<b?0U:a-b;}
static uint64_t round_u64(double x){
    double r=round(x);return r<=0.0?0U:r>=18446744073709551616.0?UINT64_MAX:(uint64_t)r;
}
static double round2(double x){return round(x*100.0)/100.0;}
static bool charge(work *w,size_t n){
    if(w->status!=200||n>w->remaining){if(w->status==200)w->status=503;return false;}
    w->remaining-=n;return true;
}
static bool white(UChar32 c){
    return (c>=9&&c<=13)||c==0x20||c==0x85||c==0xa0||c==0x1680||
      (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static bool in_ranges(UChar32 c,const uint32_t ranges[][2],size_t n){
    size_t lo=0U,hi=n;uint32_t cp=(uint32_t)c;
    while(lo<hi){size_t m=lo+(hi-lo)/2U;if(ranges[m][1]<cp)lo=m+1U;else hi=m;}
    return lo<n&&ranges[lo][0]<=cp;
}
static unsigned int width100(UChar32 c){
    if(white(c))return 28U;
    if(in_ranges(c,WIDE,sizeof(WIDE)/sizeof(WIDE[0])))return 90U;
    if(c<=0x7f){
        if(c&&strchr("ilI.,'`!|:;",(int)c))return 30U;
        if(c&&strchr("MW@#%&",(int)c))return 84U;
        return 56U;
    }
    return in_ranges(c,PUNCT,sizeof(PUNCT)/sizeof(PUNCT[0]))?42U:68U;
}
static double width(UChar32 c){
    switch(width100(c)){
        case 28U:return 0.28;case 90U:return 0.9;case 30U:return 0.3;case 84U:return 0.84;
        case 56U:return 0.56;case 42U:return 0.42;default:return 0.68;
    }
}
static double text_width(span s){
    double total=0.0;
    for(int32_t i=0;i<(int32_t)s.n;){UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);total+=width(c);}
    return total;
}
static size_t reading(span s){
    size_t n=0U;for(int32_t i=0;i<(int32_t)s.n;){UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);if(!white(c))++n;}
    return n;
}
static double cps(span s,uint64_t start,uint64_t end){
    return (double)reading(s)/fmax((double)sub64(end,start)/1000.0,0.25);
}
static bool append(buffer *b,const char *s,size_t n,work *w){
    if(n>MAX_TEXT-b->n||!charge(w,n)){if(w->status==200)w->status=503;return false;}
    size_t need=b->n+n;
    if(need>b->cap){size_t cap=b->cap?b->cap:64U;while(cap<need)cap*=2U;
        char *p=realloc(b->s,cap);if(!p){w->status=500;return false;}b->s=p;b->cap=cap;}
    if(n)memcpy(b->s+b->n,s,n);
    b->n=need;return true;
}
static bool clean(span s,buffer *out,work *w){
    if(s.n>MAX_TEXT||!charge(w,s.n)){if(w->status==200)w->status=503;return false;}
    bool pending=false;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);
        if(white(c)){if(out->n)pending=true;continue;}
        if(pending&&!append(out," ",1U,w))return false;
        pending=false;if(!append(out,s.s+at,(size_t)(i-at),w))return false;
    }
    return true;
}
/* Language qualification excludes non-ASCII non-whitespace case mappings;
 * prefix comparison is exact after Rust Unicode trim in this domain. */
static bool language(span raw,bool *cjk){
    if(!raw.s||raw.n>1024U)return false;
    unsigned char first[2]={0};size_t count=0U;bool began=false;
    for(int32_t i=0;i<(int32_t)raw.n;){
        UChar32 c;U8_NEXT((const uint8_t*)raw.s,i,(int32_t)raw.n,c);
        if(c>0x7f&&!white(c))return false;
        if(!began&&white(c))continue;
        began=true;
        if(count<2U){if(c>0x7f)first[count++]=0;else{
            if(c>='A'&&c<='Z')c+='a'-'A';
            first[count++]=(unsigned char)c;
        }}
    }
    *cjk=(first[0]=='z'&&first[1]=='h')||(first[0]=='j'&&first[1]=='a')||(first[0]=='k'&&first[1]=='o');
    return true;
}
static int doubles_cmp(const void *aa,const void *bb){double a=*(const double*)aa,b=*(const double*)bb;return a==b?0:a<b?-1:1;}
static bool derive_profile(const cue *cues,size_t n,bool cjk,profile *p,work *w){
    double base=cjk?18.0:17.0;double *values=malloc((n?n:1U)*sizeof(*values));
    if(!values){w->status=500;return false;}
    size_t positive=0U,short_count=0U;
    for(size_t i=0;i<n;++i){
        if(cues[i].text.n>MAX_TEXT||!charge(w,cues[i].text.n)){if(w->status==200)w->status=503;free(values);return false;}
        if(cues[i].end>cues[i].start)values[positive++]=cps(cues[i].text,cues[i].start,cues[i].end);
        if(sub64(cues[i].end,cues[i].start)<800U)++short_count;
    }
    qsort(values,positive,sizeof(*values),doubles_cmp);
    double median=positive?values[positive/2U]:base;free(values);
    double target=median>base*1.35?fmin(base+2.0,20.0):median<base*0.65?fmax(base-1.5,14.0):base;
    *p=(profile){cjk?23.0:28.0,target,(double)short_count>0.2*(double)n?1.0:0.9,0.75};return true;
}
static yyjson_mut_val *project_profile(yyjson_mut_doc *d,profile p){
    yyjson_mut_val *v=yyjson_mut_obj(d);
    if(!v||!yyjson_mut_obj_add_real(d,v,"max_line_units",p.max_width)||
       !yyjson_mut_obj_add_real(d,v,"target_cps",p.target_cps)||
       !yyjson_mut_obj_add_real(d,v,"min_display_seconds",p.min_display)||
       !yyjson_mut_obj_add_real(d,v,"max_gap_extension_seconds",p.max_extension))return NULL;
    return v;
}
static double punctuation(UChar32 c){
    if((c>0&&c<=0x7f&&strchr(".!?",(int)c))||c==0x3002||c==0xff01||c==0xff1f)return 100.0;
    if((c>0&&c<=0x7f&&strchr(",;:",(int)c))||c==0xff0c||c==0x3001||c==0xff1b||c==0xff1a)return 55.0;
    return white(c)?22.0:0.0;
}
static void index_free(text_index *t){free(t->offsets);free(t->chars);free(t->widths);*t=(text_index){0};}
static bool index_make(span s,text_index *t,work *w){
    if(!charge(w,s.n))return false;
    t->raw=s;t->offsets=malloc((s.n+1U)*sizeof(*t->offsets));
    t->chars=malloc((s.n?s.n:1U)*sizeof(*t->chars));t->widths=malloc((s.n+1U)*sizeof(*t->widths));
    if(!t->offsets||!t->chars||!t->widths){w->status=500;index_free(t);return false;}
    t->widths[0]=0.0;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);
        size_t n=t->n;t->offsets[n]=(size_t)at;t->chars[n]=c;t->widths[n+1U]=t->widths[n]+width(c);++t->n;
    }
    t->offsets[t->n]=s.n;return true;
}
static double tw(const text_index *t,size_t a,size_t b){return t->widths[b]-t->widths[a];}
static double left_width(const text_index *t,size_t a,size_t b){return tw(t,a,b>a&&white(t->chars[b-1U])?b-1U:b);}
static double right_width(const text_index *t,size_t a,size_t b){return tw(t,a<b&&white(t->chars[a])?a+1U:a,b);}
static span piece(const text_index *t,size_t a,size_t b){
    /* Text is already cleaned, so all remaining whitespace is ASCII
     * single spaces. Trim precisely at scalar boundaries. */
    while(a<b&&white(t->chars[a]))++a;
    while(b>a&&white(t->chars[b-1U]))--b;
    return (span){t->raw.s+t->offsets[a],t->offsets[b]-t->offsets[a]};
}
static bool better(bool have,double best,size_t pos,double score,size_t b){
    return !have||score>best+1e-8||(fabs(score-best)<=1e-8&&b>pos);
}
static bool push_piece(pieces *p,span s,work *w){
    if(p->n>=MAX_OUTPUT_CUES){w->status=503;return false;}
    if(p->n==p->cap){size_t cap=p->cap?p->cap*2U:8U;span *v=realloc(p->v,cap*sizeof(*v));
        if(!v){w->status=500;return false;}p->v=v;p->cap=cap;}
    p->v[p->n++]=s;return true;
}
static bool split(span s,double max,pieces *out,work *w){
    text_index t={0};bool ok=false;if(!index_make(s,&t,w))return false;
    size_t a=0U,n=t.n;
    while(a<n&&tw(&t,a,n)>max){
        bool have=false;double best=0.0;size_t pos=0U,hard=a+1U;
        for(size_t b=a+1U;b<n;++b){
            if(!charge(w,1U))goto done;
            double v=left_width(&t,a,b);
            if(v>max*1.08+0.28)break;
            if(tw(&t,a,b)<=max)hard=b;
            double p=punctuation(t.chars[b-1U]);
            if(p>0.0&&v>0.0&&v<=max*1.08){
                double score=p+fmax(30.0-fabs(max*0.9-v)*2.0,0.0);
                if(better(have,best,pos,score,b)){have=true;best=score;pos=b;}
            }
        }
        size_t b=have?pos:hard;
        if(b>=n||!piece(&t,a,b).n||!piece(&t,b,n).n)break;
        if(!push_piece(out,piece(&t,a,b),w))goto done;
        a=b;while(a<n&&white(t.chars[a]))++a;
    }
    if(a<n&&!push_piece(out,piece(&t,a,n),w))goto done;
    ok=true;
done:index_free(&t);return ok;
}
static size_t absdiff(size_t a,size_t b){return a>b?a-b:b-a;}
static bool wrap(span s,double max,buffer *out,work *w){
    text_index t={0};bool ok=false;if(!index_make(s,&t,w))return false;
    size_t n=t.n;double total=tw(&t,0U,n);
    if(n<=1U||total<=max){ok=append(out,s.s,s.n,w);goto done;}
    bool have=false;double best=0.0;size_t pos=0U;
    for(size_t b=1U;b<n;++b){
        if(!charge(w,1U))goto done;
        double p=punctuation(t.chars[b-1U]);if(p==0.0)continue;
        double l=left_width(&t,0U,b),r=right_width(&t,b,n);
        if(l<=0.0||r<=0.0||fmax(l,r)>max*1.15)continue;
        double score=p-fabs(l-r)*2.2;
        if(better(have,best,pos,score,b)){have=true;best=score;pos=b;}
    }
    size_t b=pos;
    if(!have){
        size_t lo=0U,hi=n+1U;
        while(lo<hi){size_t m=lo+(hi-lo)/2U;if(t.widths[m]<total/2.0)lo=m+1U;else hi=m;}
        size_t mid=lo<1U?1U:lo>n-1U?n-1U:lo, dist=SIZE_MAX,window=n/8U>3U?n/8U:3U;b=mid;
        for(size_t k=1U;k<n;++k){
            if(!charge(w,1U))goto done;
            size_t d=absdiff(k,mid);
            if(punctuation(t.chars[k-1U])>0.0&&d<=window&&d<dist){dist=d;b=k;}
        }
    }
    span l=piece(&t,0U,b),r=piece(&t,b,n);
    if(!l.n||!r.n)ok=append(out,s.s,s.n,w);
    else ok=append(out,l.s,l.n,w)&&append(out,"\n",1U,w)&&append(out,r.s,r.n,w);
done:index_free(&t);return ok;
}
static int times_cmp(const void *aa,const void *bb){
    const cue *a=aa,*b=bb;
    if(a->start!=b->start)return a->start<b->start?-1:1;
    if(a->end!=b->end)return a->end<b->end?-1:1;
    return a->ordinal==b->ordinal?0:a->ordinal<b->ordinal?-1:1;
}
static yyjson_mut_val *project_stats(yyjson_mut_doc *d,stats s){
    yyjson_mut_val *v=yyjson_mut_obj(d);
    if(!v||!yyjson_mut_obj_add_uint(d,v,"input_segments",s.input)||
       !yyjson_mut_obj_add_uint(d,v,"output_segments",s.output)||
       !yyjson_mut_obj_add_uint(d,v,"wrapped_segments",s.wrapped)||
       !yyjson_mut_obj_add_uint(d,v,"split_segments",s.split)||
       !yyjson_mut_obj_add_uint(d,v,"extended_segments",s.extended)||
       !yyjson_mut_obj_add_real(d,v,"max_cps_before",s.before)||
       !yyjson_mut_obj_add_real(d,v,"max_cps_after",s.after))return NULL;
    return v;
}
static yyjson_mut_val *display_cue(yyjson_mut_doc *d,const cue *c,uint64_t start,uint64_t end,span text,span sec){
    yyjson_mut_val *v=yyjson_mut_obj(d);
    if(!v||!yyjson_mut_obj_add_uint(d,v,"start_ms",start)||!yyjson_mut_obj_add_uint(d,v,"end_ms",end)||
       !yyjson_mut_obj_add_strncpy(d,v,"text",text.s,text.n))return NULL;
    if(sec.s){if(!yyjson_mut_obj_add_strncpy(d,v,"secondary_text",sec.s,sec.n))return NULL;}
    else if(!yyjson_mut_obj_add_null(d,v,"secondary_text"))return NULL;
    if(c->has_confidence&&!yyjson_mut_obj_add_real(d,v,"confidence",c->confidence))return NULL;
    return v;
}
static int validate_raw(const cue *cues,size_t n,vr_error *e){
    for(size_t i=0;i<n;++i){
        if(cues[i].start>=cues[i].end){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid timing for cue %zu",i);return 400;}
        if(cues[i].text.n>20000U){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"cue %zu too long",i);return 400;}
    }
    return 200;
}
static int optimize(cue *cues,size_t n,bool bilingual,profile p,yyjson_mut_doc *d,
                    yyjson_mut_val **body,work *w,vr_error *e){
    int status=validate_raw(cues,n,e);if(status!=200)return status;
    /* Keep original typed rows immutable; sort a display-only copy
     * after clean/drop, with ordinal as stable sort tie. */
    size_t count=0U;cue *source=calloc(n?n:1U,sizeof(*source));
    if(!source)return fail(e,500,"unable to allocate readable source");
    stats st={0};size_t budget=2048U;int deferred=0;size_t deferred_idx=0U;
    yyjson_mut_val *arr=yyjson_mut_arr(d);
    if(!arr){status=500;goto done;}
    for(size_t i=0;i<n;++i){
        buffer text={0},sec={0};
        if(!clean(cues[i].text,&text,w)){free(text.s);status=w->status;goto done;}
        if(!text.n){free(text.s);continue;}
        if(cues[i].secondary.s&&!clean(cues[i].secondary,&sec,w)){
            free(text.s);free(sec.s);status=w->status;goto done;
        }
        cue c=cues[i];c.owned=text.s;c.aux_owned=sec.s;c.text=(span){text.s,text.n};
        c.secondary=sec.n?(span){sec.s,sec.n}:(span){NULL,0U};source[count++]=c;
    }
    qsort(source,count,sizeof(*source),times_cmp);st.input=count;
    for(size_t i=0;i<count;++i)st.before=fmax(st.before,cps(source[i].text,source[i].start,source[i].end));
    st.before=round2(st.before);
    for(size_t i=0;i+1U<count;++i){
        cue *c=&source[i];uint64_t next=source[i+1U].start;
        uint64_t desired=round_u64(fmax(p.min_display,(double)reading(c->text)/fmax(p.target_cps,1.0))*1000.0);
        uint64_t end=min64(min64(max64(c->end,sub64(next,50U)),add64(c->end,round_u64(p.max_extension*1000.0))),add64(c->start,desired));
        if(end>add64(c->end,10U)){c->end=end;++st.extended;}
    }
    for(size_t i=0;i<count;++i){
        cue *c=&source[i];pieces parts={0};double *weights=NULL;
        bool ok=(bilingual||c->secondary.s)?push_piece(&parts,c->text,w):split(c->text,p.max_width*2.0,&parts,w);
        if(!ok){free(parts.v);status=w->status;goto done;}
        uint64_t dur=c->end-c->start;
        if(parts.n<=1U||dur/(uint64_t)parts.n<550U){
            parts.n=0U;if(!push_piece(&parts,c->text,w)){free(parts.v);status=w->status;goto done;}
        }
        if(parts.n>1U)++st.split;
        weights=malloc(parts.n*sizeof(*weights));
        if(!weights){free(parts.v);status=500;goto done;}
        double total=0.0;
        for(size_t j=0;j<parts.n;++j){weights[j]=fmax(text_width(parts.v[j]),1.0);total+=weights[j];}
        double used=0.0;uint64_t cursor=c->start;bool changed=false;
        for(size_t j=0;j<parts.n;++j){
            used+=weights[j];uint64_t end=c->end;
            if(j+1U<parts.n){
                uint64_t low=cursor-c->start+1U,high=dur-(uint64_t)(parts.n-j-1U);
                uint64_t offset=min64(max64(round_u64((double)dur*used/total),low),high);
                end=c->start+offset;
            }
            buffer text={0},aux={0};ok=wrap(parts.v[j],p.max_width,&text,w);
            if(ok&&c->secondary.s)ok=wrap(c->secondary,p.max_width/0.68,&aux,w);
            span t={text.s,text.n},s=c->secondary.s?(span){aux.s,aux.n}:(span){NULL,0U};
            if(!ok){free(text.s);free(aux.s);status=w->status;break;}
            changed=changed||!same(t,c->text)||!same(s,c->secondary);
            if(st.output>=MAX_OUTPUT_CUES||budget>OUTPUT_MAX-160U||t.n>(OUTPUT_MAX-budget-160U)/6U){
                free(text.s);free(aux.s);status=503;ok=false;break;
            }
            budget+=160U+t.n*6U;
            if(s.n>(OUTPUT_MAX-budget)/6U){free(text.s);free(aux.s);status=503;ok=false;break;}
            budget+=s.n*6U;
            yyjson_mut_val *v=display_cue(d,c,cursor,end,t,s);
            if(!v||!yyjson_mut_arr_add_val(arr,v)){free(text.s);free(aux.s);status=500;ok=false;break;}
            /* Rust validates all output after expansion. Preserve the first
             * timing/primary length error, report only after generation. */
            if(!deferred&&(cursor>=end||t.n>20000U)){deferred=cursor>=end?1:2;deferred_idx=st.output;}
            st.after=fmax(st.after,cps(t,cursor,end));++st.output;cursor=end;
            free(text.s);free(aux.s);
        }
        free(weights);free(parts.v);
        if(!ok)goto done;
        if(changed)++st.wrapped;
    }
    if(deferred){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,deferred==1?"invalid timing for cue %zu":"cue %zu too long",deferred_idx);
        status=400;goto done;
    }
    st.after=round2(st.after);
    yyjson_mut_val *v=yyjson_mut_obj(d),*p_obj=project_profile(d,p),*st_obj=project_stats(d,st);
    if(!v||!p_obj||!st_obj||!yyjson_mut_obj_add_val(d,v,"profile",p_obj)||!yyjson_mut_obj_add_val(d,v,"display",arr)||
       !yyjson_mut_obj_add_val(d,v,"stats",st_obj)){status=500;goto done;}
    *body=v;status=200;
done:
    for(size_t i=0;i<count;++i){free(source[i].owned);free(source[i].aux_owned);}
    free(source);
    if(status==503)return fail(e,503,"synthetic readability outside qualified bounds");
    if(status==500)return fail(e,500,"unable to allocate readability projection");
    return status;
}
static int core(yyjson_val *root,span op,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    yyjson_val *rows=last(root,"cues");bool cjk=false;
    if(!yyjson_is_arr(rows)||yyjson_arr_size(rows)>MAX_INPUT_CUES||!language(string(last(root,"lang")),&cjk))
        return fail(e,503,"synthetic readability input outside qualified bounds");
    size_t n=yyjson_arr_size(rows);cue *cues=calloc(n?n:1U,sizeof(*cues));if(!cues)return fail(e,500,"unable to allocate typed cues");
    yyjson_val *row;size_t i,count;int status=503;work w={WORK_MAX,200};
    yyjson_arr_foreach(rows,i,count,row){if(!typed_cue(row,&cues[i]))goto done;cues[i].ordinal=i;}
    profile p;
    if(!derive_profile(cues,n,cjk,&p,&w)){status=w.status;goto done;}
    if(eq(op,"profile")){
        *body=project_profile(d,p);status=*body?200:500;
    }else{
        yyjson_val *bi=last(root,"bilingual");if(!yyjson_is_bool(bi))goto done;
        status=optimize(cues,n,yyjson_get_bool(bi),p,d,body,&w,e);
        free(cues);return status;
    }
done:
    free(cues);
    if(status==503)return fail(e,503,"synthetic readability input outside qualified bounds");
    if(status==500)return fail(e,500,"unable to allocate readability profile");
    return status;
}
static int width_probe(yyjson_val *root,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    span s=string(last(root,"text"));if(!s.s||s.n>MAX_TEXT)return fail(e,503,"synthetic width outside qualified bounds");
    yyjson_mut_val *arr=yyjson_mut_arr(d);if(!arr)return fail(e,500,"unable to allocate width probe");
    for(int32_t i=0;i<(int32_t)s.n;){UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);if(!yyjson_mut_arr_add_uint(d,arr,width100(c)))return fail(e,500,"unable to allocate width probe");}
    *body=arr;return 200;
}
int vr_subtitle_readability(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic readability input exceeds qualified bounds");
    yyjson_doc *doc=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return fail(error,400,"synthetic readability JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(doc);span op=string(last(root,"op"));size_t nodes=0U;
    int status=503;yyjson_mut_doc *out=NULL;yyjson_mut_val *body=NULL;
    if(!qualify(root,0U,&nodes)){status=fail(error,503,"synthetic readability Value outside qualified bounds");goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out){status=fail(error,500,"unable to allocate readability projection");goto done;}
    if(eq(op,"profile")||eq(op,"optimize"))status=core(root,op,out,&body,error);
    else if(eq(op,"width"))status=width_probe(root,out,&body,error);
    else status=fail(error,503,"synthetic readability operation outside qualified bounds");
    if(status!=200)goto done;
    yyjson_mut_doc_set_root(out,body);size_t bytes=0U;
    *response=yyjson_mut_write(out,0U,&bytes);
    if(!*response){status=fail(error,500,"unable to encode readability projection");goto done;}
    if(bytes>OUTPUT_MAX){free(*response);*response=NULL;status=fail(error,503,"readability projection exceeds qualified bounds");goto done;}
    vr_error_clear(error);
done:yyjson_mut_doc_free(out);yyjson_doc_free(doc);return status;
}
