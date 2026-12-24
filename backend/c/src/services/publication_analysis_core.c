#define _GNU_SOURCE
#include "videoroll/publication_analysis_core.h"
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/ucasemap.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define SEGMENTS_MAX (8U*1024U*1024U)
#define META_MAX (2U*1024U*1024U)
#define VOCAB_MAX 20000U
#define WORD_MAX 4096U
#define CHUNK_CHARS 6000U
#define CHUNK_MAX 64U
#define CANDIDATE_MAX 60U
#define TAG_MAX 6U
#define ENVELOPE_MAX (128U*1024U)
typedef struct {size_t offset,length;} span;
typedef struct {char *data;size_t length;} owned;
typedef struct {vr_analysis_text original;size_t length,index;bool in_head;} candidate;

static bool white(UChar32 cp) {
    return (cp>=9 && cp<=13)||cp==32||cp==0x85||cp==0xa0||cp==0x1680||
        (cp>=0x2000&&cp<=0x200a)||cp==0x2028||cp==0x2029||cp==0x202f||
        cp==0x205f||cp==0x3000;
}
static vr_analysis_text trim(vr_analysis_text t) {
    int32_t l=0,r=(int32_t)t.length;
    while (l<r) {int32_t n=l;UChar32 c;U8_NEXT((const uint8_t*)t.data,n,r,c);if(!white(c))break;l=n;}
    while (r>l) {int32_t n=r;UChar32 c;U8_PREV((const uint8_t*)t.data,l,n,c);if(!white(c))break;r=n;}
    return (vr_analysis_text){t.data+l,(size_t)(r-l)};
}
static bool scalars(vr_analysis_text t,size_t bound,size_t *count) {
    if (!t.data || t.length>bound || t.length>INT32_MAX) return false;
    size_t n=0;
    for(int32_t i=0;i<(int32_t)t.length;){UChar32 c;U8_NEXT((const uint8_t*)t.data,i,(int32_t)t.length,c);if(c<0)return false;n++;}
    *count=n;return true;
}
static bool equal(vr_analysis_text t,const char *s) {
    return t.length==strlen(s)&&!memcmp(t.data,s,t.length);
}
static bool brand(vr_analysis_text t) {
    static const char b[]="videoroll";
    if(t.length!=sizeof(b)-1U)return false;
    for(size_t i=0;i<t.length;i++){
        unsigned char c=(unsigned char)t.data[i];
        if(c>='A'&&c<='Z')c=(unsigned char)(c+('a'-'A'));
        if(c!=(unsigned char)b[i])return false;
    }
    return true;
}
/* Content analysis tags have stricter rules than final tag resolution:
 * generic/misleading labels always excluded, comma/CR/LF rejected, max6. */
