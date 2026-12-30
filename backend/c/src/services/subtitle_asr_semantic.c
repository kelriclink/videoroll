#include "videoroll/subtitle_asr_semantic.h"
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unicode/utf8.h>

static bool white(UChar32 c){
    return (c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static bool ascii_word(UChar32 c){
    return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
        c==0x2019||(c>0&&c<128&&strchr("'._-,!?;:",(int)c)!=NULL);
}
static bool trim_word(const vr_semantic_word *w,size_t *lo,size_t *hi,bool *ascii){
    int32_t i=0;*lo=w->bytes;*hi=0;
    if(!w->text||w->bytes==0||w->bytes>VR_SEMANTIC_MAX_WORD_BYTES)return false;
    while((size_t)i<w->bytes){
        int32_t before=i;UChar32 c;
        U8_NEXT((const uint8_t *)w->text,i,(int32_t)w->bytes,c);
        if(c<0)return false;
        if(!white(c)){if(*lo==w->bytes)*lo=(size_t)before;*hi=(size_t)i;}
    }
    if(*lo>=*hi)return false;
    *ascii=true;i=(int32_t)*lo;
    while((size_t)i<*hi){UChar32 c;U8_NEXT((const uint8_t *)w->text,i,(int32_t)*hi,c);if(!ascii_word(c))*ascii=false;}
    return true;
}
static bool qualify(const vr_semantic_word *w,size_t n){
    if(n>VR_SEMANTIC_MAX_TIMELINE_WORDS||(!w&&n))return false;
    for(size_t i=0;i<n;i++){
        size_t lo,hi;bool ascii;
        if(!isfinite(w[i].start)||!isfinite(w[i].end)||w[i].start<0||w[i].end<=w[i].start||
           w[i].end>172800||(i&&w[i].start<w[i-1].start)||
           (w[i].has_probability&&(!isfinite(w[i].probability)||fabs(w[i].probability)>2))||
           !trim_word(&w[i],&lo,&hi,&ascii))return false;
    }
    return true;
}
static double maximum_end(const vr_semantic_word *w,size_t n){
    double e=0;for(size_t i=0;i<n;i++)e=fmax(e,w[i].end);return e;
}
static double duration(const vr_semantic_word *w,size_t n){return n?maximum_end(w,n)-w[0].start:0;}
static void describe(const vr_semantic_word *w,size_t n,vr_semantic_description *o){
    size_t lo[VR_SEMANTIC_MAX_WORDS],hi[VR_SEMANTIC_MAX_WORDS];bool ascii=n>1;
    for(size_t i=0;i<n;i++){
        bool a; (void)trim_word(&w[i],&lo[i],&hi[i],&a);
        if(!a||memchr(w[i].text,' ',w[i].bytes))ascii=false;
    }
    size_t bytes=0;
    if(ascii){
        for(size_t i=0;i<n;i++){
            unsigned char first=(unsigned char)w[i].text[lo[i]];
            if(i&&first!=','&&first!='.'&&first!='!'&&first!='?')o->text[bytes++]=' ';
            size_t k=hi[i]-lo[i];memcpy(o->text+bytes,w[i].text+lo[i],k);bytes+=k;
        }
    }else{
        bool gap=false;
        for(size_t i=0;i<n;i++){
            int32_t j=0;
            while((size_t)j<w[i].bytes){
                int32_t before=j;UChar32 c;U8_NEXT((const uint8_t *)w[i].text,j,(int32_t)w[i].bytes,c);
                if(white(c)){if(bytes)gap=true;continue;}
                if(gap){o->text[bytes++]=' ';gap=false;}
                size_t k=(size_t)(j-before);memcpy(o->text+bytes,w[i].text+before,k);bytes+=k;
            }
        }
    }
    o->text[bytes]=0;o->bytes=bytes;o->scalars=0;o->nonwhite=0;
    int32_t j=0;UChar32 last=0;
    while((size_t)j<bytes){UChar32 c;U8_NEXT((const uint8_t *)o->text,j,(int32_t)bytes,c);o->scalars++;if(!white(c)){o->nonwhite++;last=c;}}
    o->terminal=last=='.'||last=='!'||last=='?'||last==0x3002||last==0xff01||last==0xff1f;
    o->weak=last==','||last==';'||last==':'||last==0xff0c||last==0xff1b||last==0xff1a||last==0x3001;
    o->start=n?w[0].start:0;o->end=maximum_end(w,n);
    double sum=0;size_t k=0;for(size_t i=0;i<n;i++)if(w[i].has_probability){sum+=w[i].probability;k++;}
    o->has_confidence=k>0;o->confidence=k?round(fmin(1.,fmax(0.,sum/(double)k))*10000.)/10000.:0;
}
bool vr_semantic_describe(const vr_semantic_word *w,size_t n,vr_semantic_description *o){
    if(!o||n>VR_SEMANTIC_MAX_WORDS||!qualify(w,n))return false;
    describe(w,n,o);return true;
}
static bool fits(const vr_semantic_word *w,size_t n,double hard,size_t max_chars){
    if(duration(w,n)>hard||n>24)return false;
    vr_semantic_description o;describe(w,n,&o);return o.scalars<=max_chars;
}
static size_t best(const vr_semantic_word *w,size_t n,double hard,size_t max_chars,double minimum){
    size_t result=0;double high=minimum;
    for(size_t i=1;i<n;i++){
        double d=duration(w,i);if(!fits(w,i,hard,max_chars)||(d<0.8&&i<3))continue;
        vr_semantic_description o;describe(w,i,&o);double gap=fmax(w[i].start-w[i-1].end,0.);
        double score=o.terminal?100.:o.weak?34.:0.;
        score+=gap>=1.2?90.:gap>=0.7?72.:gap>=0.45?38.:0.;
        score+=d>=1.5&&d<=7.?12.:d<0.8?-60.:0.;
        if(n-i==1)score-=18.;
        if(score>=high){high=score;result=i;}
    }
    return result;
}
static void emit(vr_semantic_span *g,size_t *n,size_t lo,size_t hi){
    g[(*n)++]=(vr_semantic_span){lo,hi};
}
static bool mergeable(const vr_semantic_word *w,vr_semantic_span a,vr_semantic_span b,double hard,size_t max_chars){
    return w[b.lo].start-w[a.hi-1].end<0.7&&fits(w+a.lo,b.hi-a.lo,hard,max_chars);
}
bool vr_semantic_groups(const vr_semantic_word *w,size_t n,double hard,size_t max_chars,vr_semantic_span *g,size_t *count){
    if(!g||!count||!qualify(w,n)||!isfinite(hard)||hard<1||hard>30||max_chars<10||max_chars>500)return false;
    *count=0;size_t lo=0;
    for(size_t at=0;at<n;at++){
        if(at>lo&&w[at].start-w[at-1].end>=0.7&&(duration(w+lo,at-lo)>=0.8||at-lo>=2)){
            emit(g,count,lo,at);lo=at;
        }
        size_t hi=at+1;
        while(hi-lo>1&&!fits(w+lo,hi-lo,hard,max_chars)){
            size_t split=best(w+lo,hi-lo,hard,max_chars,-INFINITY);
            if(!split)split=hi-lo-1;
            emit(g,count,lo,lo+split);lo+=split;
        }
        vr_semantic_description o;describe(w+lo,hi-lo,&o);double d=duration(w+lo,hi-lo);
        if(o.terminal&&(d>=0.8||hi-lo>=2)){emit(g,count,lo,hi);lo=hi;continue;}
        if(hi-lo>=3&&(d>=fmin(hard,8.)||hi-lo>=16||o.scalars>=max_chars*3/4||
            (d>=3.&&(double)o.nonwhite/d>=20.))){
            size_t split=best(w+lo,hi-lo,hard,max_chars,30.);
            if(split){emit(g,count,lo,lo+split);lo+=split;}
        }
    }
    if(lo<n)emit(g,count,lo,n);
    /* Compact in place. Retry the combined span at the same logical
     * position without moving the unread tail after each merge. */
    size_t total=*count,used=0;
    for(size_t read=0;read<total;){
        vr_semantic_span a=g[read++];
        for(;;){
            vr_semantic_description o;describe(w+a.lo,a.hi-a.lo,&o);
            if(o.terminal||(duration(w+a.lo,a.hi-a.lo)>=1.1&&o.nonwhite>8&&a.hi-a.lo>1))break;
            if(read<total&&mergeable(w,a,g[read],hard,max_chars)){
                a.hi=g[read++].hi;continue;
            }
            if(!used)break;
            vr_semantic_span p=g[used-1];describe(w+p.lo,p.hi-p.lo,&o);
            if(o.terminal||!mergeable(w,p,a,hard,max_chars))break;
            a.lo=p.lo;--used;
        }
        g[used++]=a;
    }
    *count=used;
    return true;
}
