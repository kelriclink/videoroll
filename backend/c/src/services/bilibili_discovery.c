#define _GNU_SOURCE
#include "videoroll/bilibili_discovery.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include "yyjson.h"
#include <curl/curl.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define RANK_CAP (1024U*1024U)
#define PAGE_CAP (256U*1024U)
#define CACHE_CAP (16U*1024U*1024U)
#define PAGE_MAX 50U
#define ROW_MAX (PAGE_MAX*20U)
#define TTL 300
#define FORCE_MIN 60
#define STALE_MAX 3600
static const char note[]="公开活动列表仅供浏览，不代表账号有报名或投稿资格。";
static const char unavailable[]="B站数据暂时不可用";
typedef struct {char *items;const char *source;double time;} rank_cache;
static rank_cache ordinary_rank;
static void rank_clear(rank_cache *c){free(c->items);memset(c,0,sizeof(*c));}
typedef struct {
    struct in_addr pin;char pin_text[16],resolve[64];
    const atomic_bool *cancel,*stopping;int64_t deadline;
} discovery_origin;
struct vr_bili_discovery_authority {unsigned char identity;};
#undef VR_BILI_DISCOVERY_TRUSTED_SOURCE
#if defined(VR_WITH_BILI_DISCOVERY_TRUSTED) && VR_WITH_BILI_DISCOVERY_TRUSTED == 1 && defined(VR_BILI_DISCOVERY_TRUSTED_PIN)
#define VR_BILI_DISCOVERY_TRUSTED_SOURCE 1
/* No producer; separate from browser ingress and creator credentials. */
static vr_bili_discovery_authority discovery_authority_marker;
static rank_cache qualified_rank;
static atomic_flag qualified_busy=ATOMIC_FLAG_INIT;
static unsigned char qualified_catalog_sha[32];
static bool qualified_catalog_known;
static vr_db_pool *qualified_catalog_db;
#endif
void vr_bilibili_discovery_cleanup(void){
    rank_clear(&ordinary_rank);
#if defined(VR_BILI_DISCOVERY_TRUSTED_SOURCE)
    /* Qualified future worker must be joined before global shutdown; never
     * free its cache if a still-owned invocation is using it. */
    if(!atomic_flag_test_and_set(&qualified_busy)){
        rank_clear(&qualified_rank);qualified_catalog_known=false;qualified_catalog_db=NULL;
        memset(qualified_catalog_sha,0,sizeof(qualified_catalog_sha));
        atomic_flag_clear(&qualified_busy);
    }
#endif
}
static bool stopped(const atomic_bool *flag){return flag&&atomic_load(flag);}
static int64_t mono(void){struct timespec t;return clock_gettime(CLOCK_MONOTONIC,&t)==0?t.tv_sec*1000LL+t.tv_nsec/1000000LL:-1;}
static bool discovery_stopped(const atomic_bool *flag,const discovery_origin *origin){
    if(stopped(flag))return true;
    if(!origin)return false;
    int64_t now=mono();
    return !origin->cancel||!origin->stopping||atomic_load(origin->cancel)||atomic_load(origin->stopping)||
        now<0||now>=origin->deadline;
}
static double epoch(void){struct timespec t;return clock_gettime(CLOCK_REALTIME,&t)==0?(double)t.tv_sec+(double)t.tv_nsec/1e9:0;}
static bool iso(double e,bool micros,char out[48]){
    if(!isfinite(e)||e<0||e>253402300799.0)return false;
    int64_t us=(int64_t)(e*1000000.0);
    time_t sec=(time_t)(us/1000000LL);
    struct tm t;
    if(!gmtime_r(&sec,&t))return false;
    char base[32];
    if(!strftime(base,sizeof(base),"%Y-%m-%dT%H:%M:%S",&t))return false;
    if(micros)(void)snprintf(out,48,"%s.%06lld+00:00",base,(long long)(us%1000000LL));
    else (void)snprintf(out,48,"%s+00:00",base);
    return true;
}
static yyjson_doc *read_json(const char *raw,size_t len,size_t cap){
    vr_json_document *d=NULL;vr_error e;char *normalized=NULL;size_t n=0;yyjson_doc *out=NULL;
    if(vr_json_parse(raw,len,cap,&d,&e)&&vr_json_write_canonical(d,cap*4U,&normalized,&n,&e))
        out=yyjson_read(normalized,n,0);
    free(normalized);vr_json_document_free(d);return out;
}
static yyjson_val *get(yyjson_val *v,const char *key){return yyjson_is_obj(v)?yyjson_obj_get(v,key):NULL;}
static bool num_eq(yyjson_val *v,int64_t x){return yyjson_is_int(v)&&
    (yyjson_is_uint(v)?x>=0&&yyjson_get_uint(v)==(uint64_t)x:yyjson_get_sint(v)==x);}