static bool normalize_tag(vr_analysis_text raw,vr_analysis_text *out) {
    raw=trim(raw);size_t at=0;
    while(at<raw.length){
        if(raw.data[at]=='#'){at++;continue;}
        if(raw.length-at>=3U&&!memcmp(raw.data+at,"＃",3U)){at+=3U;continue;}
        break;
    }
    raw=trim((vr_analysis_text){raw.data+at,raw.length-at});
    size_t len=0;
    if(!scalars(raw,SEGMENTS_MAX,&len)||!len||len>20U||
       memchr(raw.data,',',raw.length)||memchr(raw.data,'\n',raw.length)||memchr(raw.data,'\r',raw.length)||
       memmem(raw.data,raw.length,"，",3U)||brand(raw))return false;
    static const char *const forbidden[]={"视频分享","热门","生活记录","记录","分享","原创","首发","独家","自制","独家首发"};
    for(size_t i=0;i<sizeof(forbidden)/sizeof(*forbidden);i++)if(equal(raw,forbidden[i]))return false;
    *out=raw;return true;
}
static owned lower(UCaseMap *map,vr_analysis_text t) {
    UErrorCode e=U_ZERO_ERROR;
    int32_t n=ucasemap_utf8ToLower(map,NULL,0,t.data,(int32_t)t.length,&e);
    if((e!=U_BUFFER_OVERFLOW_ERROR&&U_FAILURE(e))||n<0||n==INT32_MAX)return (owned){NULL,0};
    char *p=malloc((size_t)n+1U);if(!p)return (owned){NULL,0};
    e=U_ZERO_ERROR;int32_t actual=ucasemap_utf8ToLower(map,p,n+1,t.data,(int32_t)t.length,&e);
    if(U_FAILURE(e)||actual<0){free(p);return (owned){NULL,0};}
    return (owned){p,(size_t)actual};
}
static yyjson_val *last(yyjson_val *v,const char *key) {
    yyjson_val *k,*item,*found=NULL;size_t i,n,len=strlen(key);
    yyjson_obj_foreach(v,i,n,k,item)
        if(yyjson_get_len(k)==len&&!memcmp(yyjson_get_str(k),key,len))found=item;
    return found;
}
static vr_analysis_text string(yyjson_val *v) {
    return yyjson_is_str(v)?(vr_analysis_text){yyjson_get_str(v),yyjson_get_len(v)}:
        (vr_analysis_text){NULL,0};
}
static bool qualified(yyjson_val *v,unsigned depth) {
    if(yyjson_is_real(v)){double n=yyjson_get_real(v);if(!isfinite(n)||fabs(n)>1e308)return false;}
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!qualified(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;yyjson_arr_foreach(v,i,n,item)if(!qualified(item,depth+1U))return false;
    }
    return true;
}
static bool contains(owned haystack,owned needle) {
    return needle.length<=haystack.length &&
        (needle.length==0U||memmem(haystack.data,haystack.length,needle.data,needle.length)!=NULL);
}
static int compare_candidates(const void *ap,const void *bp) {
    const candidate *a=ap,*b=bp;
    if(a->in_head!=b->in_head)return a->in_head?-1:1;
    if(a->length!=b->length)return a->length>b->length?-1:1;
    return a->index<b->index?-1:a->index>b->index?1:0;
}
static bool rank(vr_analysis_text title,vr_analysis_text desc,vr_analysis_text transcript,
                 const vr_analysis_text *vocab,size_t count,yyjson_mut_doc *d,yyjson_mut_val *out) {
    UErrorCode e=U_ZERO_ERROR;
    UCaseMap *map=ucasemap_open("root",0,&e);
    candidate *ranked=count?calloc(count,sizeof(*ranked)):NULL;
    size_t head_n=title.length+1U+desc.length,subject_n=head_n+1U+transcript.length;
    char *joined=malloc(subject_n+1U);owned head={0},subject={0};
    bool ok=false;size_t n=0;
    if(U_FAILURE(e)||!map||(count&&!ranked)||!joined)goto done;
    memcpy(joined,title.data,title.length);joined[title.length]=' ';
    memcpy(joined+title.length+1U,desc.data,desc.length);
    joined[head_n]=' ';memcpy(joined+head_n+1U,transcript.data,transcript.length);
    joined[subject_n]=0;
    head=lower(map,(vr_analysis_text){joined,head_n});
    subject=lower(map,(vr_analysis_text){joined,subject_n});
    if(!head.data||!subject.data)goto done;
    for(size_t i=0;i<count;i++){
        size_t chars=0;vr_analysis_text normalized;
        if(!scalars(vocab[i],WORD_MAX,&chars))goto done;
        /* Predicate uses original raw string and returns that same string.
         * analysis_tags is only a validity check, not replacement. */
        if(!normalize_tag(vocab[i],&normalized))continue;
        owned needle=lower(map,vocab[i]);
        if(!needle.data)goto done;
        if(contains(subject,needle))ranked[n++]=(candidate){vocab[i],chars,i,contains(head,needle)};
        free(needle.data);
    }
    if(n>1U)qsort(ranked,n,sizeof(*ranked),compare_candidates);
    if(n>CANDIDATE_MAX)n=CANDIDATE_MAX;
    for(size_t i=0;i<n;i++)
        if(!yyjson_mut_arr_append(out,yyjson_mut_strncpy(d,ranked[i].original.data,ranked[i].original.length)))goto done;
    ok=true;
done:
    if(map)ucasemap_close(map);
    free(ranked);free(joined);free(head.data);free(subject.data);
    return ok;
}
int vr_publication_analysis_prepare(vr_analysis_text title,vr_analysis_text desc,
    vr_analysis_text segments,const vr_analysis_text *vocab,size_t count,
    char **plan_json,const char **detail) {
    if(!plan_json||!detail)return 500;
    *plan_json=NULL;*detail="publication analysis input exceeds qualified bounds";
    size_t unused=0;
    if(!scalars(title,META_MAX,&unused)||!scalars(desc,META_MAX,&unused))return 501;
    yyjson_doc *parsed=NULL;yyjson_mut_doc *out=NULL;
    char *transcript=NULL;size_t bytes=0;
    int status=500;
    if(segments.data){
        if(segments.length>SEGMENTS_MAX){status=502;*detail="publication transcript file exceeds analysis budget";goto done;}
        parsed=yyjson_read(segments.data,segments.length,0);
        if(!parsed){status=400;*detail="invalid publication transcript";goto done;}
        yyjson_val *rows=yyjson_doc_get_root(parsed);
        if(!qualified(rows,0)){status=501;goto done;}
        if(!yyjson_is_arr(rows)){status=400;*detail="publication transcript must contain subtitle segments";goto done;}
        yyjson_val *row;size_t i,n;
        yyjson_arr_foreach(rows,i,n,row){vr_analysis_text t=string(last(row,"text"));if(t.data)bytes+=t.length+1U;}
        transcript=malloc(bytes+1U);
        if(!transcript)goto memory;
        size_t at=0;
        yyjson_arr_foreach(rows,i,n,row){
            vr_analysis_text t=string(last(row,"text"));if(!t.data)continue;
            memcpy(transcript+at,t.data,t.length);at+=t.length;transcript[at++]='\n';
        }
        transcript[bytes]=0;
    }else{transcript=malloc(1);if(!transcript)goto memory;transcript[0]=0;}
    vr_analysis_text full={transcript,bytes};
    bool empty=trim(full).length==0U;
    bool skip=!title.length&&!desc.length&&empty;
    const char *source=empty?"metadata_only":"full_subtitle";
    out=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=out?yyjson_mut_obj(out):NULL;
    if(!root||!yyjson_mut_obj_add_bool(out,root,"skip",skip)||!yyjson_mut_obj_add_str(out,root,"source",source))goto memory;
    if(!skip){
        if(count>VOCAB_MAX||(count&&!vocab)){status=501;goto done;}
        for(size_t i=0;i<count;i++)if(!scalars(vocab[i],WORD_MAX,&unused)){status=501;goto done;}
        span chunks[CHUNK_MAX];size_t nr=0,from=0,chars=0;
        for(int32_t i=0;i<(int32_t)bytes;){
            if(chars==CHUNK_CHARS){
                chunks[nr++]=(span){from,(size_t)i-from};
                if(nr==CHUNK_MAX){status=502;*detail="publication transcript exceeds full-analysis budget";goto done;}
                from=(size_t)i;chars=0;
            }
            UChar32 cp;U8_NEXT((const uint8_t*)transcript,i,(int32_t)bytes,cp);if(cp<0){status=400;*detail="invalid publication transcript";goto done;}
            chars++;
        }
        if(chars)chunks[nr++]=(span){from,bytes-from};
        yyjson_mut_val *ranges=yyjson_mut_arr(out),*candidates=yyjson_mut_arr(out);
        if(!ranges||!candidates||
           !yyjson_mut_obj_add_val(out,root,"transcript",yyjson_mut_strncpy(out,transcript,bytes))||
           !yyjson_mut_obj_add_val(out,root,"chunks",ranges)||
           !yyjson_mut_obj_add_val(out,root,"candidates",candidates))goto memory;
        for(size_t i=0;i<nr;i++){
            yyjson_mut_val *r=yyjson_mut_arr(out);
            if(!r||!yyjson_mut_arr_append(r,yyjson_mut_uint(out,(uint64_t)chunks[i].offset))||
               !yyjson_mut_arr_append(r,yyjson_mut_uint(out,(uint64_t)chunks[i].length))||
               !yyjson_mut_arr_append(ranges,r))goto memory;
        }
        if(!rank(title,desc,full,vocab,count,out,candidates))goto memory;
    }
    yyjson_mut_doc_set_root(out,root);*plan_json=yyjson_mut_write(out,0,NULL);
    if(!*plan_json)goto memory;
    status=200;*detail=NULL;goto done;
memory:
    status=500;*detail="publication analysis allocation failed";
done:
    free(transcript);yyjson_doc_free(parsed);yyjson_mut_doc_free(out);return status;
}
int vr_publication_analysis_response(vr_analysis_text envelope,char **result_json,const char **detail) {
    if(!result_json||!detail)return 500;
    *result_json=NULL;*detail="publication analysis input exceeds qualified bounds";
    if(!envelope.data||envelope.length>ENVELOPE_MAX)return 501;
    yyjson_doc *outer=yyjson_read(envelope.data,envelope.length,0),*inner=NULL;
    yyjson_mut_doc *out=NULL;UCaseMap *map=NULL;
    owned seen[TAG_MAX]={0};size_t nr=0;
    int status=502;
    if(!outer){*detail="publication content analysis response JSON invalid";goto done;}
    yyjson_val *root=yyjson_doc_get_root(outer);
    if(!qualified(root,0)){status=501;goto done;}
    yyjson_val *choices=last(root,"choices");
    yyjson_val *choice=yyjson_is_obj(choices)?last(choices,"0"):yyjson_arr_get(choices,0);
    vr_analysis_text content=string(last(last(choice,"message"),"content"));
    if(content.data)inner=yyjson_read(content.data,content.length,0);
    if(!inner){*detail="invalid publication content analysis JSON";goto done;}
    yyjson_val *value=yyjson_doc_get_root(inner);
    if(!qualified(value,0)){status=501;goto done;}
    vr_analysis_text summary=string(last(value,"summary"));
    size_t len=0;
    if(!summary.data||!(summary=trim(summary)).length||
       !scalars(summary,ENVELOPE_MAX,&len)||len>1200U){*detail="invalid publication content summary";goto done;}
    out=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *result=out?yyjson_mut_obj(out):NULL,*tags=out?yyjson_mut_arr(out):NULL;
    UErrorCode e=U_ZERO_ERROR;map=ucasemap_open("root",0,&e);
    if(U_FAILURE(e)||!map||!result||!tags||
       !yyjson_mut_obj_add_val(out,result,"summary",yyjson_mut_strncpy(out,summary.data,summary.length))||
       !yyjson_mut_obj_add_val(out,result,"tags",tags))goto memory;
    yyjson_val *tag;size_t i,n;
    yyjson_arr_foreach(last(value,"tags"),i,n,tag){
        vr_analysis_text t=string(tag),normalized;
        if(!t.data||!normalize_tag(t,&normalized))continue;
        owned key=lower(map,normalized);if(!key.data)goto memory;
        bool duplicate=false;
        for(size_t k=0;k<nr;k++)if(seen[k].length==key.length&&!memcmp(seen[k].data,key.data,key.length))duplicate=true;
        if(duplicate){free(key.data);continue;}
        seen[nr++]=key;
        if(!yyjson_mut_arr_append(tags,yyjson_mut_strncpy(out,normalized.data,normalized.length)))goto memory;
        if(nr==TAG_MAX)break;
    }
    yyjson_mut_doc_set_root(out,result);*result_json=yyjson_mut_write(out,0,NULL);
    if(!*result_json)goto memory;
    status=200;*detail=NULL;goto done;
memory:
    status=500;*detail="publication analysis allocation failed";
done:
    for(size_t k=0;k<nr;k++)free(seen[k].data);
    if(map)ucasemap_close(map);
    yyjson_mut_doc_free(out);yyjson_doc_free(inner);yyjson_doc_free(outer);
    return status;
}
