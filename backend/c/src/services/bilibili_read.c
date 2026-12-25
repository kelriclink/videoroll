#if defined(VR_WITH_BILI_METADATA_TRUSTED) && VR_WITH_BILI_METADATA_TRUSTED == 1
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "videoroll/bilibili_read.h"
#include "videoroll/bilibili_auth.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/secret_compat.h"
#include "yyjson.h"
#include <curl/curl.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define RESPONSE_LIMIT (2U*1024U*1024U)
typedef struct {char *data;size_t size;} capture;
static size_t collect(char *input,size_t size,size_t count,void *context){
    capture *out=context;
    if(size && count>SIZE_MAX/size)return 0;
    size_t n=size*count;
    if(n>RESPONSE_LIMIT-out->size)return 0;
    char *p=realloc(out->data,out->size+n+1U);
    if(!p)return 0;
    out->data=p;memcpy(p+out->size,input,n);out->size+=n;p[out->size]=0;return n;
}
/* Fixed official hosts. Test override admits a bare loopback HTTP origin only,
 * with an explicit environment opt-in; no upload base, userinfo or redirects. */
static CURLU *endpoint(bool categories,vr_error *e){
    CURLU *url=curl_url();
    char *scheme=NULL,*host=NULL,*path=NULL;
    if(!url){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");return NULL;}
    const char *allow=getenv("VIDEOROLL_V2_ALLOW_TEST_BILIBILI_LOOPBACK");
    const char *base=getenv("VIDEOROLL_V2_TEST_BILIBILI_BASE");
    if(allow&&!strcmp(allow,"true")&&base){
        if(strchr(base,'?')||strchr(base,'#')||strchr(base,'@')||
           curl_url_set(url,CURLUPART_URL,base,CURLU_DISALLOW_USER)!=CURLUE_OK||
           curl_url_get(url,CURLUPART_SCHEME,&scheme,0U)!=CURLUE_OK||
           curl_url_get(url,CURLUPART_HOST,&host,0U)!=CURLUE_OK||
           curl_url_get(url,CURLUPART_PATH,&path,0U)!=CURLUE_OK||
           strcmp(scheme,"http")||
           (strcmp(host,"127.0.0.1")&&strcasecmp(host,"localhost")&&strcmp(host,"[::1]"))||
           strcmp(path,"/"))goto invalid;
    }else if(curl_url_set(url,CURLUPART_URL,categories?"https://member.bilibili.com/":"https://api.bilibili.com/",CURLU_DISALLOW_USER)!=CURLUE_OK) goto invalid;
    if(curl_url_set(url,CURLUPART_PATH,categories?"/x/vupre/web/archive/pre":"/x/member/web/account",0U)!=CURLUE_OK)goto invalid;
    if(categories){
        struct timespec now;
        if(clock_gettime(CLOCK_REALTIME,&now)!=0)goto invalid;
        char query[64];
        int len=snprintf(query,sizeof(query),"ts=%" PRId64,(int64_t)now.tv_sec*1000+now.tv_nsec/1000000);
        if(len<0||(size_t)len>=sizeof(query)||curl_url_set(url,CURLUPART_QUERY,query,0U)!=CURLUE_OK)goto invalid;
    }
    curl_free(scheme);curl_free(host);curl_free(path);return url;
invalid:
    curl_free(scheme);curl_free(host);curl_free(path);curl_url_cleanup(url);
    vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"Bilibili test origin must be loopback HTTP");return NULL;
}
typedef struct {
    const atomic_bool *cancelled,*stopping;
    int64_t deadline_ms;
} control;

