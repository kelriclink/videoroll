#include "videoroll/subtitle_asr_overlap.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/unorm2.h>
#include <unicode/ustring.h>

#define INPUT_MAX (8U*1024U*1024U)
#define OUTPUT_MAX (32U*1024U*1024U)
#define MAX_NODES 1000000U
#define MAX_CUES VR_ASR_OVERLAP_MAX_CUES
#define MAX_TEXT 65536U
#define MAX_TOKENS 2048U
#define WORK_MAX 50000000U
#define PROBE_MAX 4096U
typedef struct {const char *s;size_t n;} span;
typedef struct {char *s;size_t n,cap;} buffer;
typedef struct {span value;size_t end,chars;} token;
typedef struct {token *v;size_t n,cap;} tokens;
typedef struct {size_t remaining;int status;} work;
typedef struct {
    uint64_t start,end;span text,secondary;char *owned;size_t ordinal;
    bool has_confidence;double confidence;
} cue;
typedef struct {size_t i,j,n;} block;
typedef struct {size_t al,ah,bl,bh;} range;
typedef struct {uint64_t magnitude,denominator;bool negative,decimal;} number;
static int fail(vr_error *e,int status,const char *detail){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);return status;
}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static int compare(span a,span b){
    size_t n=a.n<b.n?a.n:b.n;int c=n?memcmp(a.s,b.s,n):0;
    return c?c:a.n==b.n?0:a.n<b.n?-1:1;
}
static bool eq(span s,const char *b){return s.s&&compare(s,(span){b,strlen(b)})==0;}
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
        unsigned int d=(unsigned int)(c-'0');
        if(x.magnitude>(UINT64_MAX-d)/10U||++digits>20U)return false;
        x.magnitude=x.magnitude*10U+d;
        if(x.decimal){if(++fraction>15U)return false;x.denominator*=10U;}
    }
    if(!digits||(x.decimal&&(digits>15U||!fraction))||
        (!x.decimal&&x.negative&&x.magnitude>UINT64_C(9223372036854775808)))return false;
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
    yyjson_val *s=last(row,"secondary_text"),*confidence=last(row,"confidence");
    c->text=string(last(row,"text"));c->secondary=string(s);c->has_confidence=!optional(confidence);
    return c->text.s&&(optional(s)||c->secondary.s)&&(!c->has_confidence||real(confidence,&c->confidence));
}
static bool charge(work *w,size_t n){
    if(w->status!=200||n>w->remaining){if(w->status==200)w->status=503;return false;}
    w->remaining-=n;return true;
}
static bool white(UChar32 c){
    return (c>=0x09&&c<=0x0d)||c==0x20||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static bool cjk(UChar32 c){return (c>=0x3040&&c<=0x30ff)||(c>=0x3400&&c<=0x9fff)||(c>=0xf900&&c<=0xfaff);}
static bool join_punct(UChar32 c){
    return (c>0&&c<=0x7f&&strchr(",.!?;:)]}",(int)c))||c==0xff0c||c==0x3002||c==0xff01||
      c==0xff1f||c==0xff1b||c==0xff1a||c==0x3001||c==0xff09||c==0x3011||
      c==0x300b||c==0x300d||c==0x300f||c==0x201d||c==0x2019;
}
/* Synthetic oracle only: all CJK scalars are independently NFKC
 * tokens (even unassigned scalars, as original range check); non-CJK
 * only ASCII/fullwidth ASCII, exact whitespace and listed punctuation.
 * Thus no context-sensitive non-ASCII case/composition groups. */
static bool supported(UChar32 c){return (c>=0&&c<=0x7f)||white(c)||cjk(c)||(c>=0xff01&&c<=0xff5e)||join_punct(c);}
static bool icu_version(void){UVersionInfo v;u_getUnicodeVersion(v);return v[0]==16U&&v[1]==0U;}
static bool qualify_text(span s){
    if(s.n>MAX_TEXT)return false;
    for(int32_t i=0;i<(int32_t)s.n;){UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);if(!supported(cp))return false;}
    return true;
}
static bool valid_utf8(span s){
    for(int32_t i=0;i<(int32_t)s.n;){
        UChar32 cp;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,cp);
        if(cp<0)return false;
    }
    return true;
}
static size_t chars(span s){
    size_t n=0U;for(int32_t i=0;i<(int32_t)s.n;){UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);(void)cp;++n;}
    return n;
}
static bool append(buffer *b,const char *s,size_t n,work *w){
    if(n>MAX_TEXT-b->n||!charge(w,n)){if(w->status==200)w->status=503;return false;}
    size_t need=b->n+n;
    if(need>b->cap){
        size_t cap=b->cap?b->cap:32U;
        while(cap<need)cap*=2U;
        char *p=realloc(b->s,cap);if(!p){w->status=500;return false;}b->s=p;b->cap=cap;
    }
    if(n)memcpy(b->s+b->n,s,n);
    b->n=need;return true;
}
static span trim(span s,bool left,bool right){
    size_t a=0U,b=0U;bool found=false;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);
        if(!white(cp)){if(!found)a=(size_t)at;found=true;b=(size_t)i;}
    }
    if(!found)return (span){s.s,0U};
    if(!left)a=0U;
    if(!right)b=s.n;
    return (span){s.s+a,b-a};
}
static bool collapse(span s,buffer *out,work *w){
    bool pending=false;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);
        if(white(cp)){if(out->n)pending=true;continue;}
        if(pending&&!append(out," ",1U,w))return false;
        pending=false;if(!append(out,s.s+at,(size_t)(i-at),w))return false;
    }
    return true;
}
static bool join(span a,span b,buffer *out,work *w){
    a=trim(a,false,true);b=trim(b,true,false);
    if(!append(out,a.s,a.n,w))return false;
    if(a.n&&b.n){
        int32_t i=(int32_t)a.n,j=0;UChar32 lastcp,firstcp;
        U8_PREV((const uint8_t*)a.s,0,i,lastcp);U8_NEXT((const uint8_t*)b.s,j,(int32_t)b.n,firstcp);
        if(!join_punct(firstcp)&&!cjk(lastcp)&&!cjk(firstcp)&&!append(out," ",1U,w))return false;
    }
    return append(out,b.s,b.n,w);
}
static void tokens_free(tokens *t){
    for(size_t i=0;i<t->n;++i)free((void*)t->v[i].value.s);
    free(t->v);*t=(tokens){0};
}
static bool push_token(tokens *t,buffer *norm,size_t end,work *w){
    if(t->n>=MAX_TOKENS){w->status=503;return false;}
    if(t->n==t->cap){
        size_t cap=t->cap?t->cap*2U:16U;token *v=realloc(t->v,cap*sizeof(*v));
        if(!v){w->status=500;return false;}t->v=v;t->cap=cap;
    }
    span s={norm->s,norm->n};t->v[t->n++]=(token){s,end,chars(s)};*norm=(buffer){0};return true;
}
static bool norm_cjk(UChar32 cp,buffer *out,work *w){
    /* A single input CJK scalar is one token, normalize independently. */
    UErrorCode err=U_ZERO_ERROR;const UNormalizer2 *nfkc=unorm2_getNFKCInstance(&err);
    UChar input[1]={(UChar)cp},norm[32],lowered[64];char utf8[256];
    if(U_FAILURE(err)){w->status=500;return false;}
    int32_t n=unorm2_normalize(nfkc,input,1,norm,32,&err);
    if(U_FAILURE(err)){w->status=503;return false;}
    int32_t m=u_strToLower(lowered,64,norm,n,"",&err);
    if(U_FAILURE(err)){w->status=503;return false;}
    int32_t bytes=0;u_strToUTF8(utf8,256,&bytes,lowered,m,&err);
    if(U_FAILURE(err)||bytes<0){w->status=503;return false;}
    return append(out,utf8,(size_t)bytes,w);
}
static bool norm_word(span s,buffer *out,work *w){
    /* Normalize comparison keys only; token offsets still refer to the
     * original UTF-8 so stitching never rewrites the displayed spelling. */
    for(int32_t i=0;i<(int32_t)s.n;){
        UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);
        if(cp>=0xff10&&cp<=0xff5a)cp-=0xfee0;
        uint8_t encoded[U8_MAX_LENGTH];int32_t n=0;
        U8_APPEND_UNSAFE(encoded,n,(uint32_t)u_tolower(cp));
        if(!append(out,(const char *)encoded,(size_t)n,w))return false;
    }
    return true;
}
static bool tokenize(span s,tokens *out,work *w){
    if(!charge(w,s.n))return false;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t start=i;UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);
        buffer norm={0};bool ok=true;
        if(cjk(cp))ok=norm_cjk(cp,&norm,w);
        else if(u_isalnum(cp)){
            bool apostrophe=false;
            while(i<(int32_t)s.n){
                int32_t next=i;UChar32 c;U8_NEXT((const uint8_t*)s.s,next,(int32_t)s.n,c);
                if(!cjk(c)&&(u_isalnum(c)||(U_GET_GC_MASK(c)&U_GC_M_MASK))){i=next;continue;}
                if(!apostrophe&&(c=='\''||c==0x2019)&&next<(int32_t)s.n){
                    int32_t look=next;UChar32 after;U8_NEXT((const uint8_t*)s.s,look,(int32_t)s.n,after);
                    if(!cjk(after)&&u_isalnum(after)){apostrophe=true;i=next;continue;}
                }
                break;
            }
            ok=norm_word((span){s.s+start,(size_t)(i-start)},&norm,w);
        }else continue;
        if(!ok||!push_token(out,&norm,(size_t)i,w)){free(norm.s);return false;}
    }
    return true;
}
static bool token_eq(const token *a,const token *b,work *w){
    if(!charge(w,1U))return false;
    if(a->value.n!=b->value.n)return false;
    return charge(w,a->value.n)&&compare(a->value,b->value)==0;
}
static bool slice_eq(const token *a,const token *b,size_t n,work *w){
    for(size_t i=0;i<n;++i)if(!token_eq(&a[i],&b[i],w))return false;
    return true;
}
static bool contains(const tokens *a,const tokens *b,work *w){
    if(!b->n||b->n>a->n)return false;
    for(size_t i=0;i<=a->n-b->n&&w->status==200;++i)if(slice_eq(a->v+i,b->v,b->n,w))return true;
    return false;
}
static bool meaningful(const token *v,size_t n){
    if(n>=3U)return true;
    return n>=2U&&v[0].chars+v[1].chars>=8U;
}
static span suffix(span b,const tokens *bt,size_t n){
    if(n>=bt->n)return (span){b.s+b.n,0U};
    if(!n)return b;
    size_t cut=bt->v[n-1U].end;return (span){b.s+cut,b.n-cut};
}
static span prefer(span a,span b,size_t an,size_t bn){
    return an>bn||(an==bn&&chars(trim(a,true,true))>=chars(trim(b,true,true)))?a:b;
}
static int block_cmp(const void *aa,const void *bb){
    const block *a=aa,*b=bb;
    if(a->i!=b->i)return a->i<b->i?-1:1;
    if(a->j!=b->j)return a->j<b->j?-1:1;
    return a->n==b->n?0:a->n<b->n?-1:1;
}
static size_t matching_blocks(const tokens *a,const tokens *b,block out[512],work *w){
    if(a->n>512U||b->n>512U)return 0U;
    range pending[1025]={{0U,a->n,0U,b->n}};size_t np=1U,nb=0U;
    while(np&&w->status==200){
        range r=pending[--np];block best={0};size_t previous[513]={0},next[513];
        for(size_t i=r.al;i<r.ah&&w->status==200;++i){
            memset(next,0,(r.bh-r.bl+1U)*sizeof(*next));
            for(size_t j=r.bl;j<r.bh&&w->status==200;++j){
                if(token_eq(&a->v[i],&b->v[j],w)){
                    size_t n=previous[j-r.bl]+1U;next[j-r.bl+1U]=n;
                    if(n>best.n)best=(block){i+1U-n,j+1U-n,n};
                }
            }
            memcpy(previous,next,(r.bh-r.bl+1U)*sizeof(*next));
        }
        if(best.n){
            if(nb>=512U||np>1022U){w->status=503;return 0U;}
            out[nb++]=best;
            if(r.al<best.i&&r.bl<best.j)pending[np++]=(range){r.al,best.i,r.bl,best.j};
            if(best.i+best.n<r.ah&&best.j+best.n<r.bh)pending[np++]=(range){best.i+best.n,r.ah,best.j+best.n,r.bh};
        }
    }
    qsort(out,nb,sizeof(*out),block_cmp);size_t merged=0U;
    for(size_t i=0;i<nb;++i){
        if(merged&&out[merged-1U].i+out[merged-1U].n==out[i].i&&out[merged-1U].j+out[merged-1U].n==out[i].j)
            out[merged-1U].n+=out[i].n;
        else out[merged++]=out[i];
    }
    return merged;
}
/* Exact original stitch ordering. No match returns success with empty
 * out; caller uses raw join only if work remains valid. */
