#include "videoroll/subtitle_caption_selection.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define INPUT_MAX (8U*1024U*1024U)
#define MAX_NODES 1000000U
#define MAX_TRACKS 10000U
#define MAX_LANGUAGE 512U
typedef struct {const char *s;size_t n;} span;
typedef struct {span key; yyjson_val *value; size_t ordinal;} member;

static int fail(vr_error *e,int status,const char *detail){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);
    return status;
}
static span string(yyjson_val *v){
    return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};
}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static int compare(span a,span b,bool fold){
    size_t n=a.n<b.n?a.n:b.n;
    for(size_t i=0;i<n;++i){
        unsigned char x=(unsigned char)a.s[i],y=(unsigned char)b.s[i];
        if(fold){x=lower(x);y=lower(y);}
        if(x!=y)return x<y?-1:1;
    }
    return a.n==b.n?0:a.n<b.n?-1:1;
}
static bool eq(span a,const char *b){return a.s&&compare(a,(span){b,strlen(b)},false)==0;}
static yyjson_val *last(yyjson_val *row,const char *name){
    yyjson_val *key,*item,*result=NULL;size_t i,n;
    if(yyjson_is_obj(row)){yyjson_obj_foreach(row,i,n,key,item)if(eq(string(key),name))result=item;}
    return result;
}
/* Qualify the entire parsed Value, including ignored and duplicate fields.
 * Restrict numeric representations to bounded serde-compatible integers and
 * short decimals; no numeric values participate in track policy. */
static bool number(yyjson_val *v){
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0U,digits=0U,fraction=0U;
    uint64_t magnitude=0U;bool negative=false,decimal=false;
    if(!s||!n)return false;
    if(s[i]=='-'){negative=true;++i;}
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!decimal&&digits){decimal=true;continue;}
        if(c<'0'||c>'9')return false;
        unsigned int d=(unsigned int)(c-'0');
        if(magnitude>(UINT64_MAX-d)/10U||++digits>20U)return false;
        magnitude=magnitude*10U+d;if(decimal)++fraction;
    }
    return digits&&(!decimal||(digits<=15U&&fraction))&&
        (decimal||!negative||magnitude<=UINT64_C(9223372036854775808));
}
static bool qualify(yyjson_val *v,unsigned int depth,size_t *nodes){
    if(++*nodes>MAX_NODES)return false;
    if(yyjson_is_raw(v))return number(v);
    if(!yyjson_is_obj(v)&&!yyjson_is_arr(v))return true;
    if(depth>=127U)return false;
    yyjson_val *key,*item;size_t i,n;
    if(yyjson_is_obj(v)){yyjson_obj_foreach(v,i,n,key,item){if(!qualify(item,depth+1U,nodes))return false;}}
    else{yyjson_arr_foreach(v,i,n,item){if(!qualify(item,depth+1U,nodes))return false;}}
    return true;
}
/* Original normalize: Unicode trim, underscore to hyphen, remove empty
 * split components, then ASCII-only lower. Interior whitespace and NUL
 * are not silently discarded. */
static size_t normalize(span s,char out[MAX_LANGUAGE+1U]){
    int32_t begin=0,end=0;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 cp;
        U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);
        if(!u_isUWhiteSpace(cp)){if(end==0)begin=at;end=i;}
    }
    size_t n=0U;bool separator=false;
    for(int32_t i=begin;i<end;++i){
        unsigned char c=(unsigned char)s.s[i];
        if(c=='-'||c=='_'){if(n)separator=true;continue;}
        if(separator){out[n++]='-';separator=false;}
        out[n++]=(char)lower(c);
    }
    out[n]='\0';return n;
}
static bool blank(span s){
    for(int32_t i=0;i<(int32_t)s.n;){UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);if(!u_isUWhiteSpace(c))return false;}
    return true;
}
static bool contains(span s,const char *literal){
    size_t n=strlen(literal);
    for(size_t i=0;i+n<=s.n;++i)if(!memcmp(s.s+i,literal,n))return true;
    return false;
}
static bool legal(span k){
    if(!k.n||k.n>64U||compare(k,(span){"live_chat",9U},true)==0)return false;
    for(size_t i=0;i<k.n;++i){
        unsigned char c=lower((unsigned char)k.s[i]);
        if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'||c=='_'))return false;
    }
    return true;
}
static bool track(yyjson_val *v){
    yyjson_val *item;size_t i,n;
    if(yyjson_is_arr(v)){yyjson_arr_foreach(v,i,n,item){if(yyjson_is_obj(item)&&yyjson_obj_size(item)>0U)return true;}}
    return false;
}
static int member_cmp(const void *aa,const void *bb){
    const member *a=aa,*b=bb;int c=compare(a->key,b->key,false);
    return c?c:(a->ordinal==b->ordinal?0:a->ordinal<b->ordinal?-1:1);
}
/* Reconstruct serde BTreeMap's duplicate-last and raw ascending key order
 * before checking whether the surviving entry is a track. */