static int64_t monotonic_ms(void){
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC,&now)!=0)return -1;
    return (int64_t)now.tv_sec*1000+now.tv_nsec/1000000;
}
static bool stopped(const control *c){
    int64_t now=monotonic_ms();
    return now<0||now>=c->deadline_ms||atomic_load(c->cancelled)||atomic_load(c->stopping);
}
static int progress(void *opaque,curl_off_t dltotal,curl_off_t dlnow,curl_off_t ultotal,curl_off_t ulnow){
    (void)dltotal;(void)dlnow;(void)ultotal;(void)ulnow;
    return stopped(opaque)?1:0;
}
static bool fetch(CURLU *url,const char *cookie,capture *out,control *c,vr_error *e){
    CURL *easy=curl_easy_init();
    bool ok=false;long code=0;
    if(!easy||stopped(c))goto done;
    int64_t remaining=c->deadline_ms-monotonic_ms();
    if(remaining<=0)goto done;
    long timeout=remaining>15000?15000L:(long)remaining;
    if(curl_easy_setopt(easy,CURLOPT_CURLU,url)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_PROTOCOLS_STR,"https,http")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_FOLLOWLOCATION,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_PROXY,"")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_TIMEOUT_MS,timeout)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_NOPROGRESS,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_XFERINFOFUNCTION,progress)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_XFERINFODATA,c)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_NOSIGNAL,1L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_USERAGENT,"videoroll/0.1")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_COOKIE,cookie)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)RESPONSE_LIMIT)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_WRITEFUNCTION,collect)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_WRITEDATA,out)!=CURLE_OK)goto done;
    if(curl_easy_perform(easy)!=CURLE_OK||
       curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&code)!=CURLE_OK||code<200||code>=300)goto done;
    ok=true;
done:
    if(easy)curl_easy_cleanup(easy);
    if(!ok)vr_error_set(e,VR_ERROR_UNAVAILABLE,"Bilibili metadata service rejected the request");
    return ok;
}
static bool i64(yyjson_val *v,int64_t *value){
    if(yyjson_is_sint(v)){*value=yyjson_get_sint(v);return true;}
    if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX){*value=(int64_t)yyjson_get_uint(v);return true;}
    return false;
}
/* Upstream JSON is canonicalized to Rust serde_json's last-duplicate semantics
 * before validating/exposing data. Recursively retain extra category fields. */
static yyjson_mut_val *node(yyjson_mut_doc *out,yyjson_val *v,unsigned depth){
    int64_t id;
    if(depth>8U||!yyjson_is_obj(v)||!i64(yyjson_obj_get(v,"id"),&id)||
       !yyjson_is_str(yyjson_obj_get(v,"name")))return NULL;
    yyjson_val *children=yyjson_obj_get(v,"children");
    if(children&&!yyjson_is_arr(children))return NULL;
    yyjson_mut_val *copy=yyjson_val_mut_copy(out,v),*arr=yyjson_mut_arr(out);
    if(!copy||!arr)return NULL;
    if(children){
        size_t i,max;yyjson_val *child;
        yyjson_arr_foreach(children,i,max,child){
            yyjson_mut_val *item=node(out,child,depth+1U);
            if(!item||!yyjson_mut_arr_append(arr,item))return NULL;
        }
    }
    return yyjson_mut_obj_put(copy,yyjson_mut_str(out,"children"),arr)?copy:NULL;
}
static yyjson_mut_val *types(yyjson_mut_doc *out,yyjson_val *data){
    yyjson_val *source=yyjson_obj_get(yyjson_obj_get(data,"data"),"typelist");
    yyjson_mut_val *arr=yyjson_mut_arr(out),*obj=yyjson_mut_obj(out);
    if(!arr||!obj)return NULL;
    if(yyjson_is_arr(source)){
        size_t i,max;yyjson_val *entry;
        yyjson_arr_foreach(source,i,max,entry){
            yyjson_mut_val *item=node(out,entry,0);
            if(!item||!yyjson_mut_arr_append(arr,item))return NULL;
        }
    }
    return yyjson_mut_obj_add_val(out,obj,"typelist",arr)?obj:NULL;
}
static yyjson_mut_val *optional(yyjson_mut_doc *out,yyjson_val *value){
    if(yyjson_is_str(value)&&yyjson_get_len(value))
        return yyjson_mut_strncpy(out,yyjson_get_str(value),yyjson_get_len(value));
    if(yyjson_is_num(value)){
        size_t n=0;char *s=yyjson_val_write(value,0U,&n);
        if(!s)return NULL;
        yyjson_mut_val *v=(n==1U&&s[0]=='0')?yyjson_mut_null(out):yyjson_mut_strncpy(out,s,n);
        free(s);return v;
    }
    return yyjson_mut_null(out);
}
static bool string_i64(yyjson_val *v,int64_t *out){
    if(i64(v,out))return true;
    if(!yyjson_is_str(v))return false;
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v),start=0;
    if(!n)return false;
    if(s[0]=='+'||s[0]=='-')start=1U;
    if(start==n)return false;
    for(size_t i=start;i<n;i++)if(s[i]<'0'||s[i]>'9')return false;
    char *end=NULL;errno=0;intmax_t value=strtoimax(s,&end,10);
    if(errno||end!=s+n||value<INT64_MIN||value>INT64_MAX)return false;
    *out=(int64_t)value;return true;
}
static yyjson_mut_val *me(yyjson_mut_doc *out,yyjson_val *data){
    yyjson_val *row=yyjson_obj_get(data,"data");
    int64_t mid;size_t start,n;
    yyjson_val *name=yyjson_obj_get(row,"uname");
    if(!yyjson_is_obj(row)||!string_i64(yyjson_obj_get(row,"mid"),&mid)||mid<=0||
       !yyjson_is_str(name)||!vr_management_trim_unicode_space(yyjson_get_str(name),yyjson_get_len(name),&start,&n)||!n)return NULL;
    yyjson_mut_val *obj=yyjson_mut_obj(out);
    if(!obj||!yyjson_mut_obj_add_sint(out,obj,"mid",mid)||
       !yyjson_mut_obj_add_val(out,obj,"uname",yyjson_mut_strncpy(out,yyjson_get_str(name)+start,n)))return NULL;
    const char *keys[]={"userid","sign","rank"};
    for(size_t i=0;i<3;i++){
        yyjson_mut_val *v=optional(out,yyjson_obj_get(row,keys[i]));
        if(!v||!yyjson_mut_obj_add_val(out,obj,keys[i],v))return NULL;
    }
    return obj;
}
/* Independently gated default-account trusted metadata. No authority
 * producer and no credential export. Ordinary legacy read stays separate. */
