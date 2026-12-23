#include "videoroll/egress_fetch_contract.h"
#include "yyjson.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

typedef struct {const char *s;size_t n;} slice;
typedef struct {slice name,value;size_t order;} pair;
static bool reject(vr_egress_fetch_error *e,unsigned code,const char *detail){
    if(e)*e=(vr_egress_fetch_error){code,detail};
    return false;
}
static bool bad_json(vr_egress_fetch_error *e){return reject(e,422,"invalid egress request JSON");}
static bool bad_header(vr_egress_fetch_error *e){return reject(e,403,"egress request contains an invalid header");}
static bool no_mem(vr_egress_fetch_error *e){return reject(e,502,"egress fetch failed");}
static char *copy(slice s){
    char *p=malloc(s.n+1U);if(p){memcpy(p,s.s,s.n);p[s.n]=0;}return p;
}
void vr_egress_fetch_clear(vr_egress_fetch_payload *p){
    if(!p)return;
    free(p->url);
    for(size_t i=0;i<p->count;++i){free(p->fields[i].name);free(p->fields[i].value);}
    memset(p,0,sizeof(*p));
}
static slice str(yyjson_val *v){return (slice){yyjson_get_str(v),yyjson_get_len(v)};}
static bool equal(slice v,const char *s){size_t n=strlen(s);return n==v.n&&!memcmp(v.s,s,n);}
static slice trim(slice s){
    const uint8_t *u=(const uint8_t*)s.s;int32_t a=0,z=(int32_t)s.n;
    while(a<z){int32_t i=a;UChar32 cp;U8_NEXT(u,i,z,cp);if(cp<0||!u_isUWhiteSpace(cp))break;a=i;}
    while(a<z){int32_t i=z;UChar32 cp;U8_PREV(u,a,i,cp);if(cp<0||!u_isUWhiteSpace(cp))break;z=i;}
    return (slice){s.s+a,(size_t)(z-a)};
}
static int cmp(slice a,slice b){
    size_t n=a.n<b.n?a.n:b.n;int order=memcmp(a.s,b.s,n);
    return order?order:(a.n>b.n)-(a.n<b.n);
}
static int pair_cmp(const void *a,const void *b){
    const pair *x=a,*y=b;int order=cmp(x->name,y->name);
    if(order)return order;
    return (x->order>y->order)-(x->order<y->order);
}
static unsigned char fold(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static bool token(unsigned char c){
    return (c>='a'&&c<='z')||(c>='0'&&c<='9')||(c&&strchr("!#$%&'*+-.^_`|~",c)!=NULL);
}
static bool contains_crlf(slice s){return memchr(s.s,'\r',s.n)||memchr(s.s,'\n',s.n);}
static bool iequal(slice s,const char *name){
    size_t n=strlen(name);if(n!=s.n)return false;
    for(size_t i=0;i<n;++i)if(fold((unsigned char)s.s[i])!=(unsigned char)name[i])return false;
    return true;
}
static unsigned mask(slice s){
    if(iequal(s,"accept"))return 1U;
    if(iequal(s,"user-agent"))return 2U;
    if(iequal(s,"accept-language"))return 4U;
    return 0U;
}
static unsigned connection_mask(slice value){
    unsigned bits=0;size_t start=0;
    for(size_t i=0;i<=value.n;++i)if(i==value.n||value.s[i]==','){
        bits|=mask(trim((slice){value.s+start,i-start}));start=i+1U;
    }
    return bits;
}
void vr_egress_fetch_safe_headers(vr_egress_fetch_payload *p){
    if(!p)return;
    size_t kept=0;
    for(size_t i=0;i<p->count;++i){
        vr_egress_fetch_field field=p->fields[i];
        unsigned bit=mask((slice){field.name,strlen(field.name)});
        if(!bit||(p->nominated&bit)||strlen(field.value)>1024U){
            free(field.name);free(field.value);
        }else p->fields[kept++]=field;
    }
    for(size_t i=kept;i<p->count;++i)p->fields[i]=(vr_egress_fetch_field){0};
    p->count=kept;
}
static bool forbidden(const char *s){
    static const char *const names[]={"authorization","cookie","host","proxy-authorization",
        "proxy-connection","connection","transfer-encoding","te","upgrade","content-length",
        "x-forwarded-for","x-real-ip","x-videoroll-internal-token","x-videoroll-v2-internal-token"};
    for(size_t i=0;i<sizeof(names)/sizeof(names[0]);++i)if(!strcmp(s,names[i]))return true;
    return false;
}
static bool set(vr_egress_fetch_payload *p,char *name,char *value,vr_egress_fetch_error *e){
    for(size_t i=0;i<p->count;++i)if(!strcmp(name,p->fields[i].name)){
        free(name);free(p->fields[i].value);p->fields[i].value=value;return true;
    }
    if(p->count>=18U){free(name);free(value);return no_mem(e);}
    p->fields[p->count++]=(vr_egress_fetch_field){name,value};return true;
}
static bool literal(vr_egress_fetch_payload *p,const char *name,const char *value,vr_egress_fetch_error *e){
    char *n=copy((slice){name,strlen(name)}),*v=copy((slice){value,strlen(value)});
    if(!n||!v){free(n);free(v);return no_mem(e);}return set(p,n,v,e);
}
static bool headers(yyjson_val *raw,vr_egress_fetch_payload *p,vr_egress_fetch_error *e){
    if(!literal(p,"accept","application/json, text/html;q=0.9, text/plain;q=0.8, */*;q=0.1",e)||
       !literal(p,"user-agent","VideoRoll-Egress-Gateway/1.0",e))return false;
    if(!raw)return true;
    size_t count=yyjson_obj_size(raw);if(!count)return true;
    pair *pairs=calloc(count,sizeof(*pairs));if(!pairs)return no_mem(e);
    size_t i,max;yyjson_val *k,*v;
    yyjson_obj_foreach(raw,i,max,k,v){
        if(!yyjson_is_str(v)){free(pairs);return bad_json(e);}
        pairs[i]=(pair){str(k),str(v),i};
        if(iequal(trim(str(k)),"connection"))p->nominated|=connection_mask(str(v));
    }
    qsort(pairs,count,sizeof(*pairs),pair_cmp);
    bool ok=false;size_t taken=0;
    for(i=0;i<count&&taken<16U;++i){
        /* Serde BTreeMap overwrites exact duplicate keys before iteration. */
        if(i+1U<count&&cmp(pairs[i].name,pairs[i+1U].name)==0)continue;
        ++taken;
        slice name=trim(pairs[i].name),value=trim(pairs[i].value);
        if(!name.n||!value.n)continue;
        char *n=copy(name);if(!n){no_mem(e);goto end;}
        for(size_t j=0;j<name.n;++j)n[j]=(char)fold((unsigned char)n[j]);
        /* Only exact names forbidden; embedded NUL cannot alias one. */
        if(!memchr(n,0,name.n)&&forbidden(n)){free(n);continue;}
        if(contains_crlf(name)||contains_crlf(value)){free(n);bad_header(e);goto end;}
        for(size_t j=0;j<name.n;++j)if(!token((unsigned char)n[j])){free(n);bad_header(e);goto end;}
        /* Original takes 1024 Unicode scalars before HeaderValue::from_str. */
        const uint8_t *u=(const uint8_t*)value.s;int32_t pos=0,z=(int32_t)value.n;
        for(size_t j=0;j<1024U&&pos<z;++j){UChar32 cp;U8_NEXT(u,pos,z,cp);if(cp<0){free(n);bad_header(e);goto end;}}
        value.n=(size_t)pos;
        for(size_t j=0;j<value.n;++j){unsigned char c=(unsigned char)value.s[j];if(c==0x7fU||(c<0x20U&&c!='\t')){free(n);bad_header(e);goto end;}}
        char *out=copy(value);if(!out){free(n);no_mem(e);goto end;}
        if(!set(p,n,out,e))goto end;
    }
    ok=true;
end:
    free(pairs);return ok;
}
static bool unsigned_int(yyjson_val *v,uint64_t *out){
    if(!yyjson_is_raw(v))return false;
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v);
    uint64_t value=0;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)s[i];if(c<'0'||c>'9')return false;
        unsigned int d=(unsigned int)(c-'0');
        if(value>(UINT64_MAX-d)/10U)return false;
        value=value*10U+d;
    }
    *out=value;return n!=0;
}
static bool real_number(yyjson_val *v,double *out){
    if(!yyjson_is_raw(v))return false;
    size_t n=yyjson_get_len(v);char *s=copy((slice){yyjson_get_raw(v),n});
    if(!s)return false;
    yyjson_val result;const char *end=yyjson_read_number(s,&result,0,NULL,NULL);
    bool ok=end==s+n&&yyjson_is_num(&result);
    if(ok)*out=yyjson_get_num(&result);
    free(s);return ok;
}
bool vr_egress_fetch_parse(const char *raw,size_t n,vr_egress_fetch_payload *p,vr_egress_fetch_error *e){
    if(!p)return bad_json(e);
    memset(p,0,sizeof(*p));if(e)*e=(vr_egress_fetch_error){0};
    if(n>32768U)return reject(e,413,"egress request body is too large");
    if(!raw)return bad_json(e);
    yyjson_doc *doc=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);if(!doc)return bad_json(e);
    yyjson_val *root=yyjson_doc_get_root(doc),*f[5]={0};
    bool ok=false;
    if(yyjson_is_obj(root)){
        size_t i,max;yyjson_val *k,*v;
        static const char *const names[]={"url","timeout","max_bytes","redirects","headers"};
        yyjson_obj_foreach(root,i,max,k,v)for(size_t j=0;j<5U;++j)if(equal(str(k),names[j])){
            if(f[j]){bad_json(e);goto done;}f[j]=v;break;
        }
    }else if(yyjson_is_arr(root)){
        size_t i,max;yyjson_val *v;yyjson_arr_foreach(root,i,max,v){if(i>=5U){bad_json(e);goto done;}f[i]=v;}
    }else{bad_json(e);goto done;}
    if(!yyjson_is_str(f[0])||(f[1]&&!yyjson_is_raw(f[1]))||(f[4]&&!yyjson_is_obj(f[4]))){bad_json(e);goto done;}
    p->timeout=20.0;p->max_bytes=500000U;p->redirects=5U;
    if(f[1]&&!real_number(f[1],&p->timeout)){bad_json(e);goto done;}
    uint64_t redirects=5U;
    if((f[2]&&!unsigned_int(f[2],&p->max_bytes))||(f[3]&&!unsigned_int(f[3],&redirects))||redirects>255U){bad_json(e);goto done;}
    p->redirects=(uint8_t)redirects;
    /* Deserialize validates ALL header values before URL/limit checks and
     * sorting/truncating. */
    if(f[4]){size_t i,max;yyjson_val *k,*v;yyjson_obj_foreach(f[4],i,max,k,v){
        (void)k;if(!yyjson_is_str(v)){bad_json(e);goto done;}
    }}
    slice url=str(f[0]);
    if(!url.n||url.n>4096U){reject(e,422,"invalid egress request URL length");goto done;}
    if(!isfinite(p->timeout)||p->timeout<0.1||p->timeout>60.0||p->max_bytes<1U||p->max_bytes>2000000U||p->redirects>5U){
        reject(e,422,"egress request limits are invalid");goto done;
    }
    if(!headers(f[4],p,e))goto done;
    p->url=copy(url);p->url_len=url.n;if(!p->url){no_mem(e);goto done;}
    ok=true;
done:
    yyjson_doc_free(doc);
    if(!ok)vr_egress_fetch_clear(p);
    return ok;
}