static int tracks(yyjson_val *info,const char *field,member **out,size_t *count){
    *out=NULL;*count=0U;
    yyjson_val *obj=last(info,field);
    if(!yyjson_is_obj(obj))return 200;
    size_t n=yyjson_obj_size(obj);if(!n)return 200;
    if(n>MAX_TRACKS)return 503;
    member *m=malloc(n*sizeof(*m));if(!m)return 500;
    yyjson_val *key,*value;size_t i,size;
    yyjson_obj_foreach(obj,i,size,key,value)m[i]=(member){string(key),value,i};
    qsort(m,n,sizeof(*m),member_cmp);
    size_t j=0U;
    for(i=0;i<n;++i){
        if(i+1U<n&&compare(m[i].key,m[i+1U].key,false)==0)continue;
        if(legal(m[i].key)&&track(m[i].value))m[j++]=m[i];
    }
    *out=m;*count=j;return 200;
}
static size_t split(span s,span *parts){
    size_t n=0U,start=0U;
    for(size_t i=0;i<=s.n;++i)if(i==s.n||s.s[i]=='-'){
        parts[n++]=(span){s.s+start,i-start};start=i+1U;
    }
    return n;
}
static int score(span key,span target){
    char cbuf[MAX_LANGUAGE+1U];size_t cn=normalize(key,cbuf);
    span c={cbuf,cn};
    if(!cn||!target.n)return -1;
    if(compare(c,target,false)==0)return 0;
    span a[65],b[MAX_LANGUAGE+1U];size_t an=split(c,a),bn=split(target,b);
    if(compare(a[0],b[0],false)!=0)return -1;
    int s=20;if(an==1U)s+=5;if(bn==1U)s-=5;if(contains(c,"-orig"))s+=5;
    size_t overlap=0U;
    for(size_t i=1;i<an&&overlap<2U;++i){
        bool seen=false;
        for(size_t j=1;j<i;++j)if(compare(a[i],a[j],false)==0){seen=true;break;}
        if(seen)continue;
        for(size_t j=1;j<bn;++j)if(compare(a[i],b[j],false)==0){++overlap;break;}
    }
    return s-(int)(2U*overlap)+(int)(an>bn?an-bn:bn-an);
}
static span best(const member *m,size_t n,span target){
    char buf[MAX_LANGUAGE+1U];span norm={buf,normalize(target,buf)},winner={NULL,0U};
    int low=0;
    for(size_t i=0;i<n;++i){
        int s=score(m[i].key,norm);if(s<0)continue;
        /* Raw BTreeMap order resolves equal lowercased raw keys. */
        if(!winner.s||s<low||(s==low&&compare(m[i].key,winner,true)<0)){
            winner=m[i].key;low=s;
        }
    }
    return winner;
}
static span fallback(const member *m,size_t n){
    span winner={NULL,0U};
    for(size_t i=0;i<n;++i){
        char buf[MAX_LANGUAGE+1U];span norm={buf,normalize(m[i].key,buf)};
        if(contains(norm,"-orig"))return m[i].key; /* first raw lexical */
    }
    bool dash=false;size_t length=0U;
    for(size_t i=0;i<n;++i){
        char buf[MAX_LANGUAGE+1U];span norm={buf,normalize(m[i].key,buf)};
        bool d=contains(norm,"-");
        if(!winner.s||d<dash||(d==dash&&(norm.n<length||
           (norm.n==length&&compare(m[i].key,winner,true)<0)))){
            winner=m[i].key;dash=d;length=norm.n;
        }
    }
    return winner;
}
int vr_subtitle_caption_selection(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic metadata exceeds qualified bounds");
    yyjson_doc *doc=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return fail(error,400,"caption metadata invalid");
    yyjson_val *root=yyjson_doc_get_root(doc),*info=last(root,"info");
    span target=string(last(root,"target")),mode=string(last(root,"mode"));
    size_t nodes=0U;int status=503;
    member *manual=NULL,*automatic=NULL;size_t nm=0U,na=0U;
    yyjson_mut_doc *out=NULL;
    span winner={NULL,0U};const char *source=NULL,*reason=NULL;
    if(!info||!target.s||target.n>MAX_LANGUAGE||
       !(eq(mode,"off")||eq(mode,"target")||eq(mode,"auto_source"))||!qualify(root,0U,&nodes))goto done;
    if(eq(mode,"off"))goto encode;
    status=tracks(info,"subtitles",&manual,&nm);if(status!=200)goto done;
    status=tracks(info,"automatic_captions",&automatic,&na);if(status!=200)goto done;
    if(eq(mode,"target")){
        if(blank(target))target=(span){"zh",2U};
        winner=best(manual,nm,target);source="subtitles";reason="target";
        if(!winner.s){winner=best(automatic,na,target);source="automatic_captions";}
    }else{
        static const char *const keys[]={"original_language","default_audio_language","audio_language","language"};
        for(size_t i=0;i<4U&&!winner.s;++i){
            span language=string(last(info,keys[i]));
            if(language.n>MAX_LANGUAGE){status=503;goto done;}
            if(language.s)winner=best(automatic,na,language);
        }
        if(!winner.s)winner=fallback(automatic,na);
        source="automatic_captions";reason="auto_source";
    }
encode:
    out=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *v=out?(winner.s?yyjson_mut_obj(out):yyjson_mut_null(out)):NULL;
    if(!v||(winner.s&&(!yyjson_mut_obj_add_strncpy(out,v,"language",winner.s,winner.n)||
       !yyjson_mut_obj_add_strcpy(out,v,"source",source)||!yyjson_mut_obj_add_strcpy(out,v,"reason",reason)))){
        status=500;goto done;
    }
    yyjson_mut_doc_set_root(out,v);
    *response=yyjson_mut_write(out,0U,NULL);status=*response?200:500;
done:
    free(manual);free(automatic);yyjson_mut_doc_free(out);yyjson_doc_free(doc);
    if(status!=200)return fail(error,status,status==503?"synthetic metadata outside qualified bounds":"unable to select native caption track");
    vr_error_clear(error);return 200;
}