struct vr_bili_metadata_authority {unsigned char identity;};
#undef VR_BILI_METADATA_TRUSTED_SOURCE
#if defined(VR_WITH_BILI_METADATA_TRUSTED) && VR_WITH_BILI_METADATA_TRUSTED == 1 && defined(VR_BILI_METADATA_MEMBER_PIN) && defined(VR_BILI_METADATA_API_PIN) && defined(VR_BILI_METADATA_COOKIE_SHA256)
#define VR_BILI_METADATA_TRUSTED_SOURCE 1
#include "videoroll/crypto.h"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
static vr_bili_metadata_authority metadata_authority_marker;
typedef struct {struct in_addr pin;char resolve[64];const char *host;} metadata_origin;
typedef struct {const char *s;size_t n;} metadata_span;
typedef struct {metadata_span items[257];size_t n;} metadata_terms;
static bool metadata_origin_init(metadata_origin *out,const char *host,const char *pin){
    char canonical[16];
    if(inet_pton(AF_INET,pin,&out->pin)!=1||!inet_ntop(AF_INET,&out->pin,canonical,sizeof(canonical))||strcmp(pin,canonical))return false;
    uint32_t n=ntohl(out->pin.s_addr);unsigned a=n>>24,b=(n>>16)&255U,c=(n>>8)&255U;
    if(a==0U||a==10U||a==127U||a>=224U||(a==100U&&b>=64U&&b<128U)||(a==169U&&b==254U)||
       (a==172U&&b>=16U&&b<=31U)||(a==192U&&b==168U)||(a==192U&&(b==0U||b==2U||(b==88U&&c==99U)))||
       (a==198U&&(b==18U||b==19U||(b==51U&&c==100U)))||(a==203U&&b==0U&&c==113U))return false;
    out->host=host;int length=snprintf(out->resolve,sizeof(out->resolve),"%s:443:%s",host,pin);
    return length>0&&(size_t)length<sizeof(out->resolve);
}
static bool metadata_expected_digest(unsigned char expected[32]){
    const char *text=VR_BILI_METADATA_COOKIE_SHA256;if(strlen(text)!=64U)return false;
    for(size_t i=0;i<32U;++i){
        unsigned char a=(unsigned char)text[i*2],b=(unsigned char)text[i*2+1];
        if(!((a>='0'&&a<='9')||(a>='a'&&a<='f'))||!((b>='0'&&b<='9')||(b>='a'&&b<='f')))return false;
        expected[i]=(unsigned char)(((a<='9'?a-'0':a-'a'+10U)<<4)|(b<='9'?b-'0':b-'a'+10U));
    }
    return true;
}
static bool metadata_query(vr_db_transaction *tx,const char *sql,vr_db_result **row,vr_error *e){
    vr_db_result_free(*row);*row=NULL;return vr_db_transaction_query(tx,sql,0,NULL,row,e);
}
static bool metadata_cell(vr_db_result *row,size_t col,const char *expected){
    size_t n=0;const char *v=vr_db_result_value(row,0,col,&n);return v&&n==strlen(expected)&&!memcmp(v,expected,n);
}
static bool metadata_decode(vr_db_result *row,size_t col,char **decoded,size_t *n,vr_error *e){
    size_t len=0;const char *value=vr_db_result_value(row,0,col,&len);
    *decoded=NULL;*n=0;
    if(!value)return true;
    return len<=65536U&&vr_secret_compat_decode(value,len,decoded,n,e)&&*n<=16384U;
}
static bool metadata_trim(metadata_span *v){
    size_t offset,n;if(!vr_management_trim_unicode_space(v->s,v->n,&offset,&n))return false;
    v->s+=offset;v->n=n;return true;
}
/* Exact decisive original cookie_enc priority. Only selected scalar default
 * fields; fallback secrets not read if decoded full Cookie is nonempty.
 * Original CR/LF normalize to space; restrict qualified header to printable
 * ASCII, other lexical forms held. No startup credential fallback. */
