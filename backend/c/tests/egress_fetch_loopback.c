#define _POSIX_C_SOURCE 200809L
#include "videoroll/egress_fetch_contract.h"
#include "egress_fetch_fixture.h"
#include "videoroll/egress_fetch_response.h"
#include "yyjson.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
/* This executable is a fixture, not a general transport. No arbitrary
 * port, host, protocol, URL path, DNS, or server. TLS is a fixed
 * synthetic-name/loopback map with private CA only. */
#define PREFIX "http://127.0.0.1:18098"
#define TLS_PREFIX "https://synthetic.invalid"
#define TLS_WRONG "https://wrong.synthetic.invalid"
#define CA_MAX (64U*1024U)
#define MAX_FIELDS 256U
#define MAX_HEADER (128U*1024U)
typedef struct {bool tls;struct curl_blob ca;} fixture_config;
typedef struct {
    vr_egress_response_field fields[MAX_FIELDS];
    size_t count,header_bytes;
    vr_egress_response_body body;
    bool headers_done,failed,stop_body,stop_head;
    unsigned sockets,code,hop,redirects;
    uint16_t port;
    const char *url;
    const atomic_bool *cancel;
} fixture;
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000L;
}
bool vr_egress_fixture_private_net(const char *parent,const char *expected){
    char actual[128];ssize_t n=readlink("/proc/self/ns/net",actual,sizeof(actual)-1U);
    if(n<=0)return false;
    actual[n]=0;if(!strcmp(actual,parent)||strcmp(actual,expected))return false;
    struct if_nameindex *list=if_nameindex();if(!list)return false;
    bool lo=false,other=false;
    for(struct if_nameindex *p=list;p->if_index;++p){if(!strcmp(p->if_name,"lo"))lo=true;else other=true;}
    if_freenameindex(list);return lo&&!other;
}
static bool allowed_path(const char *p){
    static const char *const paths[]={"/plain","/echo","/long","/exact","/binary","/rate-limit","/redirect",
        "/redirect-private","/redirect-loop","/redirect-missing","/redirect-absolute","/slow-redirect","/slow-body",
        "/redirect-slow-payload","/binary-slow","/redirect-tls-wrong","/redirect-tls-port",
        "/redirect-tls-scheme","/redirect-tls-other","/redirect-tls-valid","/slow-hold"};
    for(size_t i=0;i<sizeof(paths)/sizeof(paths[0]);++i)if(!strcmp(p,paths[i]))return true;
    return false;
}
static const char *url_prefix(const char *s,size_t n,bool tls){
    if(!s||strlen(s)!=n)return NULL;
    const char *prefixes[]={tls?TLS_PREFIX:PREFIX,tls?TLS_WRONG:NULL};
    for(size_t i=0;i<2U;++i){
        const char *prefix=prefixes[i];if(!prefix)continue;
        size_t len=strlen(prefix);
        if(n>len&&!memcmp(s,prefix,len)&&allowed_path(s+len))return prefix;
    }
    return NULL;
}
#ifndef VR_EGRESS_FIXTURE_LIBRARY
static bool read_fixture_file(int dir,const char *name,unsigned char *bytes,size_t cap,size_t *length){
    int fd=openat(dir,name,O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
    if(fd<0)return false;
    struct stat st;bool ok=false;size_t used=0;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode))goto done;
    while(used<cap){
        ssize_t n=read(fd,bytes+used,cap-used);
        if(n<0&&errno==EINTR)continue;
        if(n<0)goto done;
        if(n==0){ok=true;break;}
        used+=(size_t)n;
    }
    if(ok)*length=used;
