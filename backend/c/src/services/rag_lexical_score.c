#include "videoroll/rag_lexical_score.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/ucasemap.h>
#include <unicode/utf8.h>

#define TOKENS_SCALARS 8000U
#define DOC_SCALARS 10000U
#define TOKEN_BREAK 2500U
#define TOKEN_CAPACITY 8192U
#define UNION_CAPACITY 65536U
#define UNION_LIMIT 32768U
#define SET_BYTES (4U*1024U*1024U)
#define LOWER_BYTES (4U*1024U*1024U)

typedef struct {char *data;size_t length;uint64_t hash;} entry;
typedef struct {entry *items;size_t capacity,count,bytes;} token_set;

static bool validate(vr_rag_score_span v,size_t *total,size_t *prefix){
    if(!v.data||v.length>VR_RAG_SCORE_MAX_INPUT-*total)return false;
    size_t chars=0U,cut=0U;
    for(int32_t i=0;i<(int32_t)v.length;){
        UChar32 cp;U8_NEXT((const uint8_t *)v.data,i,(int32_t)v.length,cp);
        if(cp<0||u_charType(cp)==U_UNASSIGNED)return false;
        if(chars<DOC_SCALARS){cut=(size_t)i;++chars;}
    }
    *total+=v.length;if(prefix)*prefix=cut;
    return true;
}
static bool lowercase(vr_rag_score_span v,char **out,size_t *length){
    *out=NULL;*length=0U;
    UErrorCode error=U_ZERO_ERROR;
    UCaseMap *map=ucasemap_open("",0,&error);
    if(!map||U_FAILURE(error)){if(map)ucasemap_close(map);return false;}
    error=U_ZERO_ERROR;
    int32_t need=ucasemap_utf8ToLower(map,NULL,0,v.data,(int32_t)v.length,&error);
    if((U_FAILURE(error)&&error!=U_BUFFER_OVERFLOW_ERROR)||need<0||(uint32_t)need>LOWER_BYTES){
        ucasemap_close(map);return false;
    }
    char *data=malloc((size_t)need+1U);
    if(!data){ucasemap_close(map);return false;}
    error=U_ZERO_ERROR;
    int32_t got=ucasemap_utf8ToLower(map,data,need+1,v.data,(int32_t)v.length,&error);
    ucasemap_close(map);
    if(U_FAILURE(error)||got!=need){free(data);return false;}
    data[need]='\0';*out=data;*length=(size_t)need;return true;
}
static uint64_t token_hash(const char *p,size_t n){
    uint64_t h=UINT64_C(14695981039346656037);
    for(size_t i=0;i<n;++i){h^=(unsigned char)p[i];h*=UINT64_C(1099511628211);}
    return h;
}
static bool set_init(token_set *s,size_t capacity){
    s->items=calloc(capacity,sizeof(*s->items));s->capacity=capacity;
    return s->items!=NULL;
}
static void set_clear(token_set *s){
    if(s->items)for(size_t i=0;i<s->capacity;++i)free(s->items[i].data);
    free(s->items);memset(s,0,sizeof(*s));
}
static entry *find(const token_set *s,const char *p,size_t n,uint64_t hash){
    size_t at=(size_t)hash&(s->capacity-1U);
    for(size_t tries=0;tries<s->capacity;++tries){
        entry *e=&s->items[at];
        if(!e->data||(e->hash==hash&&e->length==n&&!memcmp(e->data,p,n)))return e;
        at=(at+1U)&(s->capacity-1U);
    }
    return NULL;
}
static bool insert(token_set *s,const char *p,size_t n){
    uint64_t hash=token_hash(p,n);
    entry *e=find(s,p,n,hash);
    if(!e)return false;
    if(e->data)return true;
    if(s->count>=UNION_LIMIT||s->count>=s->capacity/2U||n>SET_BYTES-s->bytes)return false;
    char *copy=malloc(n+1U);
    if(!copy)return false;
    memcpy(copy,p,n);copy[n]='\0';
    *e=(entry){copy,n,hash};++s->count;s->bytes+=n;
    return true;
}
static bool contains_token(const token_set *s,const entry *value){
    entry *found=find(s,value->data,value->length,value->hash);
    return found&&found->data;
}
/* Rust char::is_alphanumeric = Alphabetic or Numeric (Nd, Nl, No),
 * not C isalnum nor ICU's narrower decimal-digit u_isalnum. */
static bool alphanumeric(UChar32 cp){
    int8_t category=u_charType(cp);
    return u_hasBinaryProperty(cp,UCHAR_ALPHABETIC)||
        category==U_DECIMAL_DIGIT_NUMBER||category==U_LETTER_NUMBER||category==U_OTHER_NUMBER;
}
static bool stop(const char *p,size_t n,bool cjk){
    static const char *const delimiter[]={"the","and","for","that","this","with"};
    static const char *const extra[]={"a","in","of","is","you"};
    for(size_t i=0;i<sizeof(delimiter)/sizeof(*delimiter);++i)
        if(strlen(delimiter[i])==n&&!memcmp(p,delimiter[i],n))return true;
    if(cjk)for(size_t i=0;i<sizeof(extra)/sizeof(*extra);++i)
        if(strlen(extra[i])==n&&!memcmp(p,extra[i],n))return true;
    return false;
}
/* The input has already been lowered as a whole. CJK boundary is U+4E00
 * through U+9FFF (unlike original-corpus candidate generator). */