static bool metadata_cookie(vr_db_pool *db,control *c,char **header,size_t *length,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;
    char *raw=NULL,*sess=NULL,*jct=NULL;size_t raw_n=0,sn=0,jn=0;bool ok=false;
    *header=NULL;*length=0;
    if(stopped(c)||!vr_db_transaction_begin(db,&tx,e)||
       !metadata_query(tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY",&row,e)||
       !metadata_query(tx,"SET LOCAL statement_timeout='3s'",&row,e)||
       !metadata_query(tx,"SET LOCAL log_parameter_max_length=0",&row,e)||
       !metadata_query(tx,"SET LOCAL log_parameter_max_length_on_error=0",&row,e))goto done;
    static const char full[]=
      "WITH v AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='bilibili.auth'),'{}'::jsonb) j)"
      " SELECT CASE WHEN octet_length(j::text)<=2097152 AND jsonb_typeof(j->'cookie_enc')='string' AND octet_length(j->>'cookie_enc')<=65536 THEN j->>'cookie_enc' END,"
      " octet_length(j::text)<=2097152 AND (j->'cookie_enc' IS NULL OR jsonb_typeof(j->'cookie_enc')<>'string' OR octet_length(j->>'cookie_enc')<=65536) FROM v";
    if(stopped(c)||!metadata_query(tx,full,&row,e)||vr_db_result_rows(row)!=1U||!metadata_cell(row,1,"t")||
       !metadata_decode(row,0,&raw,&raw_n,e))goto done;
    if(!raw_n){
        vr_secret_compat_free(raw,raw_n);raw=NULL;
        static const char fallback[]=
          "WITH v AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='bilibili.auth'),'{}'::jsonb) j)"
          " SELECT CASE WHEN octet_length(j::text)<=2097152 AND jsonb_typeof(j->'sessdata_enc')='string' AND octet_length(j->>'sessdata_enc')<=65536 THEN j->>'sessdata_enc' END,"
          " CASE WHEN octet_length(j::text)<=2097152 AND jsonb_typeof(j->'bili_jct_enc')='string' AND octet_length(j->>'bili_jct_enc')<=65536 THEN j->>'bili_jct_enc' END,"
          " octet_length(j::text)<=2097152 AND (j->'sessdata_enc' IS NULL OR jsonb_typeof(j->'sessdata_enc')<>'string' OR octet_length(j->>'sessdata_enc')<=65536)"
          " AND (j->'bili_jct_enc' IS NULL OR jsonb_typeof(j->'bili_jct_enc')<>'string' OR octet_length(j->>'bili_jct_enc')<=65536) FROM v";
        if(stopped(c)||!metadata_query(tx,fallback,&row,e)||vr_db_result_rows(row)!=1U||!metadata_cell(row,2,"t")||
           !metadata_decode(row,0,&sess,&sn,e)||!metadata_decode(row,1,&jct,&jn,e))goto done;
        raw_n=(sn?9U+sn:0U)+(sn&&jn?2U:0U)+(jn?9U+jn:0U);
        raw=malloc(raw_n+1U);if(!raw)goto done;
        size_t off=0;
        if(sn){memcpy(raw+off,"SESSDATA=",9U);off+=9U;memcpy(raw+off,sess,sn);off+=sn;}
        if(sn&&jn){memcpy(raw+off,"; ",2U);off+=2U;}
        if(jn){memcpy(raw+off,"bili_jct=",9U);off+=9U;memcpy(raw+off,jct,jn);}
        raw[raw_n]=0;
    }
    if(stopped(c)||!raw)goto done;
    for(size_t i=0;i<raw_n;++i)if(raw[i]=='\r'||raw[i]=='\n')raw[i]=' ';
    metadata_span v={raw,raw_n};
    if(!metadata_trim(&v))goto done;
    if(v.n>=7U&&!strncasecmp(v.s,"cookie:",7U)){v.s+=7U;v.n-=7U;if(!metadata_trim(&v))goto done;}
    if(v.n>16384U)goto done;
    for(size_t i=0;i<v.n;++i){unsigned char ch=(unsigned char)v.s[i];if(ch<32U||ch>=127U)goto done;}
    *header=malloc(v.n+1U);if(!*header)goto done;
    memcpy(*header,v.s,v.n);(*header)[v.n]=0;*length=v.n;ok=true;
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    vr_secret_compat_free(raw,raw_n);vr_secret_compat_free(sess,sn);vr_secret_compat_free(jct,jn);
    return ok;
}
static bool metadata_add_term(metadata_terms *terms,metadata_span value){
    if(!metadata_trim(&value))return false;if(!value.n)return true;
    if(terms->n>=sizeof(terms->items)/sizeof(terms->items[0]))return false;
    terms->items[terms->n++]=value;return true;
}
static bool metadata_guard(const char *cookie,size_t n,metadata_terms *terms){
    if(!metadata_add_term(terms,(metadata_span){cookie,n}))return false;
    size_t pos=0;
    while(pos<n){
        size_t end=pos;while(end<n&&cookie[end]!=';')++end;
        const char *eq=memchr(cookie+pos,'=',end-pos);
        if(!metadata_add_term(terms,(metadata_span){cookie+pos,end-pos}))return false;
        if(eq&&!metadata_add_term(terms,(metadata_span){eq+1,(size_t)(cookie+end-eq-1)}))return false;
        pos=end+1U;
    }
    return true;
}
static bool metadata_bytes_safe(const char *raw,size_t n,const metadata_terms *terms,control *c){
    if(!raw||stopped(c))return false;
    for(size_t i=0;i<terms->n;++i){
        if(stopped(c))return false;
        metadata_span v=terms->items[i];if(v.n<=n&&memmem(raw,n,v.s,v.n))return false;
    }
    return true;
}
static bool metadata_strings_safe(yyjson_val *v,const metadata_terms *terms,unsigned depth,control *c){
    if(depth>128U||stopped(c))return false;
    if(yyjson_is_str(v))return metadata_bytes_safe(yyjson_get_str(v),yyjson_get_len(v),terms,c);
    if(yyjson_is_obj(v)){
        yyjson_val *key,*x;size_t i,n;yyjson_obj_foreach(v,i,n,key,x)
            if(!metadata_strings_safe(key,terms,depth+1U,c)||!metadata_strings_safe(x,terms,depth+1U,c))return false;
    }else if(yyjson_is_arr(v)){
        yyjson_val *x;size_t i,n;yyjson_arr_foreach(v,i,n,x)if(!metadata_strings_safe(x,terms,depth+1U,c))return false;
    }
    return true;
}
static bool metadata_private_json(const char *raw,size_t n,const metadata_terms *terms,control *c){
    if(!metadata_bytes_safe(raw,n,terms,c))return false;
    yyjson_doc *d=yyjson_read(raw,n,0U);
    bool ok=d&&metadata_strings_safe(yyjson_doc_get_root(d),terms,0,c);
    yyjson_doc_free(d);return ok;
}
typedef struct {const metadata_origin *origin;control *c;capture *body;curl_socket_t fd;bool opened,peer,rejected;} metadata_wire;
static curl_socket_t metadata_socket(void *opaque,curlsocktype purpose,struct curl_sockaddr *a){
    metadata_wire *w=opaque;
    if(w->opened||stopped(w->c)||purpose!=CURLSOCKTYPE_IPCXN||a->family!=AF_INET||
       a->addrlen!=sizeof(struct sockaddr_in)||a->socktype!=SOCK_STREAM||(a->protocol!=IPPROTO_TCP&&a->protocol!=0)){
        w->rejected=true;return CURL_SOCKET_BAD;}
    struct sockaddr_in addr;memcpy(&addr,&a->addr,sizeof(addr));
    if(addr.sin_family!=AF_INET||addr.sin_port!=htons(443)||addr.sin_addr.s_addr!=w->origin->pin.s_addr){w->rejected=true;return CURL_SOCKET_BAD;}
    curl_socket_t fd=socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,a->protocol);
    if(fd!=CURL_SOCKET_BAD){w->opened=true;w->fd=fd;}return fd;
}
static int metadata_prereq(void *opaque,char *remote,char *local,int rp,int lp){
    (void)local;(void)lp;metadata_wire *w=opaque;struct in_addr ip;
    struct sockaddr_in addr={0};socklen_t n=sizeof(addr);
    if(stopped(w->c)||!w->opened||w->peer||w->rejected||rp!=443||!remote||
       inet_pton(AF_INET,remote,&ip)!=1||ip.s_addr!=w->origin->pin.s_addr||
       getpeername(w->fd,(struct sockaddr*)&addr,&n)!=0||n!=sizeof(addr)||addr.sin_family!=AF_INET||
       addr.sin_port!=htons(443)||addr.sin_addr.s_addr!=w->origin->pin.s_addr){w->rejected=true;return CURL_PREREQFUNC_ABORT;}
    w->peer=true;return CURL_PREREQFUNC_OK;
}
static size_t metadata_collect(char *s,size_t a,size_t b,void *opaque){
    metadata_wire *w=opaque;return stopped(w->c)?0U:collect(s,a,b,w->body);
}
static bool trusted_metadata_fetch(bool categories,const metadata_origin *origin,const char *cookie,capture *body,control *c,vr_error *e){
    if(stopped(c)||!vr_curl_runtime_init(e))return false;
    char url[256];int len;
    if(categories){
        struct timespec t;if(clock_gettime(CLOCK_REALTIME,&t)!=0||t.tv_sec<0||
            (uint64_t)t.tv_sec>(uint64_t)(INT64_MAX-999)/1000U||t.tv_nsec<0||t.tv_nsec>=1000000000L)return false;
        if(strcmp(origin->host,"member.bilibili.com"))return false;
        len=snprintf(url,sizeof(url),"https://member.bilibili.com/x/vupre/web/archive/pre?ts=%" PRId64,
            (int64_t)t.tv_sec*1000+t.tv_nsec/1000000);
    }else{
        if(strcmp(origin->host,"api.bilibili.com"))return false;
        len=snprintf(url,sizeof(url),"https://api.bilibili.com/x/member/web/account");
    }
    int64_t now=monotonic_ms();if(len<=0||(size_t)len>=sizeof(url)||now<0||now>=c->deadline_ms)return false;
    int64_t remaining=c->deadline_ms-now;long timeout=remaining>15000?15000L:(long)remaining;
    CURL *easy=curl_easy_init();if(!easy)return false;
    metadata_wire wire={.origin=origin,.c=c,.body=body};
    struct curl_slist *pins=curl_slist_append(NULL,origin->resolve);
    bool ok=false;long code=0,port=0;char *peer=NULL,*effective=NULL;struct in_addr ip;
    if(!pins)goto done;
#define SET(k,v) do{if(curl_easy_setopt(easy,k,v)!=CURLE_OK)goto done;}while(0)
    SET(CURLOPT_URL,url);SET(CURLOPT_RESOLVE,pins);SET(CURLOPT_HTTPGET,1L);SET(CURLOPT_PROTOCOLS_STR,"https");
    SET(CURLOPT_PROXY,"");SET(CURLOPT_NOPROXY,"*");SET(CURLOPT_FOLLOWLOCATION,0L);SET(CURLOPT_MAXREDIRS,0L);
    SET(CURLOPT_NETRC,(long)CURL_NETRC_IGNORED);SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_SSL_VERIFYHOST,2L);SET(CURLOPT_SSLVERSION,(long)CURL_SSLVERSION_TLSv1_2);
    SET(CURLOPT_HTTP_VERSION,(long)CURL_HTTP_VERSION_1_1);SET(CURLOPT_IPRESOLVE,(long)CURL_IPRESOLVE_V4);
    SET(CURLOPT_FRESH_CONNECT,1L);SET(CURLOPT_FORBID_REUSE,1L);SET(CURLOPT_VERBOSE,0L);SET(CURLOPT_NOSIGNAL,1L);
    SET(CURLOPT_TIMEOUT_MS,timeout);SET(CURLOPT_CONNECTTIMEOUT_MS,timeout);SET(CURLOPT_USERAGENT,"videoroll/0.1");SET(CURLOPT_COOKIE,cookie);
    SET(CURLOPT_OPENSOCKETFUNCTION,metadata_socket);SET(CURLOPT_OPENSOCKETDATA,&wire);
    SET(CURLOPT_PREREQFUNCTION,metadata_prereq);SET(CURLOPT_PREREQDATA,&wire);
    SET(CURLOPT_NOPROGRESS,0L);SET(CURLOPT_XFERINFOFUNCTION,progress);SET(CURLOPT_XFERINFODATA,c);
    SET(CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)RESPONSE_LIMIT);SET(CURLOPT_WRITEFUNCTION,metadata_collect);SET(CURLOPT_WRITEDATA,&wire);