done:
    close(fd);return ok;
}
static bool fixture_ca(const char *root,const char *name,fixture_config *config){
    static const char prefix[]="/tmp/vr-egress-tls-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U)||strchr(root+sizeof(prefix)-1U,'/')||
       (strcmp(name,"ca.pem")&&strcmp(name,"other-ca.pem")))return false;
    int dir=open(root,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);if(dir<0)return false;
    unsigned char marker[32];size_t len;
    bool ok=read_fixture_file(dir,".vr_tls_fixture",marker,sizeof(marker),&len)&&len==14U&&!memcmp(marker,"synthetic-only",14U);
    unsigned char *ca=ok?malloc(CA_MAX+1U):NULL;
    ok=ca&&read_fixture_file(dir,name,ca,CA_MAX+1U,&len)&&len>0U&&len<=CA_MAX;
    close(dir);
    if(!ok){free(ca);return false;}
    config->ca=(struct curl_blob){ca,len,CURL_BLOB_COPY};return true;
}
#endif
static curl_socket_t open_socket(void *arg,curlsocktype purpose,struct curl_sockaddr *address){
    fixture *f=arg;
    if((f->cancel&&atomic_load(f->cancel))||!address||purpose!=CURLSOCKTYPE_IPCXN||address->family!=AF_INET||address->socktype!=SOCK_STREAM||
       address->protocol!=IPPROTO_TCP||address->addrlen!=sizeof(struct sockaddr_in))return CURL_SOCKET_BAD;
    struct sockaddr_in in;memcpy(&in,&address->addr,sizeof(in));
    if(in.sin_family!=AF_INET||ntohl(in.sin_addr.s_addr)!=INADDR_LOOPBACK||ntohs(in.sin_port)!=f->port)return CURL_SOCKET_BAD;
    if(f->sockets++)return CURL_SOCKET_BAD; /* fixture permits one dial only per hop */
    return socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,IPPROTO_TCP);
}
static void clear_fields(fixture *f){
    for(size_t i=0;i<f->count;++i){free((void*)f->fields[i].name);free((void*)f->fields[i].value);}
    f->count=0;
}
static void clear(fixture *f){clear_fields(f);vr_egress_response_body_clear(&f->body);}
static size_t header_cb(char *p,size_t size,size_t count,void *arg){
    fixture *f=arg;
    if(size&&count>SIZE_MAX/size){f->failed=true;return 0;}
    size_t n=size*count;if(n>MAX_HEADER-f->header_bytes){f->failed=true;return 0;}
    f->header_bytes+=n;
    if(n>=5U&&!memcmp(p,"HTTP/",5U)){
        clear_fields(f);f->headers_done=false;f->code=0;
        char *space=memchr(p,' ',n);
        if(!space||(size_t)(p+n-space)<4U){f->failed=true;return 0;}
        for(size_t i=1U;i<=3U;++i){
            if(space[i]<'0'||space[i]>'9'){f->failed=true;return 0;}
            f->code=f->code*10U+(unsigned)(space[i]-'0');
        }
        return n;
    }
    if(f->headers_done)return n; /* response trailers not HeaderMap */
    if(n<2U||p[n-2U]!='\r'||p[n-1U]!='\n'){f->failed=true;return 0;}
    if(n==2U){
        f->headers_done=true;
        if(f->code>=200U){
            char *ignored=NULL;vr_egress_fetch_error error;
            bool ok=vr_egress_response_project(f->code,f->url,strlen(f->url),f->fields,f->count,
                f->hop,f->redirects,&f->body,&ignored,&error);
            free(ignored);
            bool redir=f->code==301U||f->code==302U||f->code==303U||f->code==307U||f->code==308U;
            /* Original does not read redirect or denied MIME body. The
             * intentional callback abort is handled only after verified
             * peer and status; all other callback failures remain 502. */
            if(redir||!ok){f->stop_head=true;return 0;}
        }
        return n;
    }
    char *colon=memchr(p,':',n-2U);
    if(!colon||colon==p||f->count==MAX_FIELDS){f->failed=true;return 0;}
    size_t name_len=(size_t)(colon-p);
    char *start=colon+1,*end=p+n-2U;
    while(start<end&&(*start==' '||*start=='\t'))++start;
    while(end>start&&(end[-1]==' '||end[-1]=='\t'))--end;
    size_t value_len=(size_t)(end-start);
    char *name=malloc(name_len+1U);unsigned char *value=malloc(value_len+1U);
    if(!name||!value){free(name);free(value);f->failed=true;return 0;}
    memcpy(name,p,name_len);name[name_len]=0;memcpy(value,start,value_len);value[value_len]=0;
    f->fields[f->count++]=(vr_egress_response_field){name,name_len,value,value_len};
    return n;
}
static size_t body_cb(char *p,size_t size,size_t count,void *arg){
    fixture *f=arg;
    if(size&&count>SIZE_MAX/size){f->failed=true;return 0;}
    size_t n=size*count;
    if(!f->headers_done||!vr_egress_response_body_append(&f->body,(unsigned char*)p,n)){f->failed=true;return 0;}
    if(f->body.truncated){f->stop_body=true;return 0;}
    return n;
}
static bool append_header(struct curl_slist **list,const char *name,const char *value){
    size_t a=strlen(name),b=strlen(value);char *line=malloc(a+b+3U);if(!line)return false;
    memcpy(line,name,a);line[a]=':';line[a+1U]=' ';memcpy(line+a+2U,value,b+1U);
    struct curl_slist *next=curl_slist_append(*list,line);free(line);
    if(!next)return false;
    *list=next;return true;
}
static int poll_cancel(void *arg,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;
    fixture *f=arg;return f->cancel&&atomic_load(f->cancel)?1:0;
}
static bool one_hop(const fixture_config *config,const vr_egress_fetch_payload *req,const char *url,unsigned hop,int64_t deadline,const atomic_bool *cancel,
    char **out,vr_egress_fetch_error *e){
    *out=NULL;*e=(vr_egress_fetch_error){502,"egress fetch failed"};
    fixture f={.url=url,.hop=hop,.redirects=req->redirects,.port=config->tls?443U:18098U,.cancel=cancel};CURL *curl=NULL;struct curl_slist *headers=NULL,*resolve=NULL;bool ok=false;
    const char *prefix=url_prefix(url,strlen(url),config->tls);
    if((cancel&&atomic_load(cancel))||!prefix||!vr_egress_response_body_init(&f.body,(size_t)req->max_bytes))goto done;
    int64_t now=now_ms();if(now<0||now>=deadline)goto done;
    curl=curl_easy_init();if(!curl)goto done;
    const char *pin=!config->tls?"127.0.0.1:18098:127.0.0.1":
        (!strcmp(prefix,TLS_PREFIX)?"synthetic.invalid:443:127.0.0.1":"wrong.synthetic.invalid:443:127.0.0.1");
    resolve=curl_slist_append(NULL,pin);if(!resolve)goto done;
    bool accept=false;
    for(size_t i=0;i<req->count;++i){
        if(!strcmp(req->fields[i].name,"accept"))accept=true;
        if(!append_header(&headers,req->fields[i].name,req->fields[i].value))goto done;
    }
    if(!accept&&!append_header(&headers,"Accept",""))goto done;
#define SET(opt,val) do{if(curl_easy_setopt(curl,opt,val)!=CURLE_OK)goto done;}while(0)
    SET(CURLOPT_URL,url);SET(CURLOPT_PROTOCOLS_STR,config->tls?"https":"http");
    SET(CURLOPT_REDIR_PROTOCOLS_STR,config->tls?"https":"http");
    if(config->tls){
        SET(CURLOPT_SSL_VERIFYHOST,2L);SET(CURLOPT_SSL_VERIFYPEER,1L);
        SET(CURLOPT_CAINFO_BLOB,&config->ca);SET(CURLOPT_SSL_SESSIONID_CACHE,0L);
    }
    SET(CURLOPT_FOLLOWLOCATION,0L);SET(CURLOPT_PROXY,"");SET(CURLOPT_NOPROXY,"*");
    SET(CURLOPT_NETRC,(long)CURL_NETRC_IGNORED);SET(CURLOPT_HTTPAUTH,(long)CURLAUTH_NONE);
    SET(CURLOPT_HTTP_VERSION,(long)CURL_HTTP_VERSION_1_1);SET(CURLOPT_HTTPGET,1L);
    SET(CURLOPT_IPRESOLVE,(long)CURL_IPRESOLVE_V4);SET(CURLOPT_INTERFACE,"lo");
    SET(CURLOPT_RESOLVE,resolve);SET(CURLOPT_FRESH_CONNECT,1L);SET(CURLOPT_FORBID_REUSE,1L);
    SET(CURLOPT_NOSIGNAL,1L);SET(CURLOPT_TIMEOUT_MS,(long)(deadline-now));SET(CURLOPT_CONNECTTIMEOUT_MS,(long)(deadline-now));
    SET(CURLOPT_OPENSOCKETFUNCTION,open_socket);SET(CURLOPT_OPENSOCKETDATA,&f);
    SET(CURLOPT_HTTPHEADER,headers);SET(CURLOPT_HEADERFUNCTION,header_cb);SET(CURLOPT_HEADERDATA,&f);
    SET(CURLOPT_WRITEFUNCTION,body_cb);SET(CURLOPT_WRITEDATA,&f);
    SET(CURLOPT_NOPROGRESS,0L);SET(CURLOPT_XFERINFOFUNCTION,poll_cancel);SET(CURLOPT_XFERINFODATA,&f);
#undef SET
    CURLcode code=curl_easy_perform(curl);
    if((cancel&&atomic_load(cancel))||f.failed||!f.headers_done||f.sockets!=1U||
       (code!=CURLE_OK&&!(code==CURLE_WRITE_ERROR&&(f.stop_head||(f.stop_body&&f.body.truncated)))))goto done;
    char *ip=NULL;long port=0,http=0;
    if(curl_easy_getinfo(curl,CURLINFO_PRIMARY_IP,&ip)!=CURLE_OK||!ip||strcmp(ip,"127.0.0.1")||
       curl_easy_getinfo(curl,CURLINFO_PRIMARY_PORT,&port)!=CURLE_OK||port!=(long)f.port||
       curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&http)!=CURLE_OK||http<100||http>999||(unsigned)http!=f.code)goto done;
    ok=vr_egress_response_project((unsigned)http,url,strlen(url),f.fields,f.count,hop,req->redirects,&f.body,out,e);