static bool tokens(token_set *s,const char *lowered,size_t length){
    char word[4U*TOKENS_SCALARS],previous[4],pair[8];
    size_t used=0U,prev=0U,chars=0U;
    for(int32_t i=0;i<(int32_t)length&&chars<TOKENS_SCALARS;++chars){
        int32_t begin=i;UChar32 cp;U8_NEXT((const uint8_t *)lowered,i,(int32_t)length,cp);
        if(cp<0)return false;
        size_t width=(size_t)(i-begin);const char *p=lowered+begin;
        if(cp>=0x4e00&&cp<=0x9fff){
            if(used>=2U&&!stop(word,used,true)&&!insert(s,word,used))return false;
            used=0U;
            if(prev){
                memcpy(pair,previous,prev);memcpy(pair+prev,p,width);
                if(!insert(s,pair,prev+width))return false;
            }
            memcpy(previous,p,width);prev=width;
            if(!insert(s,p,width))return false;
        }else{
            prev=0U;
            if(alphanumeric(cp)){
                if(width>sizeof(word)-used)return false;
                memcpy(word+used,p,width);used+=width;
            }else{
                if(used>=2U&&!stop(word,used,false)&&!insert(s,word,used))return false;
                used=0U;
            }
        }
        if(s->count>TOKEN_BREAK)break;
    }
    /* Original terminal word has no stopword filtering. */
    return used<2U||insert(s,word,used);
}
static bool union_tokens(token_set *dst,const token_set *src){
    for(size_t i=0;i<src->capacity;++i){
        const entry *e=&src->items[i];
        if(e->data&&!insert(dst,e->data,e->length))return false;
    }
    return true;
}
/* Exact full lowercase substring independent of the token prefix;
 * KMP prevents repeated-prefix synthetic text from becoming quadratic. */
static bool substring(const char *doc,size_t dn,const char *query,size_t qn,bool *exact){
    *exact=false;
    if(!qn){*exact=true;return true;}
    if(qn>dn)return true;
    size_t *prefix=calloc(qn,sizeof(*prefix));
    if(!prefix)return false;
    for(size_t i=1U,j=0U;i<qn;++i){
        while(j&&query[i]!=query[j])j=prefix[j-1U];
        if(query[i]==query[j])++j;
        prefix[i]=j;
    }
    for(size_t i=0U,j=0U;i<dn;++i){
        while(j&&doc[i]!=query[j])j=prefix[j-1U];
        if(doc[i]==query[j])++j;
        if(j==qn){*exact=true;break;}
    }
    free(prefix);return true;
}

bool vr_rag_lexical_score(vr_rag_score_span query,vr_rag_score_span document,
        const vr_rag_score_span *keywords,size_t count,vr_rag_lexical_score_result *out){
    if(!out)return false;
    *out=(vr_rag_lexical_score_result){0};
    size_t total=0U,qn=0U,dn=0U,doc_prefix=0U,partial_n=0U;
    char *q=NULL,*d=NULL,*partial=NULL;
    token_set qset={0},dset={0},part={0};bool okay=false;
    if(!validate(query,&total,NULL)||!lowercase(query,&q,&qn)||
       !set_init(&qset,TOKEN_CAPACITY)||!tokens(&qset,q,qn))goto done;
    if(!qset.count){okay=true;goto done;}
    if(count>VR_RAG_SCORE_MAX_KEYWORDS||(count&&!keywords)||
       !validate(document,&total,&doc_prefix))goto done;
    for(size_t i=0;i<count;++i){
        if(!keywords[i].data){if(keywords[i].length)goto done;continue;}
        if(!validate(keywords[i],&total,NULL))goto done;
    }
    if(!lowercase(document,&d,&dn))goto done;
    if(doc_prefix==document.length){partial=d;partial_n=dn;}
    else if(!lowercase((vr_rag_score_span){document.data,doc_prefix},&partial,&partial_n))goto done;
    /* Tokenizing the doc/each keyword into independent sets preserves the
     * original per-source cardinality break before union deduplication. */
    if(!set_init(&part,TOKEN_CAPACITY)||!tokens(&part,partial,partial_n)||
       !set_init(&dset,UNION_CAPACITY)||!union_tokens(&dset,&part))goto done;
    set_clear(&part);
    for(size_t i=0;i<count;++i){
        if(!keywords[i].data)continue;
        char *word=NULL;size_t n=0U;
        bool valid=lowercase(keywords[i],&word,&n)&&set_init(&part,TOKEN_CAPACITY)&&
            tokens(&part,word,n)&&union_tokens(&dset,&part);
        free(word);set_clear(&part);
        if(!valid)goto done;
    }
    size_t hits=0U;
    for(size_t i=0;i<qset.capacity;++i)
        if(qset.items[i].data&&contains_token(&dset,&qset.items[i]))++hits;
    bool exact=false;
    if(!substring(d,dn,q,qn,&exact))goto done;
    double coverage=(double)hits/(double)qset.count;
    double precision=dset.count?(double)hits/sqrt((double)dset.count):0.0;
    double score=fmin(1.0,0.72*coverage+0.13*fmin(precision,1.0)+(exact?0.15:0.0));
    *out=(vr_rag_lexical_score_result){.score=score,.query_tokens=qset.count,
        .document_tokens=dset.count,.hits=hits,.exact_substring=exact};
    okay=true;
done:
    set_clear(&part);set_clear(&qset);set_clear(&dset);
    if(partial!=d)free(partial);
    free(d);free(q);return okay;
}