#undef SET
    if(stopped(c)||curl_easy_perform(easy)!=CURLE_OK||stopped(c)||!wire.peer||wire.rejected||
       curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&code)!=CURLE_OK||code<200||code>=300||
       curl_easy_getinfo(easy,CURLINFO_PRIMARY_IP,&peer)!=CURLE_OK||!peer||inet_pton(AF_INET,peer,&ip)!=1||
       ip.s_addr!=origin->pin.s_addr||curl_easy_getinfo(easy,CURLINFO_PRIMARY_PORT,&port)!=CURLE_OK||port!=443||
       curl_easy_getinfo(easy,CURLINFO_EFFECTIVE_URL,&effective)!=CURLE_OK||!effective||strcmp(effective,url))goto done;
    ok=true;
done:
    curl_easy_cleanup(easy);curl_slist_free_all(pins);return ok;
}
#endif
int vr_bilibili_metadata_read_qualified(vr_db_pool *db,bool categories,const vr_bili_metadata_authority *authority,
    const atomic_bool *cancelled,const atomic_bool *stopping,int64_t deadline_ms,char **response,vr_error *e){
    if(!response||*response)return 500;
#if !defined(VR_BILI_METADATA_TRUSTED_SOURCE)
    (void)db;(void)categories;(void)authority;(void)cancelled;(void)stopping;(void)deadline_ms;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"Bilibili trusted metadata is not qualified");return 501;