/* Match Rust str::trim, then limit Unicode scalar count (not bytes). */
static char *label(yyjson_val *v,size_t max,size_t *length,size_t *chars){
    *length=0;if(chars)*chars=0;
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v);
    if(!s||n>INT32_MAX)return strdup("");
    int32_t i=0,first=-1,last=0;
    while(i<(int32_t)n){int32_t a=i;UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0)return NULL;
        if(!u_isUWhiteSpace(cp)){if(first<0)first=a;last=i;}}
    if(first<0)return strdup("");
    i=first;size_t count=0;
    while(i<last&&count<max){UChar32 cp;U8_NEXT((const uint8_t*)s,i,last,cp);++count;}
    *length=(size_t)(i-first);if(chars)*chars=count;
    char *out=malloc(*length+1U);if(out){memcpy(out,s+first,*length);out[*length]=0;}return out;
}
static bool integer_string(yyjson_val *v,bool trim,int64_t *out){
    const char *p=yyjson_get_str(v);size_t len=yyjson_get_len(v);
    char *owned=NULL;
    if(!p)return false;
    if(trim){owned=label(v,SIZE_MAX,&len,NULL);p=owned;}
    bool ok=p&&len>0&&len<64&&!memchr(p,0,len);
    if(ok){
        size_t i=(p[0]=='+'||p[0]=='-')?1U:0U;
        if(i==len)ok=false;
        for(;ok&&i<len;i++)if(p[i]<'0'||p[i]>'9')ok=false;
        if(ok){char *end=NULL;errno=0;long long n=strtoll(p,&end,10);
            ok=!errno&&(size_t)(end-p)==len;if(ok)*out=n;}
    }
    free(owned);return ok;
}
static int64_t positive(yyjson_val *v){
    int64_t n=0;
    if(yyjson_is_sint(v))n=yyjson_get_sint(v);
    else if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX)n=(int64_t)yyjson_get_uint(v);
    else (void)integer_string(v,false,&n);
    return n>0?n:0;
}
static int64_t number(yyjson_val *v){
    int64_t n=0;
    if(yyjson_is_sint(v))n=yyjson_get_sint(v);
    else if(yyjson_is_uint(v))n=(int64_t)(yyjson_get_uint(v)>INT64_MAX?INT64_MAX:yyjson_get_uint(v));
    else if(yyjson_is_real(v)){double x=yyjson_get_real(v);n=x>=INT64_MAX?INT64_MAX:x<=0?0:(int64_t)x;}
    else (void)integer_string(v,true,&n);
    return n>0?n:0;
}
static bool add_label(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,yyjson_val *v,size_t max){
    size_t len;char *s=label(v,max,&len,NULL);
    bool ok=s&&yyjson_mut_obj_add_strncpy(d,o,key,s,len);free(s);return ok;
}
static bool safe_url(const char *raw,bool cover){
    /* Don't return browser-ambiguous slash/control forms: the link is raw
     * display data, and URL parsers disagree on normalization. */
    for(const unsigned char *p=(const unsigned char*)raw;*p;p++)
        if(*p=='\\'||*p<0x20U||*p==0x7fU)return false;
    CURLU *u=curl_url();if(!u)return false;
    char *scheme=NULL,*host=NULL,*path=NULL,*user=NULL,*pass=NULL;
    bool ok=curl_url_set(u,CURLUPART_URL,raw,0)==CURLUE_OK&&curl_url_get(u,CURLUPART_SCHEME,&scheme,0)==CURLUE_OK&&
        curl_url_get(u,CURLUPART_HOST,&host,0)==CURLUE_OK&&curl_url_get(u,CURLUPART_PATH,&path,0)==CURLUE_OK;
    if(ok){
        (void)curl_url_get(u,CURLUPART_USER,&user,CURLU_GET_EMPTY);(void)curl_url_get(u,CURLUPART_PASSWORD,&pass,CURLU_GET_EMPTY);
        size_t h=strlen(host);
        ok=!strcmp(scheme,"https")&&(!user||!*user)&&!pass&&
            (cover?(h>=10U&&!strcasecmp(host+h-10U,".hdslb.com")):
             ((!strcasecmp(host,"www.bilibili.com")||!strcasecmp(host,"member.bilibili.com"))&&!strncmp(path,"/blackboard/",12U)));
    }
    curl_free(scheme);curl_free(host);curl_free(path);curl_free(user);curl_free(pass);curl_url_cleanup(u);return ok;
}
static char *url_value(yyjson_val *v,bool cover){
    size_t len;char *s=label(v,SIZE_MAX,&len,NULL);if(!s)return NULL;
    if(!len||memchr(s,0,len)){free(s);return NULL;}
    if(cover&&len>=2&&s[0]=='/'&&s[1]=='/'){
        char *full=NULL;if(asprintf(&full,"https:%s",s)<0)full=NULL;free(s);s=full;
    }
    if(!s||!safe_url(s,cover)){free(s);return NULL;}return s;
}
static bool add_url(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,yyjson_val *v,bool cover){
    char *s=url_value(v,cover);
    bool ok=s?yyjson_mut_obj_add_strcpy(d,o,key,s):yyjson_mut_obj_add_null(d,o,key);
    free(s);return ok;
}
static bool bvid_ok(const char *s,size_t n){
    if(n!=12U||s[0]!='B'||s[1]!='V')return false;
    for(size_t i=2;i<n;i++)if(!((s[i]>='a'&&s[i]<='z')||(s[i]>='A'&&s[i]<='Z')||(s[i]>='0'&&s[i]<='9')))return false;
    return true;
}
static yyjson_val *list_of(yyjson_doc *d){
    yyjson_val *root=yyjson_doc_get_root(d);
    yyjson_val *rows=get(get(root,"data"),"list");
    return num_eq(get(root,"code"),0)&&yyjson_is_arr(rows)?rows:NULL;
}
static yyjson_mut_val *rank_parse(yyjson_mut_doc *d,yyjson_doc *payload){
    yyjson_val *rows=list_of(payload);if(!rows)return NULL;
    yyjson_mut_val *arr=yyjson_mut_arr(d);if(!arr)return NULL;
    char seen[20][13];size_t count=0,i,max;yyjson_val *r;
    yyjson_arr_foreach(rows,i,max,r){
        if(!yyjson_is_obj(r))continue;
        size_t n,tn;char *bvid=label(get(r,"bvid"),20,&n,NULL),*title=label(get(r,"title"),120,&tn,NULL);
        if(!bvid||!title){free(bvid);free(title);return NULL;}
        bool dup=false;for(size_t s=0;s<count;s++)if(!strcmp(seen[s],bvid))dup=true;
        if(!bvid_ok(bvid,n)||!tn||dup){free(bvid);free(title);continue;}
        memcpy(seen[count],bvid,13U);
        char link[64];(void)snprintf(link,sizeof(link),"https://www.bilibili.com/video/%s",bvid);
        yyjson_mut_val *o=yyjson_mut_obj(d);yyjson_val *stats=get(r,"stat");
        bool ok=o&&yyjson_mut_obj_add_uint(d,o,"rank",count+1U)&&yyjson_mut_obj_add_strcpy(d,o,"bvid",bvid)&&
          yyjson_mut_obj_add_strncpy(d,o,"title",title,tn)&&add_label(d,o,"category",get(r,"tname"),40)&&
          add_label(d,o,"uploader",get(get(r,"owner"),"name"),55)&&add_url(d,o,"cover",get(r,"pic"),true)&&
          yyjson_mut_obj_add_sint(d,o,"views",number(get(stats,"view")))&&yyjson_mut_obj_add_sint(d,o,"likes",number(get(stats,"like")))&&
          yyjson_mut_obj_add_sint(d,o,"danmaku",number(get(stats,"danmaku")))&&yyjson_mut_obj_add_strcpy(d,o,"url",link)&&yyjson_mut_arr_append(arr,o);
        free(bvid);free(title);if(!ok)return NULL;if(++count>=20U)break;
    }return arr;
}
static bool configured(char base[128]){
    const char *test=getenv("VIDEOROLL_V2_TEST_BILI_DISCOVERY_BASE");
    if(!test){strcpy(base,"https://api.bilibili.com");return true;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_TEST_BILI_DISCOVERY_LOOPBACK");
    if(!gate||strcmp(gate,"true"))return false;
    /* Fixed original test origin, not a configurable outbound destination. */
    if(strcmp(test,"http://127.0.0.1:18196")&&strcmp(test,"http://127.0.0.1:18196/"))return false;
    strcpy(base,"http://127.0.0.1:18196");return true;
}
typedef struct{char *data;size_t len,cap;const atomic_bool *flag;} response;
static size_t collect(char *p,size_t size,size_t n,void *arg){
    response *r=arg;
    if(n&&size>SIZE_MAX/n)return 0;
    size_t b=size*n;if(stopped(r->flag)||b>r->cap-r->len)return 0;
    memcpy(r->data+r->len,p,b);r->len+=b;return b;
}
static int progress(void *arg,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;return stopped(arg)?1:0;
}
static yyjson_doc *fetch(const char *base,const char *resource,size_t cap,long ms,bool activities,const atomic_bool *flag){
    if(ms<=0||stopped(flag))return NULL;
    char url[256];(void)snprintf(url,sizeof(url),"%s%s",base,resource);
    vr_error error;if(!vr_curl_runtime_init(&error))return NULL;
    CURL *c=curl_easy_init();if(!c)return NULL;
    response r={.cap=cap,.data=malloc(cap),.flag=flag};
    struct curl_slist *headers=NULL;
    if(!activities)headers=curl_slist_append(NULL,"Accept: application/json");
    yyjson_doc *doc=NULL;long status=0;
    if(r.data&&(activities||headers)&&curl_easy_setopt(c,CURLOPT_URL,url)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_HTTPHEADER,headers)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_USERAGENT,"Mozilla/5.0 (compatible; VideoRollDashboard/1.0)")==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_REFERER,"https://www.bilibili.com/")==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_PROTOCOLS_STR,"http,https")==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_PROXY,"")==CURLE_OK&&curl_easy_setopt(c,CURLOPT_FOLLOWLOCATION,0L)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_TIMEOUT_MS,ms)==CURLE_OK&&curl_easy_setopt(c,CURLOPT_CONNECTTIMEOUT_MS,ms<4000L?ms:4000L)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_NOSIGNAL,1L)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_WRITEFUNCTION,collect)==CURLE_OK&&curl_easy_setopt(c,CURLOPT_WRITEDATA,&r)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_NOPROGRESS,0L)==CURLE_OK&&curl_easy_setopt(c,CURLOPT_XFERINFOFUNCTION,progress)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_XFERINFODATA,flag)==CURLE_OK&&
       curl_easy_perform(c)==CURLE_OK&&curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&status)==CURLE_OK&&
       (activities?status<400L:status>=200L&&status<300L))doc=read_json(r.data,r.len,cap);
    curl_slist_free_all(headers);curl_easy_cleanup(c);free(r.data);return doc;
}
#if defined(VR_BILI_DISCOVERY_TRUSTED_SOURCE)
static bool discovery_pin(discovery_origin *o){
    const char *s=VR_BILI_DISCOVERY_TRUSTED_PIN;
    if(inet_pton(AF_INET,s,&o->pin)!=1||!inet_ntop(AF_INET,&o->pin,o->pin_text,sizeof(o->pin_text))||strcmp(s,o->pin_text))return false;
    uint32_t n=ntohl(o->pin.s_addr);unsigned a=n>>24,b=(n>>16)&255U,c=(n>>8)&255U;
    if(a==0U||a==10U||a==127U||a>=224U||(a==100U&&b>=64U&&b<128U)||(a==169U&&b==254U)||
       (a==172U&&b>=16U&&b<=31U)||(a==192U&&b==168U)||(a==192U&&(b==0U||b==2U||(b==88U&&c==99U)))||
       (a==198U&&(b==18U||b==19U||(b==51U&&c==100U)))||(a==203U&&b==0U&&c==113U))return false;
    int length=snprintf(o->resolve,sizeof(o->resolve),"api.bilibili.com:443:%s",o->pin_text);
    return length>0&&(size_t)length<sizeof(o->resolve);
}
/* Exact original resource set, never caller target or redirect. */
static bool discovery_resource(const char *resource,size_t cap,bool activities){
    if(!activities)return cap==RANK_CAP&&(!strcmp(resource,"/x/web-interface/ranking/v2?rid=0&type=all")||
        !strcmp(resource,"/x/web-interface/popular?pn=1&ps=20"));
    if(cap!=PAGE_CAP)return false;
    for(size_t page=1;page<=PAGE_MAX;++page){
        char path[96];(void)snprintf(path,sizeof(path),"/x/activity/page/list?plat=1%%2C3&pn=%zu&ps=20",page);
        if(!strcmp(path,resource))return true;
    }
    return false;
}
typedef struct {const discovery_origin *origin;response r;curl_socket_t fd;bool opened,peer,rejected;} discovery_capture;
static curl_socket_t discovery_socket(void *opaque,curlsocktype purpose,struct curl_sockaddr *a){
    discovery_capture *c=opaque;
    if(c->opened||discovery_stopped(c->r.flag,c->origin)||purpose!=CURLSOCKTYPE_IPCXN||
       a->family!=AF_INET||a->addrlen!=sizeof(struct sockaddr_in)||a->socktype!=SOCK_STREAM||
       (a->protocol!=IPPROTO_TCP&&a->protocol!=0)){c->rejected=true;return CURL_SOCKET_BAD;}
    struct sockaddr_in addr;memcpy(&addr,&a->addr,sizeof(addr));
    if(addr.sin_family!=AF_INET||addr.sin_port!=htons(443)||addr.sin_addr.s_addr!=c->origin->pin.s_addr){c->rejected=true;return CURL_SOCKET_BAD;}
    curl_socket_t fd=socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,a->protocol);
    if(fd!=CURL_SOCKET_BAD){c->opened=true;c->fd=fd;}return fd;
}
static int discovery_prereq(void *opaque,char *remote,char *local,int rp,int lp){
    (void)local;(void)lp;discovery_capture *c=opaque;struct in_addr ip;
    struct sockaddr_in actual={0};socklen_t n=sizeof(actual);
    if(discovery_stopped(c->r.flag,c->origin)||!c->opened||c->peer||c->rejected||rp!=443||!remote||
       inet_pton(AF_INET,remote,&ip)!=1||ip.s_addr!=c->origin->pin.s_addr||
       getpeername(c->fd,(struct sockaddr*)&actual,&n)!=0||n!=sizeof(actual)||actual.sin_family!=AF_INET||
       actual.sin_port!=htons(443)||actual.sin_addr.s_addr!=c->origin->pin.s_addr){c->rejected=true;return CURL_PREREQFUNC_ABORT;}
    c->peer=true;return CURL_PREREQFUNC_OK;
}
static size_t discovery_collect(char *raw,size_t a,size_t b,void *opaque){
    discovery_capture *c=opaque;if(discovery_stopped(c->r.flag,c->origin))return 0U;return collect(raw,a,b,&c->r);
}
static int discovery_progress(void *opaque,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;discovery_capture *state=opaque;return discovery_stopped(state->r.flag,state->origin)?1:0;
}
static yyjson_doc *qualified_fetch(const char *resource,size_t cap,long ms,bool activities,const atomic_bool *flag,const discovery_origin *origin){
    if(!discovery_resource(resource,cap,activities)||ms<=0||ms>8000L||discovery_stopped(flag,origin))return NULL;
    int64_t now=mono();if(now<0||now>=origin->deadline)return NULL;
    int64_t remaining=origin->deadline-now;if(remaining<ms)ms=(long)remaining;
    char url[256];int count=snprintf(url,sizeof(url),"https://api.bilibili.com%s",resource);
    if(count<=0||(size_t)count>=sizeof(url))return NULL;
    vr_error error;if(!vr_curl_runtime_init(&error))return NULL;
    CURL *c=curl_easy_init();if(!c)return NULL;
    discovery_capture r={.origin=origin,.r={.cap=cap,.data=malloc(cap),.flag=flag}};
    struct curl_slist *pins=NULL,*headers=NULL;yyjson_doc *doc=NULL;long status=0,port=0;
    char *peer=NULL,*effective=NULL;struct in_addr ip;
    if(!r.r.data||!(pins=curl_slist_append(NULL,origin->resolve)))goto done;
    if(!activities&&!(headers=curl_slist_append(NULL,"Accept: application/json")))goto done;
#define SET(k,v) do{if(curl_easy_setopt(c,k,v)!=CURLE_OK)goto done;}while(0)
    SET(CURLOPT_URL,url);SET(CURLOPT_RESOLVE,pins);SET(CURLOPT_HTTPHEADER,headers);SET(CURLOPT_HTTPGET,1L);
    SET(CURLOPT_USERAGENT,"Mozilla/5.0 (compatible; VideoRollDashboard/1.0)");SET(CURLOPT_REFERER,"https://www.bilibili.com/");
    SET(CURLOPT_PROTOCOLS_STR,"https");SET(CURLOPT_PROXY,"");SET(CURLOPT_NOPROXY,"*");
    SET(CURLOPT_FOLLOWLOCATION,0L);SET(CURLOPT_MAXREDIRS,0L);SET(CURLOPT_NETRC,(long)CURL_NETRC_IGNORED);
    SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_SSL_VERIFYHOST,2L);SET(CURLOPT_SSLVERSION,(long)CURL_SSLVERSION_TLSv1_2);
    SET(CURLOPT_HTTP_VERSION,(long)CURL_HTTP_VERSION_1_1);SET(CURLOPT_IPRESOLVE,(long)CURL_IPRESOLVE_V4);
    SET(CURLOPT_FRESH_CONNECT,1L);SET(CURLOPT_FORBID_REUSE,1L);SET(CURLOPT_VERBOSE,0L);
    SET(CURLOPT_TIMEOUT_MS,ms);SET(CURLOPT_CONNECTTIMEOUT_MS,ms<4000L?ms:4000L);SET(CURLOPT_NOSIGNAL,1L);
    SET(CURLOPT_OPENSOCKETFUNCTION,discovery_socket);SET(CURLOPT_OPENSOCKETDATA,&r);
    SET(CURLOPT_PREREQFUNCTION,discovery_prereq);SET(CURLOPT_PREREQDATA,&r);
    SET(CURLOPT_WRITEFUNCTION,discovery_collect);SET(CURLOPT_WRITEDATA,&r);SET(CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)cap);
    SET(CURLOPT_NOPROGRESS,0L);SET(CURLOPT_XFERINFOFUNCTION,discovery_progress);SET(CURLOPT_XFERINFODATA,&r);
