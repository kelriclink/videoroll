typedef enum {SPLICE_HELD,SPLICE_REJECTED,SPLICE_ACCEPTED} splice_state;
static size_t global_partition(const vr_semantic_word *w,size_t n,double edge,bool inclusive){
    size_t lo=0,hi=n;
    while(lo<hi){size_t mid=lo+(hi-lo)/2;
        if(inclusive?w[mid].start<=edge:w[mid].start<edge)lo=mid+1;else hi=mid;}
    return lo;
}
#include <unicode/unorm2.h>
#include <unicode/ustring.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
/* Normalize each seam word once. Expansion past the bounded buffer
 * selects cue reconciliation for the whole timeline. */
static bool global_normalize_word(const vr_semantic_word *w,char out[VR_SEMANTIC_MAX_WORD_BYTES+1U]){
    if(!w->text||w->bytes>VR_SEMANTIC_MAX_WORD_BYTES||memchr(w->text,0,w->bytes))return false;
    UErrorCode status=U_ZERO_ERROR;
    UChar raw[VR_SEMANTIC_MAX_WORD_BYTES+1U],normalized[VR_SEMANTIC_MAX_WORD_BYTES*4U];
    int32_t n=0,k=0;
    u_strFromUTF8(raw,VR_SEMANTIC_MAX_WORD_BYTES+1,&n,w->text,(int32_t)w->bytes,&status);
    const UNormalizer2 *nfkc=unorm2_getNFKCInstance(&status);
    if(U_FAILURE(status))return false;
    n=unorm2_normalize(nfkc,raw,n,normalized,VR_SEMANTIC_MAX_WORD_BYTES*4,&status);
    if(U_FAILURE(status))return false;
    for(int32_t i=0;i<n;){
        UChar32 c=normalized[i++];
        if(c>=0xd800&&c<=0xdbff&&i<n)c=U16_GET_SUPPLEMENTARY(c,normalized[i++]);
        int8_t type=u_charType(c);
        if(!u_isUAlphabetic(c)&&type!=U_DECIMAL_DIGIT_NUMBER&&type!=U_LETTER_NUMBER&&type!=U_OTHER_NUMBER)continue;
        UBool failed=false;
        U8_APPEND((uint8_t *)out,k,VR_SEMANTIC_MAX_WORD_BYTES,(uint32_t)u_tolower(c),failed);
        if(c==0x130)U8_APPEND((uint8_t *)out,k,VR_SEMANTIC_MAX_WORD_BYTES,0x307,failed);
        if(failed)return false;
    }
    out[k]=0;return true;
}
static bool global_ordered(const vr_semantic_word *w,size_t n){
    for(size_t i=0;i<n;++i)if(!isfinite(w[i].start)||!isfinite(w[i].end)||(i&&w[i].start<w[i-1].start))return false;
    return true;
}
/* Exact Rust stitch_word_window, read-only candidate cut first. Bounds
 * derive from original 256 maximum seam comparison, not marker fixtures. */
static splice_state global_splice(const vr_semantic_word *all,size_t an,const vr_semantic_word *next,size_t nn,
    double start,double overlap,size_t *keep,size_t *skip){
    *keep=an;*skip=0;
    if(!nn||!an||all[an-1].end<=next[0].start)return SPLICE_ACCEPTED;
    if(overlap<=0)return SPLICE_REJECTED;
    if(!global_ordered(all,an)||!global_ordered(next,nn))return SPLICE_HELD;
    size_t lo=global_partition(all,an,start-2.0,false),hi=global_partition(next,nn,start+overlap+0.5,true);
    if(an-lo>256U||hi>256U)return SPLICE_REJECTED;
    char left[256][VR_SEMANTIC_MAX_WORD_BYTES+1U],right[256][VR_SEMANTIC_MAX_WORD_BYTES+1U];
    for(size_t i=lo;i<an;++i)if(!global_normalize_word(&all[i],left[i-lo]))return SPLICE_HELD;
    for(size_t j=0;j<hi;++j)if(!global_normalize_word(&next[j],right[j]))return SPLICE_HELD;
    size_t best=0,a=0,b=0;double best_dist=0;
    for(size_t i=0;i<an-lo;++i){
        for(size_t j=0;j<hi;++j){
            size_t k=0;
            while(i+k<an-lo&&j+k<hi&&left[i+k][0]&&!strcmp(left[i+k],right[j+k])&&
                fabs(all[lo+i+k].start-next[j+k].start)<=0.45&&
                fabs(all[lo+i+k].end-next[j+k].end)<=0.65)++k;
            if(k<2||i+k!=an-lo||j!=0)continue;
            size_t l=lo+i+k/2,r=j+k/2;double dist=fabs(all[l].start-(start+overlap/2.0));
            if(!best||k>best||(k==best&&dist<best_dist)){best=k;best_dist=dist;a=l;b=r;}
        }
    }
    if(!best)return SPLICE_REJECTED;
    for(size_t i=a;i<an;++i)if(all[i].start>start+overlap+0.5)return SPLICE_REJECTED;
    for(size_t i=0;i<b;++i)if(next[i].end<start-0.5)return SPLICE_REJECTED;
    if(a&&next[b].start<all[a-1].start)return SPLICE_REJECTED;
    *keep=a;*skip=b;return SPLICE_ACCEPTED;
}