#else
    if(authority!=&metadata_authority_marker||!db||!cancelled||!stopping||!e){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"Bilibili trusted metadata authority is not qualified");return 501;}
    metadata_origin member={0},api={0};unsigned char expected[32],actual[32];
    if(!metadata_origin_init(&member,"member.bilibili.com",VR_BILI_METADATA_MEMBER_PIN)||
       !metadata_origin_init(&api,"api.bilibili.com",VR_BILI_METADATA_API_PIN)||
       member.pin.s_addr==api.pin.s_addr||!metadata_expected_digest(expected)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"Bilibili trusted metadata origin is not qualified");return 501;}
    int64_t now=monotonic_ms();if(now<0||now>INT64_MAX-22000||deadline_ms<=now)return 503;
    control c={cancelled,stopping,deadline_ms<now+22000?deadline_ms:now+22000};
    char *cookie=NULL,*canonical=NULL;size_t n=0,canonical_n=0;capture body={0};
    metadata_terms terms={0};vr_json_document *parsed=NULL;yyjson_doc *plain=NULL;yyjson_mut_doc *out=NULL;
    int status=501;
    if(stopped(&c)){status=503;goto done;}
    if(!metadata_cookie(db,&c,&cookie,&n,e))goto done;
    if(!n){status=400;goto done;}
    if(!vr_crypto_sha256((const unsigned char*)cookie,n,actual)||!vr_crypto_constant_time_equal(expected,actual,32U)||
       !metadata_guard(cookie,n,&terms))goto done;
    if(stopped(&c)){status=503;goto done;}
    if(!trusted_metadata_fetch(categories,categories?&member:&api,cookie,&body,&c,e)){status=stopped(&c)?503:502;goto done;}
    if(!metadata_private_json(body.data,body.size,&terms,&c)||
       !vr_json_parse(body.data,body.size,RESPONSE_LIMIT,&parsed,e)||
       !vr_json_write_canonical(parsed,RESPONSE_LIMIT,&canonical,&canonical_n,e)||
       !(plain=yyjson_read(canonical,canonical_n,0U))){status=502;goto done;}
    yyjson_val *root=yyjson_doc_get_root(plain);int64_t code;
    if(!i64(yyjson_obj_get(root,"code"),&code)||code!=0){status=categories?502:401;goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out){status=500;goto done;}
    yyjson_mut_val *result=categories?types(out,root):me(out,root);
    if(!result){status=502;goto done;}
    yyjson_mut_doc_set_root(out,result);*response=yyjson_mut_write(out,0U,NULL);
    if(!*response){status=500;goto done;}
    if(!metadata_private_json(*response,strlen(*response),&terms,&c)){status=502;goto done;}
    status=stopped(&c)?503:200;
