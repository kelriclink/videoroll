#define _POSIX_C_SOURCE 200809L
#include "videoroll/egress_policy.h"
#include "yyjson.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* The implementation intentionally has no socket(), getaddrinfo(),
 * curl_easy_* or request transport. CURLU parses URL strings only. */
static bool reject(vr_egress_rejection *r,unsigned int status,const char *detail){
    if(r){r->status=status;r->detail=detail;}return false;
}
static void clear(vr_egress_rejection *r){if(r){r->status=0;r->detail=NULL;}}
static bool prefix4(uint32_t ip,uint32_t net,unsigned int bits){
    const uint32_t mask=UINT32_MAX<<(32U-bits);return (ip&mask)==(net&mask);
}
static bool public4(const struct in_addr *addr){
    static const struct {uint32_t net;unsigned int bits;} deny[]={
      {0x00000000U,8},{0x0a000000U,8},{0x64400000U,10},{0x7f000000U,8},
      {0xa9fe0000U,16},{0xac100000U,12},{0xc0000000U,24},{0xc0000200U,24},
      {0xc0586300U,24},{0xc0a80000U,16},{0xc6120000U,15},{0xc6336400U,24},
      {0xcb007100U,24},{0xe0000000U,4},{0xf0000000U,4}};
    uint32_t ip=ntohl(addr->s_addr);
    for(size_t i=0;i<sizeof(deny)/sizeof(deny[0]);i++)if(prefix4(ip,deny[i].net,deny[i].bits))return false;
    return true;
}
static bool prefix6(const struct in6_addr *ip,const unsigned char *net,unsigned int bits){
    unsigned int full=bits/8U,partial=bits%8U;
    if(memcmp(ip->s6_addr,net,full)!=0)return false;
    if(!partial)return true;
    unsigned char mask=(unsigned char)(0xffU<<(8U-partial));
    return (ip->s6_addr[full]&mask)==(net[full]&mask);
}
static bool public6(const struct in6_addr *ip){
    if(IN6_IS_ADDR_V4MAPPED(ip)){
        struct in_addr v4;memcpy(&v4,ip->s6_addr+12U,4U);return public4(&v4);
    }
    if((ip->s6_addr[0]&0xe0U)!=0x20U)return false;
    /* No weaker than original Rust; additionally deny the whole IETF
     * protocol-assignment 2001::/23 and 3fff::/20 documentation range.
     * Re-review IANA registry before any future transport enablement. */
    static const struct {unsigned char net[16];unsigned int bits;} deny[]={
      {{0x20,0x01,0x00},23},{{0x20,0x01,0x0d,0xb8},32},
      {{0x20,0x02},16},{{0x3f,0xff,0x00},20}};
    for(size_t i=0;i<sizeof(deny)/sizeof(deny[0]);i++)if(prefix6(ip,deny[i].net,deny[i].bits))return false;
    return true;
}
bool vr_egress_public_address(const struct sockaddr_storage *storage){
    if(!storage)return false;
    if(storage->ss_family==AF_INET){
        struct sockaddr_in a;memcpy(&a,storage,sizeof(a));return public4(&a.sin_addr);
    }
    if(storage->ss_family==AF_INET6){
        struct sockaddr_in6 a;memcpy(&a,storage,sizeof(a));
        return a.sin6_scope_id==0U&&public6(&a.sin6_addr);
    }
    return false;
}
static bool literal(const char *host,uint16_t port,struct sockaddr_storage *out){
    memset(out,0,sizeof(*out));
    struct sockaddr_in v4={.sin_family=AF_INET,.sin_port=htons(port)};
    if(inet_pton(AF_INET,host,&v4.sin_addr)==1){memcpy(out,&v4,sizeof(v4));return true;}
    struct sockaddr_in6 v6={.sin6_family=AF_INET6,.sin6_port=htons(port)};
    if(inet_pton(AF_INET6,host,&v6.sin6_addr)==1){memcpy(out,&v6,sizeof(v6));return true;}
    return false;
}
static bool same_address(const struct sockaddr_storage *,const struct sockaddr_storage *);
static bool ascii_alnum(unsigned char c){return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');}
static bool hostname(const char *name){
    size_t n=strlen(name);if(!n||n>VR_EGRESS_HOST_LIMIT)return false;
    /* Canonical DNS labels only. Reject zone/percent/ambiguous numeric
     * forms before future resolution. A single label isn't a public name. */
    size_t label=0;bool dot=false,alpha=false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)name[i];
        if(c=='.'){
            if(!label||label>63U||name[i-1U]=='-')return false;
            dot=true;label=0;
        }else{
            if(!ascii_alnum(c)&&c!='-')return false;
            if(!label&&c=='-')return false;
            if((c>='a'&&c<='z')||(c>='A'&&c<='Z'))alpha=true;
            ++label;if(label>63U)return false;
        }
    }
    return dot&&alpha&&(label==0U||name[n-1U]!='-');
}
static bool no_ambiguous_bytes(const char *s,size_t n){
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)s[i];
        /* Policy deliberately stricter than WHATWG normalization. A future
         * transport must never reparse a differently interpreted URL. */
        if(c<=0x20U||c>=0x7fU||c=='\\')return false;
    }
    return true;
}
bool vr_egress_target_candidate(const char *raw,size_t length,vr_egress_target *out,vr_egress_rejection *error){
    if(out)memset(out,0,sizeof(*out));
    if(!raw||!out||!length||length>VR_EGRESS_URL_LIMIT)
        return reject(error,403,"egress URL length is invalid");
    if(!no_ambiguous_bytes(raw,length))return reject(error,403,"egress URL is invalid");
    char *text=malloc(length+1U);if(!text)return reject(error,500,"egress policy allocation failed");
    memcpy(text,raw,length);text[length]=0;
    bool https=length>=8U&&!strncasecmp(text,"https://",8U),http=length>=7U&&!strncasecmp(text,"http://",7U);
    bool ok=false;char *scheme=NULL,*host=NULL,*port=NULL,*zone=NULL,*fragment=NULL,*normalized=NULL;CURLU *url=NULL;
    const char *why="egress URL is invalid";
    if(!http&&!https){why="egress URL scheme must be HTTP or HTTPS";goto done;}
    if(strchr(text,'#')){why="egress URL userinfo or fragment is not allowed";goto done;}
    const char *authority=text+(https?8U:7U);size_t authlen=strcspn(authority,"/?");
    if(!authlen){why="egress URL hostname is required";goto done;}
    if(memchr(authority,'@',authlen)){why="egress URL userinfo or fragment is not allowed";goto done;}
    if(memchr(authority,'%',authlen)){why="egress URL has an invalid hostname";goto done;}
    char raw_host[VR_EGRESS_HOST_LIMIT+1U]={0};
    const char *host_start=authority,*host_end=authority+authlen,*port_start=NULL;
    if(*authority=='['){
        const char *close=memchr(authority,']',authlen);
        if(!close||close==authority+1)goto done;
        host_start=authority+1;host_end=close;
        if(close+1<authority+authlen){if(close[1]!=':')goto done;port_start=close+2;}
    }else{
        const char *colon=memchr(authority,':',authlen);
        if(colon){host_end=colon;port_start=colon+1;}
    }
    size_t hn=(size_t)(host_end-host_start);
    if(!hn||hn>VR_EGRESS_HOST_LIMIT){why="egress URL hostname is required";goto done;}
    memcpy(raw_host,host_start,hn);
    uint16_t required=https?443U:80U;
    if(port_start){
        size_t pn=(size_t)(authority+authlen-port_start);
        const char *want=https?"443":"80";
        if(pn!=strlen(want)||memcmp(port_start,want,pn)){why="egress URL port is not allowed";goto done;}
    }
    struct sockaddr_storage raw_address;
    bool raw_literal=literal(raw_host,required,&raw_address);
    if((!raw_literal&&!hostname(raw_host))||(*authority=='['&&(!raw_literal||raw_address.ss_family!=AF_INET6))){
        why="egress URL has an invalid hostname";goto done;
    }
    if(raw_literal&&!vr_egress_public_address(&raw_address)){why="egress DNS resolution returned a non-global address";goto done;}
    url=curl_url();
    if(!url||curl_url_set(url,CURLUPART_URL,text,CURLU_DISALLOW_USER)!=CURLUE_OK||
       curl_url_get(url,CURLUPART_SCHEME,&scheme,0U)!=CURLUE_OK||
       curl_url_get(url,CURLUPART_HOST,&host,0U)!=CURLUE_OK||
       curl_url_get(url,CURLUPART_PORT,&port,CURLU_DEFAULT_PORT)!=CURLUE_OK)goto done;
    (void)curl_url_get(url,CURLUPART_ZONEID,&zone,CURLU_GET_EMPTY);
    (void)curl_url_get(url,CURLUPART_FRAGMENT,&fragment,CURLU_GET_EMPTY);
    if(zone||fragment||strcmp(scheme,https?"https":"http")||strcmp(port,https?"443":"80")){
        why="egress URL is invalid";goto done;
    }
    char parsed_host[VR_EGRESS_HOST_LIMIT+1U]={0};size_t ph=strlen(host);
    if(ph>=2U&&host[0]=='['&&host[ph-1U]==']'){
        if(ph-2U>VR_EGRESS_HOST_LIMIT)goto done;
        memcpy(parsed_host,host+1U,ph-2U);
    }else{
        if(ph>VR_EGRESS_HOST_LIMIT)goto done;
        memcpy(parsed_host,host,ph);
    }
    struct sockaddr_storage parsed_address;
    bool parsed_literal=literal(parsed_host,required,&parsed_address);
    if(raw_literal!=parsed_literal||(!raw_literal&&strcasecmp(raw_host,parsed_host))){
        why="egress URL has an invalid hostname";goto done;
    }
    if(raw_literal){
        if(!vr_egress_public_address(&parsed_address)||!same_address(&raw_address,&parsed_address)){
            why="egress DNS resolution returned a non-global address";goto done;
        }
    }
    if(curl_url_get(url,CURLUPART_URL,&normalized,0U)!=CURLUE_OK||strlen(normalized)>VR_EGRESS_URL_LIMIT)goto done;
    strcpy(out->canonical_url,normalized);strcpy(out->host,parsed_host);out->port=required;out->https=https;out->literal=parsed_literal;
    if(parsed_literal)out->address=parsed_address;
    ok=true;
done:
    curl_free(scheme);curl_free(host);curl_free(port);curl_free(zone);curl_free(fragment);curl_free(normalized);
    if(url)curl_url_cleanup(url);
    free(text);
    if(ok){clear(error);return true;}return reject(error,403,why);
}
static bool same_address(const struct sockaddr_storage *a,const struct sockaddr_storage *b){
    if(a->ss_family!=b->ss_family)return false;
    if(a->ss_family==AF_INET){
        struct sockaddr_in x,y;memcpy(&x,a,sizeof(x));memcpy(&y,b,sizeof(y));
        return x.sin_port==y.sin_port&&x.sin_addr.s_addr==y.sin_addr.s_addr;
    }
    if(a->ss_family==AF_INET6){
        struct sockaddr_in6 x,y;memcpy(&x,a,sizeof(x));memcpy(&y,b,sizeof(y));
        return x.sin6_port==y.sin6_port&&x.sin6_scope_id==y.sin6_scope_id&&memcmp(&x.sin6_addr,&y.sin6_addr,16U)==0;
    }
    return false;
}
static uint16_t address_port(const struct sockaddr_storage *a){
    if(a->ss_family==AF_INET){struct sockaddr_in x;memcpy(&x,a,sizeof(x));return ntohs(x.sin_port);}
    if(a->ss_family==AF_INET6){struct sockaddr_in6 x;memcpy(&x,a,sizeof(x));return ntohs(x.sin6_port);}
    return 0;
}
bool vr_egress_validate_answers(const vr_egress_target *target,const struct sockaddr_storage *answers,size_t n,
                                struct sockaddr_storage *selected,vr_egress_rejection *error){
    if(selected)memset(selected,0,sizeof(*selected));
    if(!target||!answers||!selected||!n)return reject(error,403,"egress DNS resolution returned no addresses");
    if(n>VR_EGRESS_ADDRESS_LIMIT)return reject(error,403,"egress DNS resolution returned too many addresses");
    /* A syntactic candidate must be unchanged at this stage. Reparse only
     * offline, ensuring the caller cannot accidentally use a mutable host
     * or port different from the canonical URL. */
    vr_egress_target checked;
    size_t length=strnlen(target->canonical_url,sizeof(target->canonical_url));
    if(length==sizeof(target->canonical_url)||!vr_egress_target_candidate(target->canonical_url,length,&checked,error)||
       checked.port!=target->port||checked.https!=target->https||checked.literal!=target->literal||
       strnlen(target->host,sizeof(target->host))==sizeof(target->host)||strcmp(checked.host,target->host)||
       (checked.literal&&!same_address(&checked.address,&target->address)))
        return reject(error,403,"egress URL is invalid");
    for(size_t i=0;i<n;i++){
        if(!vr_egress_public_address(&answers[i])||address_port(&answers[i])!=checked.port)
            return reject(error,403,"egress DNS resolution returned a non-global address");
        if(checked.literal&&!same_address(&checked.address,&answers[i]))
            return reject(error,403,"egress literal address mismatch");
    }
    *selected=answers[0];clear(error);return true;
}
static bool same_key(yyjson_val *key,const char *name){
    size_t n=strlen(name);return yyjson_is_str(key)&&yyjson_get_len(key)==n&&!memcmp(yyjson_get_str(key),name,n);
}
static bool unsigned_value(yyjson_val *v,uint64_t *num){
    if(yyjson_is_uint(v)){*num=yyjson_get_uint(v);return true;}
    if(yyjson_is_sint(v)&&yyjson_get_sint(v)>=0){*num=(uint64_t)yyjson_get_sint(v);return true;}
    return false;
}
static bool tchar(unsigned char c){return ascii_alnum(c)||strchr("!#$%&'*+-.^_`|~",(int)c)!=NULL;}
static bool header_value(const char *s,size_t n){
    for(size_t i=0;i<n;i++){unsigned char c=(unsigned char)s[i];if(c==0||c==0x7fU||(c<0x20U&&c!='\t'))return false;}
    return true;
}
static void trimmed(const char **s,size_t *n){
    while(*n&&((*s)[0]==' '||(*s)[0]=='\t')){++*s;--*n;}
    while(*n&&((*s)[*n-1U]==' '||(*s)[*n-1U]=='\t'))--*n;
}
static bool headers(yyjson_val *raw,vr_egress_request *r,vr_egress_rejection *error){
    strcpy(r->headers[0].name,"accept");strcpy(r->headers[0].value,"application/json, text/html;q=0.9, text/plain;q=0.8, */*;q=0.1");
    strcpy(r->headers[1].name,"user-agent");strcpy(r->headers[1].value,"VideoRoll-Egress-Gateway/1.0");r->headers_count=2;
    if(!raw)return true;
    if(!yyjson_is_obj(raw))return reject(error,422,"invalid egress request JSON");
    /* Future transport may need other original harmless custom headers;
     * this dormant stage admits only three unambiguous names. Drop all
     * others, never forward user credentials or forwarding/override data. */
    size_t i,max;yyjson_val *k,*v;
    if(yyjson_obj_size(raw)>VR_EGRESS_HEADER_LIMIT)return reject(error,422,"egress request header count exceeds policy limit");
    yyjson_obj_foreach(raw,i,max,k,v){
        if(!yyjson_is_str(v))return reject(error,422,"invalid egress request JSON");
        const char *name=yyjson_get_str(k),*value=yyjson_get_str(v);
        size_t n=yyjson_get_len(k),len=yyjson_get_len(v);
        if(!header_value(name,n)||!header_value(value,len))return reject(error,403,"egress request contains an invalid header");
        trimmed(&name,&n);trimmed(&value,&len);
        if(!n||!len)continue;
        for(size_t j=0;j<n;j++)if(!tchar((unsigned char)name[j]))return reject(error,403,"egress request contains an invalid header");
        const char *key=NULL;size_t slot=0;
        if(n==6U&&!strncasecmp(name,"accept",n)){key="accept";slot=0;}
        else if(n==10U&&!strncasecmp(name,"user-agent",n)){key="user-agent";slot=1;}
        else if(n==15U&&!strncasecmp(name,"accept-language",n)){key="accept-language";slot=2;}
        if(!key)continue;
        if(len>1024U)return reject(error,403,"egress request contains an invalid header");
        /* Reject repeated normalized caller header rather than relying on
         * parser/map overwrite order across languages. */
        size_t prior=0;yyjson_val *pk,*pv;
        yyjson_obj_foreach(raw,prior,max,pk,pv){
            if(prior>=i)break;
            const char *old=yyjson_get_str(pk);size_t old_n=yyjson_get_len(pk);trimmed(&old,&old_n);
            if(old_n==n&&!strncasecmp(old,name,n))return reject(error,403,"egress request contains an invalid header");
        }
        strcpy(r->headers[slot].name,key);
        memcpy(r->headers[slot].value,value,len);r->headers[slot].value[len]=0;
        if(slot>=r->headers_count)r->headers_count=slot+1U;
    }
    return true;
}
bool vr_egress_request_candidate(const char *bytes,size_t len,vr_egress_request *r,vr_egress_rejection *error){
    if(r)memset(r,0,sizeof(*r));
    if(len>VR_EGRESS_BODY_LIMIT)return reject(error,413,"egress request body is too large");
    if(!bytes||!r)return reject(error,422,"invalid egress request JSON");
    yyjson_doc *doc=yyjson_read(bytes,len,0);if(!doc)return reject(error,422,"invalid egress request JSON");
    yyjson_val *root=yyjson_doc_get_root(doc),*url=NULL,*raw_headers=NULL;
    bool ok=false;unsigned int present=0;
    r->timeout_seconds=20;r->max_bytes=500000;r->redirects=5;
    if(!yyjson_is_obj(root)){reject(error,422,"invalid egress request JSON");goto done;}
    size_t i,max;yyjson_val *k,*v;
    yyjson_obj_foreach(root,i,max,k,v){
        unsigned int bit=0;
        if(same_key(k,"url")){bit=1U;url=v;if(!yyjson_is_str(v)){reject(error,422,"invalid egress request JSON");goto done;}}
        else if(same_key(k,"timeout")){bit=2U;if(!yyjson_is_num(v)){reject(error,422,"invalid egress request JSON");goto done;}r->timeout_seconds=yyjson_get_num(v);}
        else if(same_key(k,"max_bytes")){bit=4U;uint64_t n;if(!unsigned_value(v,&n)){reject(error,422,"invalid egress request JSON");goto done;}if(n>UINT32_MAX){reject(error,422,"egress request limits are invalid");goto done;}r->max_bytes=(uint32_t)n;}
        else if(same_key(k,"redirects")){bit=8U;uint64_t n;if(!unsigned_value(v,&n)||n>UINT8_MAX){reject(error,422,"invalid egress request JSON");goto done;}r->redirects=(uint8_t)n;}
        else if(same_key(k,"headers")){bit=16U;raw_headers=v;if(!yyjson_is_obj(v)){reject(error,422,"invalid egress request JSON");goto done;}}
        if(bit&&present&bit){reject(error,422,"invalid egress request JSON");goto done;}present|=bit;
    }
    if(!url){reject(error,422,"invalid egress request JSON");goto done;}
    if(!yyjson_get_len(url)||yyjson_get_len(url)>VR_EGRESS_URL_LIMIT){reject(error,422,"invalid egress request URL length");goto done;}
    if(!isfinite(r->timeout_seconds)||r->timeout_seconds<0.1||r->timeout_seconds>60.0||
       !r->max_bytes||r->max_bytes>2000000U||r->redirects>5U){
        reject(error,422,"egress request limits are invalid");goto done;
    }
    if(!headers(raw_headers,r,error))goto done;
    ok=vr_egress_target_candidate(yyjson_get_str(url),yyjson_get_len(url),&r->target,error);
done:
    yyjson_doc_free(doc);if(!ok)memset(r,0,sizeof(*r));return ok;
}