static bool stitch(span a,span b,buffer *out,work *w){
    tokens at={0},bt={0};bool ok=false;
    if(!tokenize(a,&at,w)||!tokenize(b,&bt,w))goto done;
    size_t an=at.n,bn=bt.n,small=an<bn?an:bn;
    if(!an||!bn){ok=true;goto done;}
    span take={NULL,0U};bool joined=false;
    if(an==bn&&slice_eq(at.v,bt.v,an,w))take=prefer(a,b,an,bn);
    else if(contains(&bt,&at,w))take=b;
    else if(contains(&at,&bt,w))take=a;
    else{
        for(size_t n=small;n&&w->status==200;--n){
            if(slice_eq(at.v+an-n,bt.v,n,w)&&meaningful(at.v+an-n,n)){
                ok=join(a,suffix(b,&bt,n),out,w);joined=true;break;
            }
        }
        if(joined||w->status!=200)goto done;
        block blocks[512];size_t nb=matching_blocks(&at,&bt,blocks,w),best=SIZE_MAX,matched=0U;
        for(size_t i=0;i<nb;++i){
            block x=blocks[i];matched+=x.n;
            /* Rust max_by_key selects the last maximal element. */
            if(an-x.i-x.n<=1U&&x.j<=1U&&meaningful(at.v+x.i,x.n)&&(best==SIZE_MAX||x.n>=blocks[best].n))best=i;
        }
        if(best!=SIZE_MAX){
            block x=blocks[best];
            if((double)x.n/(double)small>=0.65)take=prefer(a,b,an,bn);
            else{ok=join(a,suffix(b,&bt,x.j+x.n),out,w);joined=true;}
        }else if(2.0*(double)matched/(double)(an+bn)>=0.78&&meaningful(at.v,an<3U?an:3U))take=bn>an?b:a;
    }
    if(w->status!=200)goto done;
    if(!joined)ok=!take.s||append(out,take.s,take.n,w);
done:
    tokens_free(&at);tokens_free(&bt);return ok&&w->status==200;
}
static uint64_t min(uint64_t a,uint64_t b){return a<b?a:b;}
static uint64_t max(uint64_t a,uint64_t b){return a>b?a:b;}
static uint64_t sub(uint64_t a,uint64_t b){return a<b?0U:a-b;}
static uint64_t mul(uint64_t a,uint64_t b){return a>UINT64_MAX/b?UINT64_MAX:a*b;}
static int cue_cmp(const void *aa,const void *bb){
    const cue *a=aa,*b=bb;
    if(a->start!=b->start)return a->start<b->start?-1:1;
    if(a->end!=b->end)return a->end<b->end?-1:1;
    int c=compare(a->text,b->text);return c?c:a->ordinal==b->ordinal?0:a->ordinal<b->ordinal?-1:1;
}
static void merge_confidence(cue *a,const cue *b){
    if(b->has_confidence){
        if(a->has_confidence){
            /* Pinned original selects the later operand on a zero tie
             * in both observed orders; libc fmax may retain the earlier. */
            if(a->confidence==0.0&&b->confidence==0.0)
                a->confidence=b->confidence;
            else a->confidence=fmax(a->confidence,b->confidence);
        }else{a->has_confidence=true;a->confidence=b->confidence;}
    }
}
static bool merge(cue *a,const cue *b,bool try_stitch,work *w){
    buffer out={0};bool ok=!try_stitch||stitch(a->text,b->text,&out,w);
    if(ok&&!out.n)ok=join(a->text,b->text,&out,w);
    if(!ok){free(out.s);return false;}
    free(a->owned);a->owned=out.s;a->text=(span){out.s,out.n};a->end=max(a->end,b->end);merge_confidence(a,b);return true;
}
static yyjson_mut_val *project_cue(yyjson_mut_doc *d,const cue *c){
    yyjson_mut_val *v=yyjson_mut_obj(d);
    if(!v||!yyjson_mut_obj_add_uint(d,v,"start_ms",c->start)||!yyjson_mut_obj_add_uint(d,v,"end_ms",c->end)||
       !yyjson_mut_obj_add_strncpy(d,v,"text",c->text.s,c->text.n))return NULL;
    if(c->secondary.s){if(!yyjson_mut_obj_add_strncpy(d,v,"secondary_text",c->secondary.s,c->secondary.n))return NULL;}
    else if(!yyjson_mut_obj_add_null(d,v,"secondary_text"))return NULL;
    if(c->has_confidence&&!yyjson_mut_obj_add_real(d,v,"confidence",c->confidence))return NULL;
    return v;
}
/* One reconciliation algorithm shared by original synthetic oracle and
 * actual typed durable-window caller. Output aliases internal cue storage. */