#undef SET
    if(discovery_stopped(flag,origin)||curl_easy_perform(c)!=CURLE_OK||discovery_stopped(flag,origin)||!r.peer||r.rejected||
       curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&status)!=CURLE_OK||(activities?(status<200L||status>=400L):(status<200L||status>=300L))||
       curl_easy_getinfo(c,CURLINFO_PRIMARY_IP,&peer)!=CURLE_OK||!peer||inet_pton(AF_INET,peer,&ip)!=1||
       ip.s_addr!=origin->pin.s_addr||curl_easy_getinfo(c,CURLINFO_PRIMARY_PORT,&port)!=CURLE_OK||port!=443||
       curl_easy_getinfo(c,CURLINFO_EFFECTIVE_URL,&effective)!=CURLE_OK||!effective||strcmp(effective,url))goto done;
    doc=read_json(r.r.data,r.r.len,cap);
done:
    curl_easy_cleanup(c);curl_slist_free_all(headers);curl_slist_free_all(pins);free(r.r.data);return doc;
}
#endif
static yyjson_doc *discovery_fetch(const char *base,const char *resource,size_t cap,long ms,bool activities,const atomic_bool *flag,const discovery_origin *origin){
    if(origin){
#if defined(VR_BILI_DISCOVERY_TRUSTED_SOURCE)
        if(strcmp(base,"https://api.bilibili.com"))return NULL;
        return qualified_fetch(resource,cap,ms,activities,flag,origin);
#else
        return NULL;
#endif
    }
    return fetch(base,resource,cap,ms,activities,flag);
}
static yyjson_mut_val *feed(yyjson_mut_doc *d,yyjson_mut_val *items,double t,const char *source,bool stale,const char *error){
    yyjson_mut_val *o=yyjson_mut_obj(d);char stamp[48];
    if(!items)items=yyjson_mut_arr(d);
    return o&&items&&yyjson_mut_obj_add_val(d,o,"items",items)&&
      (source&&iso(t,true,stamp)?yyjson_mut_obj_add_strcpy(d,o,"fetched_at",stamp):yyjson_mut_obj_add_null(d,o,"fetched_at"))&&
      (source?yyjson_mut_obj_add_str(d,o,"source",source):yyjson_mut_obj_add_null(d,o,"source"))&&
      yyjson_mut_obj_add_bool(d,o,"stale",stale)&&
      (error?yyjson_mut_obj_add_str(d,o,"error",error):yyjson_mut_obj_add_null(d,o,"error"))?o:NULL;
}
static yyjson_mut_val *rank_feed(yyjson_mut_doc *out,const char *base,bool force,double now,const atomic_bool *flag,
    rank_cache *cache,const discovery_origin *origin){
    bool fresh=cache->items&&now-cache->time<TTL&&(!force||now-cache->time<FORCE_MIN),success=false;
    if(origin&&now<cache->time){rank_clear(cache);fresh=false;}
    if(base&&!fresh&&!discovery_stopped(flag,origin)){
        const char *paths[]={"/x/web-interface/ranking/v2?rid=0&type=all","/x/web-interface/popular?pn=1&ps=20"};
        const char *sources[]={"排行榜","热门综合"};
        for(size_t i=0;i<2&&!discovery_stopped(flag,origin);i++){
            yyjson_doc *raw=discovery_fetch(base,paths[i],RANK_CAP,8000L,false,flag,origin);
            yyjson_mut_doc *parsed=yyjson_mut_doc_new(NULL);
            yyjson_mut_val *items=raw&&parsed?rank_parse(parsed,raw):NULL;
            if(items){
                yyjson_mut_doc_set_root(parsed,items);char *json=yyjson_mut_write(parsed,0,NULL);
                if(json&&(!origin||!discovery_stopped(flag,origin))){free(cache->items);cache->items=json;cache->source=sources[i];cache->time=now;success=true;}
                else free(json);
            }
            yyjson_doc_free(raw);yyjson_mut_doc_free(parsed);if(success)break;
        }
    }
    if(cache->items&&now-cache->time<STALE_MAX){
        yyjson_doc *d=yyjson_read(cache->items,strlen(cache->items),0);
        yyjson_mut_val *items=d?yyjson_val_mut_copy(out,yyjson_doc_get_root(d)):NULL;
        yyjson_doc_free(d);if(!items)return NULL;
        bool stale=!(base&&(fresh||success));
        return feed(out,items,cache->time,cache->source,stale,stale?"上游暂时不可用，显示缓存数据":NULL);
    }
    return feed(out,NULL,0,NULL,false,unavailable);
}
static bool cache_key(const char *base,char key[96]){
    unsigned char sha[32];if(!vr_crypto_sha256((const unsigned char*)base,strlen(base),sha))return false;
    strcpy(key,"bilibili.activity_catalog.v2.");
    size_t n=strlen(key);for(size_t i=0;i<32;i++)(void)snprintf(key+n+2*i,3,"%02x",sha[i]);return true;
}
static bool db_cache(vr_db_pool *db,const char *key,const char *value,yyjson_doc **old,const atomic_bool *flag){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e;bool ok=false;
    const char *args[]={key,value};
    if(stopped(flag)||!vr_db_transaction_begin(db,&tx,&e)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&e))goto done;
    vr_db_result_free(r);r=NULL;
    if(value){
        if(stopped(flag)||!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES($1,$2::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()",2,args,&r,&e)||stopped(flag))goto done;
        ok=vr_db_transaction_commit(tx,&e);tx=NULL;
    }else{
        if(!vr_db_transaction_query(tx,"SELECT value_json::text FROM app_settings WHERE key=$1",1,args,&r,&e))goto done;
        ok=true;size_t len=0;
        if(vr_db_result_rows(r)==1U){
            const char *raw=vr_db_result_value(r,0,0,&len);
            if(raw&&len<=CACHE_CAP)*old=read_json(raw,len,CACHE_CAP);
            else ok=false;
        }
    }
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
#if defined(VR_BILI_DISCOVERY_TRUSTED_SOURCE)
static bool catalog_digest(const char *raw,size_t len,unsigned char sha[32]){
    vr_json_document *d=NULL;vr_error e;char *canonical=NULL;size_t n=0;
    bool ok=vr_json_parse(raw,len,CACHE_CAP,&d,&e)&&vr_json_write_canonical(d,CACHE_CAP,&canonical,&n,&e)&&
        vr_crypto_sha256((const unsigned char*)canonical,n,sha);
    free(canonical);vr_json_document_free(d);return ok;
}
static bool qualified_cache_key(char key[128],const discovery_origin *origin){
    char material[96];unsigned char sha[32];
    int n=snprintf(material,sizeof(material),"public-tls-pin-v1|https://api.bilibili.com|%s",origin->pin_text);
    if(n<=0||(size_t)n>=sizeof(material)||!vr_crypto_sha256((const unsigned char*)material,(size_t)n,sha))return false;
    strcpy(key,"bilibili.discovery.qualified.v1.");size_t len=strlen(key);
    for(size_t i=0;i<32U;++i)(void)snprintf(key+len+2*i,3,"%02x",sha[i]);return true;
}
/* Even a row with the right key/tag is not trusted. Only the canonical
 * digest of this process's actual successfully committed full catalogue
 * can admit a cache hit. New process/DB identity, mismatch or unknown
 * digest never loads existing raw legacy/fixture data. Scalar SQL
 * projection discards unknown nested fields before crossing DB boundary. */
static bool qualified_db_cache(vr_db_pool *db,const char *key,const char *value,yyjson_doc **old,
    const atomic_bool *flag,const discovery_origin *origin){
    if(discovery_stopped(flag,origin))return false;
    if(!value&&(!qualified_catalog_known||qualified_catalog_db!=db))return true;
    unsigned char sha[32];
    if(value&&!catalog_digest(value,strlen(value),sha))return false;
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;vr_error e;bool ok=false;
    int64_t now=mono();if(now<0||now>=origin->deadline)return false;
    int64_t remaining=origin->deadline-now;if(remaining>3000)remaining=3000;
    char timeout[64];(void)snprintf(timeout,sizeof(timeout),"SET LOCAL statement_timeout='%lldms'",(long long)remaining);
    if(!vr_db_transaction_begin(db,&tx,&e)||!vr_db_transaction_query(tx,timeout,0,NULL,&row,&e)||discovery_stopped(flag,origin))goto done;
    vr_db_result_free(row);row=NULL;
    if(value){
        const char *args[]={key,value};
        if(!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES($1,$2::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()",2,args,&row,&e)||discovery_stopped(flag,origin))goto done;
        ok=vr_db_transaction_commit(tx,&e);tx=NULL;
        if(ok&&!discovery_stopped(flag,origin)){
            memcpy(qualified_catalog_sha,sha,32U);qualified_catalog_known=true;qualified_catalog_db=db;
        }else ok=false;
    }else{
        static const char sql[]=
          "WITH raw AS MATERIALIZED (SELECT value_json v FROM app_settings WHERE key=$1),"
          " q AS MATERIALIZED (SELECT v FROM raw WHERE octet_length(v::text)<=16777216"
          " AND jsonb_typeof(v->'rows')='array' AND v->'provenance'=to_jsonb('public-tls-pin-v1'::text)"
          " AND v->'origin'=to_jsonb('https://api.bilibili.com'::text) AND v->'pin'=to_jsonb($2::text)),"
          " safe AS MATERIALIZED (SELECT v FROM q WHERE jsonb_array_length(v->'rows')<=1000)"
          " SELECT jsonb_build_object('provenance','public-tls-pin-v1','origin','https://api.bilibili.com','pin',$2::text,"
          " 'fetched_at',CASE WHEN jsonb_typeof(v->'fetched_at')='number' THEN v->'fetched_at' END,"
          " 'pages',CASE WHEN jsonb_typeof(v->'pages')='number' THEN v->'pages' END,"
          " 'partial',CASE WHEN jsonb_typeof(v->'partial')='boolean' THEN v->'partial' END,"
          " 'cache_hit',CASE WHEN jsonb_typeof(v->'cache_hit')='boolean' THEN v->'cache_hit' END,"
          " 'stale',CASE WHEN jsonb_typeof(v->'stale')='boolean' THEN v->'stale' END,"
          " 'rows',COALESCE((SELECT jsonb_agg(jsonb_build_object("
          " 'id',CASE WHEN jsonb_typeof(x.j->'id')='number' THEN x.j->'id' END,"
          " 'sid',CASE WHEN jsonb_typeof(x.j->'sid')='number' THEN x.j->'sid' END,"
          " 'name',CASE WHEN jsonb_typeof(x.j->'name')='string' THEN x.j->'name' END,"
          " 'desc',CASE WHEN jsonb_typeof(x.j->'desc')='string' THEN x.j->'desc' END,"
          " 'stime',CASE WHEN jsonb_typeof(x.j->'stime')='number' THEN x.j->'stime' END,"
          " 'etime',CASE WHEN jsonb_typeof(x.j->'etime')='number' THEN x.j->'etime' END,"
          " 'state',CASE WHEN jsonb_typeof(x.j->'state')='number' THEN x.j->'state' END,"
          " 'pc_url',CASE WHEN jsonb_typeof(x.j->'pc_url')='string' THEN x.j->'pc_url' END,"
          " 'pc_cover',CASE WHEN jsonb_typeof(x.j->'pc_cover')='string' THEN x.j->'pc_cover' END) ORDER BY x.ord)"
          " FROM jsonb_array_elements(v->'rows') WITH ORDINALITY x(j,ord)),'[]'::jsonb))::text FROM safe";
        const char *args[]={key,origin->pin_text};
        if(!vr_db_transaction_query(tx,sql,2,args,&row,&e)||discovery_stopped(flag,origin))goto done;
        ok=true;size_t len=0;const char *raw=NULL;
        if(vr_db_result_rows(row)==1U)raw=vr_db_result_value(row,0,0,&len);
        if(raw&&len<=CACHE_CAP&&catalog_digest(raw,len,sha)&&!memcmp(qualified_catalog_sha,sha,32U))
            *old=read_json(raw,len,CACHE_CAP);
        if(!*old){qualified_catalog_known=false;qualified_catalog_db=NULL;memset(qualified_catalog_sha,0,32U);}
    }
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);return ok;
}
#endif
static bool discovery_cache_key(const char *base,char key[128],const discovery_origin *origin){
    if(origin){
#if defined(VR_BILI_DISCOVERY_TRUSTED_SOURCE)
        return !strcmp(base,"https://api.bilibili.com")&&qualified_cache_key(key,origin);
#else
        return false;
#endif
    }
    return cache_key(base,key);
}
static bool discovery_db_cache(vr_db_pool *db,const char *key,const char *value,yyjson_doc **old,const atomic_bool *flag,
    const discovery_origin *origin){
    if(origin){
#if defined(VR_BILI_DISCOVERY_TRUSTED_SOURCE)
        return qualified_db_cache(db,key,value,old,flag,origin);
#else
        return false;
#endif
    }
    return db_cache(db,key,value,old,flag);
}
static bool seen_id(const int64_t *seen,size_t count,int64_t id){for(size_t i=0;i<count;i++)if(seen[i]==id)return true;return false;}
/* Shared cache stores only public metadata used by discovery and original
 * Rust activity selection. No creator credentials, mission IDs or eligibility. */
static bool append_public(yyjson_mut_doc *d,yyjson_mut_val *rows,yyjson_val *row,int64_t now,int64_t *seen,size_t *count){
    int64_t id=positive(get(row,"id")),start=positive(get(row,"stime")),end=positive(get(row,"etime"));
    if(!id||!start||!end||start>now||end<now||positive(get(row,"state"))!=1||seen_id(seen,*count,id))return true;
    size_t len,chars;char *name=label(get(row,"name"),101,&len,&chars);
    if(!name)return false;
    if(!len||chars>100U){free(name);return true;}
    int64_t sid=positive(get(row,"sid"));if(!sid)sid=positive(get(row,"subject_id"));
    yyjson_mut_val *o=yyjson_mut_obj(d);
    bool ok=o&&yyjson_mut_obj_add_sint(d,o,"id",id)&&
        (sid?yyjson_mut_obj_add_sint(d,o,"sid",sid):yyjson_mut_obj_add_null(d,o,"sid"))&&
        yyjson_mut_obj_add_strncpy(d,o,"name",name,len)&&add_label(d,o,"desc",get(row,"desc"),1200)&&
        yyjson_mut_obj_add_sint(d,o,"stime",start)&&yyjson_mut_obj_add_sint(d,o,"etime",end)&&
        yyjson_mut_obj_add_int(d,o,"state",1)&&add_label(d,o,"pc_url",get(row,"pc_url"),800)&&
        add_label(d,o,"pc_cover",get(row,"pc_cover"),800)&&yyjson_mut_arr_append(rows,o);
    free(name);if(ok)seen[(*count)++]=id;return ok;
}
static yyjson_mut_val *display_activities(yyjson_mut_doc *d,yyjson_val *rows,int64_t now){
    yyjson_mut_val *items=yyjson_mut_arr(d);if(!items||!yyjson_is_arr(rows))return NULL;
    int64_t seen[ROW_MAX];size_t count=0,i,max;yyjson_val *row;
    yyjson_arr_foreach(rows,i,max,row){
        int64_t id=number(get(row,"id")),start=number(get(row,"stime")),end=number(get(row,"etime"));
        yyjson_val *state=get(row,"state");const char *st=yyjson_get_str(state);
        if(!id||!start||!end||start>now||end<now||seen_id(seen,count,id)||
          !(num_eq(state,1)||(st&&yyjson_get_len(state)==1U&&*st=='1')))continue;
        size_t len;char *title=label(get(row,"name"),110,&len,NULL),*link=url_value(get(row,"pc_url"),false);
        char a[48],b[48];
        if(!title){free(link);return NULL;}
        if(!len||!link||!iso((double)start,false,a)||!iso((double)end,false,b)){free(title);free(link);continue;}
        yyjson_mut_val *o=yyjson_mut_obj(d);
        bool ok=o&&yyjson_mut_obj_add_sint(d,o,"id",id)&&yyjson_mut_obj_add_strncpy(d,o,"title",title,len)&&
            add_label(d,o,"description",get(row,"desc"),240)&&yyjson_mut_obj_add_strcpy(d,o,"start_at",a)&&
            yyjson_mut_obj_add_strcpy(d,o,"end_at",b)&&add_url(d,o,"cover",get(row,"pc_cover"),true)&&
            yyjson_mut_obj_add_strcpy(d,o,"url",link)&&yyjson_mut_obj_add_str(d,o,"eligibility","unknown")&&yyjson_mut_arr_append(items,o);
        free(title);free(link);if(!ok)return NULL;
        seen[count++]=id;if(count>=ROW_MAX)break;
    }return items;
}
static yyjson_mut_val *activity_feed(yyjson_mut_doc *out,yyjson_val *catalog,double now,bool hit,bool stale){
    yyjson_mut_val *items=display_activities(out,get(catalog,"rows"),(int64_t)now);
    if(!items)return NULL;
    yyjson_val *fetched=get(catalog,"fetched_at"),*pages=get(catalog,"pages");
    const char *error=stale?"上游暂时不可用，显示共享缓存":yyjson_is_true(get(catalog,"partial"))?"活动目录部分页面暂不可用":NULL;
    yyjson_mut_val *o=feed(out,items,yyjson_get_num(fetched),"公开活动",stale,error);
    if(!o)return NULL;
    if(!yyjson_is_num(fetched)&&!yyjson_mut_obj_put(o,yyjson_mut_str(out,"fetched_at"),yyjson_mut_null(out)))return NULL;
    return yyjson_mut_obj_add_bool(out,o,"cache_hit",hit)&&
        (pages?yyjson_mut_obj_add_val(out,o,"pages",yyjson_val_mut_copy(out,pages)):yyjson_mut_obj_add_null(out,o,"pages"))?o:NULL;
}
static bool signature(yyjson_val *list,unsigned char out[32]){
    size_t n=yyjson_arr_size(list);
    if(n>PAGE_CAP)return false;
    int64_t *ids=malloc((n?n:1U)*sizeof(*ids));if(!ids)return false;
    size_t count=0,i,max;yyjson_val *row;
    yyjson_arr_foreach(list,i,max,row){int64_t id=positive(get(row,"id"));if(id)ids[count++]=id;}
    bool ok=vr_crypto_sha256((const unsigned char*)ids,count*sizeof(*ids),out);free(ids);return ok;
}
static yyjson_mut_val *catalog_feed(yyjson_mut_doc *out,vr_db_pool *db,const char *base,bool force,double now,const atomic_bool *flag,
    const discovery_origin *origin){
    if(!base||discovery_stopped(flag,origin))return feed(out,NULL,0,NULL,false,unavailable);
    char key[128];yyjson_doc *old=NULL,*newdoc=NULL;yyjson_mut_doc *build=NULL;yyjson_mut_val *answer=NULL;
    if(!discovery_cache_key(base,key,origin)||!discovery_db_cache(db,key,NULL,&old,flag,origin))goto done;
    double wall=epoch();if(origin&&(!isfinite(wall)||wall<=0||wall>253402300799.0))goto done;
    int64_t current=(int64_t)wall,age=INT64_MAX;
    yyjson_val *oldroot=old?yyjson_doc_get_root(old):NULL,*fetched=get(oldroot,"fetched_at");
    if(yyjson_is_arr(get(oldroot,"rows"))&&yyjson_is_int(fetched)){
        int64_t t=positive(fetched);if(t>=0&&current>=t)age=current-t;
    }
    if(age<TTL&&(!force||age<FORCE_MIN)){answer=activity_feed(out,oldroot,now,true,false);goto done;}
    build=yyjson_mut_doc_new(NULL);if(!build)goto done;
    yyjson_mut_val *rows=yyjson_mut_arr(build),*root=yyjson_mut_obj(build);if(!rows||!root)goto done;
    int64_t seen[ROW_MAX];size_t count=0,pages=0;
    unsigned char signs[PAGE_MAX][32];size_t sign_count=0;bool partial=false;
    int64_t end=mono()+40000LL;
    for(size_t page=1;page<=PAGE_MAX;page++){
        int64_t remaining=end-mono();
        if(remaining<=0||discovery_stopped(flag,origin)){partial=true;break;}
        char path[96];(void)snprintf(path,sizeof(path),"/x/activity/page/list?plat=1%%2C3&pn=%zu&ps=20",page);
        yyjson_doc *raw=discovery_fetch(base,path,PAGE_CAP,(long)(remaining<8000LL?remaining:8000LL),true,flag,origin);
        yyjson_val *list=raw?list_of(raw):NULL;
        if(!list){yyjson_doc_free(raw);partial=true;break;}
        pages++;unsigned char sig[32];
        if(!signature(list,sig)){yyjson_doc_free(raw);partial=true;break;}
        bool dup=false;for(size_t i=0;i<sign_count;i++)if(!memcmp(signs[i],sig,32))dup=true;
        if(dup){yyjson_doc_free(raw);break;}
        memcpy(signs[sign_count++],sig,32);
        size_t n=yyjson_arr_size(list),i,max;yyjson_val *row;
        yyjson_arr_foreach(list,i,max,row){
            if(i>=20U)break;
            if(!append_public(build,rows,row,current,seen,&count)){partial=true;break;}
        }
        yyjson_doc_free(raw);
        if(partial||!n||(pages>=2U&&n<20U))break;
    }
    if(discovery_stopped(flag,origin))goto done;
    if(partial&&age<STALE_MAX){answer=activity_feed(out,oldroot,now,true,true);goto done;}
    if(!pages)goto done;
    if(!yyjson_mut_obj_add_sint(build,root,"fetched_at",current)||!yyjson_mut_obj_add_val(build,root,"rows",rows)||
       !yyjson_mut_obj_add_uint(build,root,"pages",pages)||!yyjson_mut_obj_add_bool(build,root,"partial",partial)||
       !yyjson_mut_obj_add_bool(build,root,"cache_hit",false)||!yyjson_mut_obj_add_bool(build,root,"stale",false)||
       (origin&&(!yyjson_mut_obj_add_str(build,root,"provenance","public-tls-pin-v1")||
        !yyjson_mut_obj_add_str(build,root,"origin","https://api.bilibili.com")||
        !yyjson_mut_obj_add_strcpy(build,root,"pin",origin->pin_text))))goto done;
    yyjson_mut_doc_set_root(build,root);
    size_t length;char *serialized=yyjson_mut_write(build,0,&length);
    if(!serialized)goto done;
    if(length<=CACHE_CAP){
        if(partial||discovery_db_cache(db,key,serialized,NULL,flag,origin))newdoc=yyjson_read(serialized,length,0);
    }
    free(serialized);
    if(newdoc)answer=activity_feed(out,yyjson_doc_get_root(newdoc),now,false,false);
done:
    yyjson_doc_free(old);yyjson_doc_free(newdoc);yyjson_mut_doc_free(build);
    return answer?answer:feed(out,NULL,0,NULL,false,unavailable);
}
unsigned int vr_bilibili_discovery(vr_db_pool *db,bool force,const atomic_bool *flag,char **body){
    *body=NULL;
    char origin[128];const char *base=configured(origin)?origin:NULL;
    double now=epoch();
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return 500U;
    yyjson_mut_val *root=yyjson_mut_obj(d);
    yyjson_mut_val *ranking=rank_feed(d,base,force,now,flag,&ordinary_rank,NULL);
    yyjson_mut_val *activities=catalog_feed(d,db,base,force,now,flag,NULL);
    if(!stopped(flag)&&root&&ranking&&activities&&yyjson_mut_obj_add_val(d,root,"ranking",ranking)&&
       yyjson_mut_obj_add_val(d,root,"activities",activities)&&yyjson_mut_obj_add_str(d,root,"note",note)){
        yyjson_mut_doc_set_root(d,root);*body=yyjson_mut_write(d,0,NULL);
    }
    yyjson_mut_doc_free(d);return *body?200U:500U;
}
unsigned int vr_bilibili_discovery_qualified(vr_db_pool *db,bool force,const vr_bili_discovery_authority *authority,
    const atomic_bool *cancel,const atomic_bool *stopping,int64_t deadline_ms,char **body){
    if(!body||*body)return 500U;
#if !defined(VR_BILI_DISCOVERY_TRUSTED_SOURCE)
    (void)db;(void)force;(void)authority;(void)cancel;(void)stopping;(void)deadline_ms;return 501U;
#else
    /* Exact authority before any DB/cache/public wire; no constructor. */
    if(authority!=&discovery_authority_marker||!db||!cancel||!stopping)return 501U;
    int64_t now_ms=mono();double now=epoch();
    if(now_ms<0||now_ms>INT64_MAX-68000||deadline_ms<=now_ms||!isfinite(now)||now<=0||now>253402300799.0)return 501U;
    discovery_origin origin={.cancel=cancel,.stopping=stopping,.deadline=deadline_ms<now_ms+68000?deadline_ms:now_ms+68000};
    if(!discovery_pin(&origin))return 501U;
    if(discovery_stopped(cancel,&origin))return 503U;
    if(atomic_flag_test_and_set(&qualified_busy))return 503U;
    unsigned status=500U;yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    if(!d)goto done;
    yyjson_mut_val *root=yyjson_mut_obj(d);
    yyjson_mut_val *ranking=rank_feed(d,"https://api.bilibili.com",force,now,cancel,&qualified_rank,&origin);
    yyjson_mut_val *activities=catalog_feed(d,db,"https://api.bilibili.com",force,now,cancel,&origin);
    if(discovery_stopped(cancel,&origin)){status=503U;goto done;}
    if(root&&ranking&&activities&&yyjson_mut_obj_add_val(d,root,"ranking",ranking)&&
       yyjson_mut_obj_add_val(d,root,"activities",activities)&&yyjson_mut_obj_add_str(d,root,"note",note)){
        yyjson_mut_doc_set_root(d,root);*body=yyjson_mut_write(d,0,NULL);
        if(*body)status=200U;
    }
    if(discovery_stopped(cancel,&origin)){free(*body);*body=NULL;status=503U;}
done:
    yyjson_mut_doc_free(d);atomic_flag_clear(&qualified_busy);return status;
#endif
}
