#include "videoroll/rag_lexical_candidates.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#define PREFIX_SCALARS 3000U
#define TOKEN_LIMIT 500U
#define WORD_LIMIT 100U
#define CJK_CHUNK_LIMIT 64U
#define CJK_WINDOW_COUNT 24U
#define CJK_WINDOW_SCALARS 64U
typedef struct {const char *p;size_t n;} span;
static bool alpha(unsigned char c){return (c>='a'&&c<='z')||(c>='A'&&c<='Z');}
static bool upper(unsigned char c){return c>='A'&&c<='Z';}
static unsigned char lower(unsigned char c){return upper(c)?(unsigned char)(c+('a'-'A')):c;}
static bool token_char(UChar32 cp){
    if(cp<0||cp>127)return false;
    unsigned char c=(unsigned char)cp;
    return alpha(c)||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='+'||c=='#'||c=='.'||c==':'||c=='/'||c=='\'';
}
static bool token_edge(unsigned char c){return c=='.'||c==':'||c=='\'';}
static bool push_edge(unsigned char c){
    return c=='.'||c==','||c==':'||c==';'||c=='!'||c=='?'||c=='\''||c=='"';
}
static bool cjk(UChar32 c){return c>=0x3400&&c<=0x9fff;}
static bool all_upper(span s){
    for(size_t i=0;i<s.n;++i)if(!upper((unsigned char)s.p[i]))return false;
    return true;
}
static bool stopword(span s){
    static const char *const words[]={"the","a","an","and","or","of","to","in","is","it","this","that",
        "for","with","on","at","are","was","be","as","by","we","you","i","they","he","she","from","but","not"};
    for(size_t w=0;w<sizeof(words)/sizeof(*words);++w){
        if(strlen(words[w])!=s.n)continue;
        size_t i=0;
        while(i<s.n&&lower((unsigned char)s.p[i])==(unsigned char)words[w][i])++i;
        if(i==s.n)return true;
    }
    return false;
}
void vr_rag_candidates_clear(vr_rag_lexical_candidates *out){
    if(!out)return;
    for(size_t i=0;i<out->count;++i)free(out->values[i]);
    memset(out,0,sizeof(*out));
}
static bool full(const vr_rag_lexical_candidates *out){return out->count>=VR_RAG_CANDIDATE_LIMIT;}
/* Only ASCII token/phrase or uncased CJK raw spans reach this path.
 * Exact original normalize for this domain: trim edge punctuation, then
 * lowercase and collapse whitespace/hyphen/underscore. No NFKC/casefold
 * or general Unicode identity normalization. */
static bool push(vr_rag_lexical_candidates *out,span raw){
    while(raw.n&&push_edge((unsigned char)raw.p[0])){++raw.p;--raw.n;}
    while(raw.n&&push_edge((unsigned char)raw.p[raw.n-1U]))--raw.n;
    if(!raw.n||full(out))return true;
    char *value=malloc(raw.n+1U);if(!value)return false;
    size_t n=0U;bool space=false;
    for(size_t i=0;i<raw.n;++i){
        unsigned char c=(unsigned char)raw.p[i];
        if(c==' '||c=='-'||c=='_'){space=n>0U;continue;}
        if(space){value[n++]=' ';space=false;}
        value[n++]=(char)lower(c);
    }
    size_t scalars=0U;
    for(int32_t i=0;i<(int32_t)n;){
        UChar32 cp;U8_NEXT((const uint8_t *)value,i,(int32_t)n,cp);
        if(cp<0){free(value);return false;}
        ++scalars;
    }
    if(scalars<2U){free(value);return true;}
    for(size_t i=0;i<out->count;++i){
        if(out->lengths[i]==n&&!memcmp(out->values[i],value,n)){free(value);return true;}
    }
    value[n]='\0';out->values[out->count]=value;out->lengths[out->count]=n;++out->count;
    return true;
}
bool vr_rag_candidates_generate(const char *text,size_t length,vr_rag_lexical_candidates *out){
    if(!out||out->count||!text||length>VR_RAG_CANDIDATE_INPUT_LIMIT)return false;
    UChar32 scalars[PREFIX_SCALARS];size_t offsets[PREFIX_SCALARS+1U],count=0U;
    offsets[0]=0U;
    for(int32_t i=0;i<(int32_t)length;){
        UChar32 cp;U8_NEXT((const uint8_t *)text,i,(int32_t)length,cp);
        if(cp<0)return false; /* validated full span, even beyond used prefix */
        if(count<PREFIX_SCALARS){scalars[count]=cp;offsets[++count]=(size_t)i;}
    }
    span tokens[TOKEN_LIMIT];size_t nt=0U;
    for(size_t at=0;at<count&&nt<TOKEN_LIMIT;){
        if(!token_char(scalars[at])){++at;continue;}
        size_t begin=at;
        while(at<count&&token_char(scalars[at]))++at;
        size_t end=at;
        while(begin<end&&token_edge((unsigned char)scalars[begin]))++begin;
        while(end>begin&&token_edge((unsigned char)scalars[end-1U]))--end;
        if(begin<end&&alpha((unsigned char)scalars[begin]))
            tokens[nt++]=(span){text+offsets[begin],offsets[end]-offsets[begin]};
    }
    for(size_t i=0;i<nt&&i<WORD_LIMIT&&!full(out);++i){
        span t=tokens[i];
        if(!stopword(t)&&(t.n>2U||all_upper(t))&&!push(out,t))goto fail;
    }
    /* Phrases are all ASCII. At most 3000 input bytes plus three inserted
     * separators; eligible-window quota increments even if dedup drops it. */
    char phrase[PREFIX_SCALARS+4U];
    for(size_t n=2U;n<=4U&&!full(out);++n){
        size_t eligible=0U;
        for(size_t i=0;i+n<=nt&&eligible<WORD_LIMIT&&!full(out);++i){
            if(stopword(tokens[i])||stopword(tokens[i+n-1U]))continue;
            ++eligible;
            size_t used=0U;
            for(size_t j=0;j<n;++j){
                if(j)phrase[used++]=' ';
                memcpy(phrase+used,tokens[i+j].p,tokens[i+j].n);used+=tokens[i+j].n;
            }
            if(!push(out,(span){phrase,used}))goto fail;
        }
    }
    for(size_t at=0U,chunks=0U;at<count&&chunks<CJK_CHUNK_LIMIT&&!full(out);){
        if(!cjk(scalars[at])){++at;continue;}
        size_t begin=at;
        while(at<count&&cjk(scalars[at]))++at;
        size_t nc=at-begin;
        if(nc<2U)continue;
        ++chunks;
        /* Original adds entire CJK chunk before the first64-scalar
         * window prefix, even if the full chunk is much longer. */
        if(!push(out,(span){text+offsets[begin],offsets[at]-offsets[begin]}))goto fail;
        if(nc>CJK_WINDOW_SCALARS)nc=CJK_WINDOW_SCALARS;
        for(size_t n=2U;n<=6U&&!full(out);++n){
            for(size_t i=0;i+n<=nc&&i<CJK_WINDOW_COUNT&&!full(out);++i){
                size_t start=offsets[begin+i],end=offsets[begin+i+n];
                if(!push(out,(span){text+start,end-start}))goto fail;
            }
        }
    }
    return true;
fail:
    vr_rag_candidates_clear(out);return false;
}