static int reconcile_core(cue *cues,size_t n,cue **out,size_t *count){
    size_t no=0;work w={WORK_MAX,200};*count=0;
    qsort(cues,n,sizeof(*cues),cue_cmp);
    for(size_t i=0;i<n;++i){
        cue *c=&cues[i];buffer clean={0};
        if(!collapse(c->text,&clean,&w)){free(clean.s);return w.status;}
        c->owned=clean.s;c->text=(span){clean.s,clean.n};
        if(!c->text.n||c->end<=c->start)continue;
        if(!no||c->start>=out[no-1U]->end){out[no++]=c;continue;}
        cue *prev=out[no-1U];
        uint64_t overlap=sub(min(prev->end,c->end),c->start),shorter=min(prev->end-prev->start,c->end-c->start);
        bool substantial=overlap>=max(240U,min(500U,shorter/2U))||mul(overlap,5U)>=mul(shorter,4U);
        if(substantial){if(!merge(prev,c,true,&w))return w.status;}
        else if(sub(c->start,prev->start)>=120U){prev->end=c->start;out[no++]=c;}
        else if(sub(c->end,prev->end)>=120U){c->start=prev->end;out[no++]=c;}
        else if(!merge(prev,c,false,&w))return w.status;
    }
    size_t budget=2U;
    for(size_t i=0;i<no;++i){
        cue *c=out[i];
        if(budget>OUTPUT_MAX-160U||c->text.n>(OUTPUT_MAX-budget-160U)/6U)return 503;
        budget+=160U+c->text.n*6U;if(c->secondary.n>(OUTPUT_MAX-budget)/6U)return 503;budget+=c->secondary.n*6U;
    }
    *count=no;return 200;
}
static size_t overlap_text_len(const char *s){size_t n=0;while(n<=MAX_TEXT&&s[n])++n;return n;}
static char *overlap_owned(span v){
    if(!v.s)return NULL;
    char *p=malloc(v.n+1U);if(p){if(v.n)memcpy(p,v.s,v.n);p[v.n]=0;}return p;
}
void vr_asr_overlap_typed_free(vr_asr_overlap_cue *rows,size_t count){
    if(rows){for(size_t i=0;i<count;++i){free(rows[i].text);free(rows[i].secondary_text);}free(rows);}
}
bool vr_asr_overlap_reconcile_typed(const vr_asr_overlap_cue *rows,size_t n,
    vr_asr_overlap_cue **result,size_t *count){
    if(!result||*result||!count||(!rows&&n)||n>MAX_CUES)return false;
    *count=0;cue *cues=calloc(n?n:1U,sizeof(*cues));cue **out=malloc((n?n:1U)*sizeof(*out));
    bool ok=false;size_t no=0,owned=0;vr_asr_overlap_cue *finished=NULL;
    if(!cues||!out)goto done;
    for(size_t i=0;i<n;++i){
        const vr_asr_overlap_cue *r=&rows[i];
        if(!r->text||(r->has_confidence&&!isfinite(r->confidence)))goto done;
        size_t bytes=overlap_text_len(r->text),secondary=r->secondary_text?overlap_text_len(r->secondary_text):0;
        if(bytes>MAX_TEXT||secondary>MAX_TEXT)goto done;
        cues[i]=(cue){.start=r->start_ms,.end=r->end_ms,.text={r->text,bytes},
            .secondary={r->secondary_text,secondary},.ordinal=i,.has_confidence=r->has_confidence,.confidence=r->confidence};
        if(!valid_utf8(cues[i].text)||!valid_utf8(cues[i].secondary))goto done;
    }
    if(reconcile_core(cues,n,out,&no)!=200)goto done;
    if(no){finished=calloc(no,sizeof(*finished));if(!finished)goto done;}
    for(size_t i=0;i<no;++i){
        cue *c=out[i];owned=i+1;
        finished[i]=(vr_asr_overlap_cue){.start_ms=c->start,.end_ms=c->end,.text=overlap_owned(c->text),
            .secondary_text=overlap_owned(c->secondary),.has_confidence=c->has_confidence,.confidence=c->confidence};
        if(!finished[i].text||(c->secondary.s&&!finished[i].secondary_text))goto done;
    }
    *result=finished;*count=no;finished=NULL;ok=true;
done:
    vr_asr_overlap_typed_free(finished,owned);
    if(cues){for(size_t j=0;j<n;++j)free(cues[j].owned);}
    free(cues);free(out);return ok;
}
static int reconcile(yyjson_val *rows,yyjson_mut_doc *doc,yyjson_mut_val **body,vr_error *error){
    if(!yyjson_is_arr(rows)||yyjson_arr_size(rows)>MAX_CUES)return fail(error,503,"synthetic overlap cues outside qualified bounds");
    size_t n=yyjson_arr_size(rows),no=0U;cue *cues=calloc(n?n:1U,sizeof(*cues));cue **out=malloc((n?n:1U)*sizeof(*out));
    int status=503;
    if(!cues||!out){status=500;goto done;}
    yyjson_val *row;size_t i,count;
    yyjson_arr_foreach(rows,i,count,row){
        if(!typed_cue(row,&cues[i])||!qualify_text(cues[i].text))goto done;
        cues[i].ordinal=i;
    }
    status=reconcile_core(cues,n,out,&no);if(status!=200)goto done;
    *body=yyjson_mut_arr(doc);if(!*body){status=500;goto done;}
    for(i=0;i<no;++i){
        yyjson_mut_val *v=project_cue(doc,out[i]);
        if(!v||!yyjson_mut_arr_add_val(*body,v)){status=500;goto done;}
    }
    status=200;
done:
    if(cues){for(size_t j=0;j<n;++j)free(cues[j].owned);}
    free(cues);free(out);
    if(status!=200)return fail(error,status,status==503?"synthetic overlap outside qualified bounds":"unable to allocate overlap projection");
    return 200;
}
static yyjson_mut_val *project_tokens(yyjson_mut_doc *d,span s,work *w){
    tokens t={0};yyjson_mut_val *arr=NULL;
    if(!tokenize(s,&t,w))goto done;
    arr=yyjson_mut_arr(d);if(!arr){w->status=500;goto done;}
    for(size_t i=0;i<t.n;++i){
        yyjson_mut_val *row=yyjson_mut_arr(d);
        yyjson_mut_val *str=yyjson_mut_strncpy(d,t.v[i].value.s,t.v[i].value.n);
        if(!row||!str||!yyjson_mut_arr_add_val(row,str)||!yyjson_mut_arr_add_uint(d,row,t.v[i].end)||!yyjson_mut_arr_add_val(arr,row)){
            w->status=500;arr=NULL;break;
        }
    }
done:
    tokens_free(&t);return arr;
}
static int probe(span s,bool per_scalar,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    if(!s.s||!qualify_text(s))return fail(e,503,"synthetic overlap probe outside qualified domain");
    work w={WORK_MAX,200};
    if(!per_scalar)*body=project_tokens(d,s,&w);
    else{
        *body=yyjson_mut_arr(d);if(!*body)w.status=500;
        size_t count=0U;
        for(int32_t i=0;i<(int32_t)s.n&&w.status==200;){
            int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);(void)cp;
            if(++count>PROBE_MAX){w.status=503;break;}
            yyjson_mut_val *arr=project_tokens(d,(span){s.s+at,(size_t)(i-at)},&w);
            if(!arr||!yyjson_mut_arr_add_val(*body,arr)){if(w.status==200)w.status=500;break;}
        }
    }
    if(!*body||w.status!=200)return fail(e,w.status==200?500:w.status,"synthetic overlap token projection outside qualified bounds");
    return 200;
}
int vr_subtitle_asr_overlap(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic overlap input exceeds qualified bounds");
    yyjson_doc *doc=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return fail(error,400,"synthetic overlap JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(doc);span op=string(last(root,"op"));size_t nodes=0U;
    int status=503;yyjson_mut_doc *out=NULL;yyjson_mut_val *body=NULL;
    if(!qualify(root,0U,&nodes)||!icu_version()){status=fail(error,503,"synthetic overlap Value or Unicode data outside qualified bounds");goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out){status=fail(error,500,"unable to allocate overlap projection");goto done;}
    if(eq(op,"reconcile"))status=reconcile(last(root,"cues"),out,&body,error);
    else if(eq(op,"tokens")||eq(op,"token_probe"))status=probe(string(last(root,"text")),eq(op,"token_probe"),out,&body,error);
    else status=fail(error,503,"synthetic overlap operation outside qualified bounds");
    if(status!=200)goto done;
    yyjson_mut_doc_set_root(out,body);size_t bytes=0U;
    *response=yyjson_mut_write(out,0U,&bytes);
    if(!*response){status=fail(error,500,"unable to encode overlap projection");goto done;}
    if(bytes>OUTPUT_MAX){free(*response);*response=NULL;status=fail(error,503,"overlap projection exceeds qualified bounds");goto done;}
    vr_error_clear(error);
done:
    yyjson_mut_doc_free(out);yyjson_doc_free(doc);return status;
}