done:
    if(stopped(&c))status=503;
    if(status!=200){if(*response){vr_crypto_clear(*response,strlen(*response));free(*response);*response=NULL;}
        vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==500?VR_ERROR_INTERNAL:VR_ERROR_UNAVAILABLE,
            "%s",status==400?"Bilibili Cookie is missing":"Bilibili trusted metadata unavailable or not qualified");}
    vr_crypto_clear(expected,sizeof(expected));vr_crypto_clear(actual,sizeof(actual));
    vr_secret_compat_free(cookie,n);vr_secret_compat_free(body.data,body.size);vr_secret_compat_free(canonical,canonical_n);
    vr_json_document_free(parsed);yyjson_doc_free(plain);yyjson_mut_doc_free(out);return status;
#endif
}
int vr_bilibili_metadata_read(vr_db_pool *db,bool categories,const atomic_bool *cancelled,
                              const atomic_bool *stopping,int64_t deadline_ms,char **response,vr_error *e){
    control c={cancelled,stopping,deadline_ms};
    char *cookie=NULL,*canonical=NULL;size_t n=0,canonical_n=0;int status=500;
    CURLU *url=NULL;capture body={0};vr_json_document *parsed=NULL;
    yyjson_doc *plain=NULL;yyjson_mut_doc *out=NULL;
    *response=NULL;
    if(stopped(&c)){status=502;goto done;}
    if(!vr_bilibili_cookie_header(db,&cookie,&n,e)){
        status=e->code==VR_ERROR_INVALID_ARGUMENT?400:e->code==VR_ERROR_UNAVAILABLE?502:500;goto done;
    }
    if(stopped(&c)){status=502;goto done;}
    if(!n){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"Bilibili Cookie is missing");status=400;goto done;}
    if(!vr_curl_runtime_init(e)){status=502;goto done;}
    url=endpoint(categories,e);
    if(!url){status=e->code==VR_ERROR_INVALID_ARGUMENT?400:500;goto done;}
    if(!fetch(url,cookie,&body,&c,e)||stopped(&c)){status=502;goto done;}
    vr_secret_compat_free(cookie,n);cookie=NULL;n=0;
    if(!vr_json_parse(body.data,body.size,RESPONSE_LIMIT,&parsed,e)||
       !vr_json_write_canonical(parsed,RESPONSE_LIMIT,&canonical,&canonical_n,e)||
       !(plain=yyjson_read(canonical,canonical_n,0U))){status=502;goto done;}
    yyjson_val *root=yyjson_doc_get_root(plain);int64_t code;
    if(!i64(yyjson_obj_get(root,"code"),&code)||code!=0){status=categories?502:401;goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *result=categories?types(out,root):me(out,root);
    if(!result){status=502;goto done;}
    yyjson_mut_doc_set_root(out,result);
    *response=yyjson_mut_write(out,0U,NULL);
    if(!*response)goto done;
    status=200;
done:
    vr_secret_compat_free(cookie,n);if(url)curl_url_cleanup(url);free(body.data);free(canonical);
    vr_json_document_free(parsed);yyjson_doc_free(plain);yyjson_mut_doc_free(out);return status;
}