done:
    if(curl)curl_easy_cleanup(curl);
    curl_slist_free_all(headers);curl_slist_free_all(resolve);clear(&f);return ok;
}
static char *error_json(vr_egress_fetch_error e){
    char buf[256];int n=snprintf(buf,sizeof(buf),"{\"status\":%u,\"detail\":\"%s\"}",e.status,e.detail);
    if(n<0||(size_t)n>=sizeof(buf))return NULL;
    char *out=malloc((size_t)n+1U);if(out)memcpy(out,buf,(size_t)n+1U);return out;
}
static char *execute_fixture(const fixture_config *config,const char *raw,size_t n,const atomic_bool *cancel){
    vr_egress_fetch_payload req;vr_egress_fetch_error e;char *result=NULL;
    if(!vr_egress_fetch_parse(raw,n,&req,&e))return error_json(e);
    vr_egress_fetch_safe_headers(&req);
    if(!url_prefix(req.url,req.url_len,config->tls)){
        result=error_json((vr_egress_fetch_error){403,"egress URL is invalid"});goto done;
    }
    char current[128];memcpy(current,req.url,req.url_len+1U);
    int64_t start=now_ms();int64_t deadline=start+(int64_t)(req.timeout*1000.0);
    if(start<0){result=error_json((vr_egress_fetch_error){502,"egress fetch failed"});goto done;}
    for(unsigned hop=0;hop<=req.redirects;++hop){
        char *out=NULL;
        if(!one_hop(config,&req,current,hop,deadline,cancel,&out,&e)){result=error_json(e);break;}
        yyjson_doc *d=yyjson_read(out,strlen(out),0);yyjson_val *root=d?yyjson_doc_get_root(d):NULL;
        if(!root){free(out);result=error_json((vr_egress_fetch_error){502,"egress fetch failed"});break;}
        if(yyjson_get_uint(yyjson_obj_get(root,"status"))==200U){yyjson_doc_free(d);result=out;break;}
        yyjson_val *location=yyjson_obj_get(root,"location");const char *s=yyjson_get_str(location);size_t len=yyjson_get_len(location);
        bool permitted=false;
        if(s&&strlen(s)==len){
            if(allowed_path(s)){const char *prefix=url_prefix(current,strlen(current),config->tls);
                if(prefix){snprintf(current,sizeof(current),"%s%s",prefix,s);permitted=true;}}
            else if(url_prefix(s,len,config->tls)){snprintf(current,sizeof(current),"%s",s);permitted=true;}
        }
        yyjson_doc_free(d);free(out);
        if(!permitted){result=error_json((vr_egress_fetch_error){403,"egress URL port is not allowed"});break;}
    }
done:
    vr_egress_fetch_clear(&req);return result;
}
char *vr_egress_fixture_http(const char *raw,size_t n,const atomic_bool *cancel){
    const fixture_config config={0};
    return execute_fixture(&config,raw,n,cancel);
}
#ifndef VR_EGRESS_FIXTURE_LIBRARY
int main(int argc,char **argv){
    /* No socket-open callback can execute outside the verified private
     * loopback-only namespace created by the fixture harness. */
    bool tls=argc==6&&!strcmp(argv[1],"--tls-fixture-only");
    if((!tls&&(argc!=4||strcmp(argv[1],"--fixture-only")))||!vr_egress_fixture_private_net(argv[2],argv[3]))return 2;
    fixture_config config={.tls=tls};
    if(tls&&!fixture_ca(argv[4],argv[5],&config))return 2;
    char raw[32769];size_t n=fread(raw,1,sizeof(raw),stdin);
    if(curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK){free(config.ca.data);return 2;}
    char *result=execute_fixture(&config,raw,n,NULL);
    bool ok=result!=NULL;if(result)puts(result);
    free(result);curl_global_cleanup();free(config.ca.data);return ok?0:2;
}
#endif
