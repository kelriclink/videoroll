#define _POSIX_C_SOURCE 200809L
#include "videoroll/bilibili_wire_draft.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/crypto.h"
#include "videoroll/egress_policy.h"
#include <curl/curl.h>
#include <openssl/evp.h>
#include <netinet/in.h>
#include <yyjson.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#define BODY_MAX (2U*1024U*1024U)
#define CHUNK_MAX (64U*1024U*1024U)
#define FILE_MAX (UINT64_C(80)*1024U*1024U*1024U)
#define PART_MAX 25000U
#define MEMBER "https://member.bilibili.com"
#define AGENT "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/131 Safari/537.36"
typedef struct {char cookie[65536],csrf[1025];} secrets;
typedef struct {char *text;size_t size;char etag[1025];bool bad_etag;const atomic_bool *cancel;} response;
typedef struct {char url[4096],auth[4097],name[201],id[1025];uint64_t chunk;int64_t cid;} target;
typedef struct {const char *key,*value;} pair;
static bool enabled(void){
#if defined(VR_ENABLE_QUALIFIED_BILI_WIRE_DRAFT) && VR_ENABLE_QUALIFIED_BILI_WIRE_DRAFT == 1
    return true;
#else
    return false;
#endif
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static vr_bili_wire_outcome held(vr_error *e){vr_error_set(e,VR_ERROR_CONFLICT,"%s","Bilibili transport not qualified");return VR_BILI_WIRE_HELD;}
static vr_bili_wire_outcome result(vr_bili_wire_outcome o,vr_error *e){
    if(o==VR_BILI_WIRE_OK){vr_error_clear(e);return o;}
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",o==VR_BILI_WIRE_RATE_LIMITED?"Bilibili confirmed rate limit":
        o==VR_BILI_WIRE_REJECTED?"Bilibili rejected upload/submission":"Bilibili transport outcome uncertain; verify before retry");
    return o;
}
static bool visible(const char *s,size_t cap){
    size_t n=s?strnlen(s,cap):0;if(!n||n==cap)return false;
    for(size_t i=0;i<n;i++)if((unsigned char)s[i]<32U||(unsigned char)s[i]==127U)return false;
    return true;
}
static bool authorize(const vr_bili_wire_operator *op,vr_bili_wire_stage stage,const struct stat *st,
    const char *doc,size_t n,const atomic_bool *c,vr_error *e){
    return enabled()&&op&&op->authorize&&op->credential&&active(c)&&op->authorize(op->context,stage,st,doc,n,c,e)&&active(c);
}
static bool csrf_token(const char *s){
    if(!s||strlen(s)!=32U)return false;for(size_t i=0;i<32U;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;return true;
}
static bool credentials(const vr_bili_wire_operator *op,secrets *s,const atomic_bool *c,vr_error *e){
    return op->credential(op->context,s->cookie,sizeof(s->cookie),s->csrf,sizeof(s->csrf),c,e)&&
       visible(s->cookie,sizeof(s->cookie))&&visible(s->csrf,sizeof(s->csrf))&&csrf_token(s->csrf)&&active(c);
}
static void reset(response *r){if(r->text){vr_crypto_clear(r->text,r->size);free(r->text);}memset(r,0,sizeof(*r));}
static size_t receive(char *p,size_t w,size_t n,void *ctx){
    response *r=ctx;if(w&&n>SIZE_MAX/w)return 0;size_t k=w*n;
    if(!active(r->cancel)||k>BODY_MAX-r->size)return 0;
    char *next=realloc(r->text,r->size+k+1U);if(!next)return 0;
    r->text=next;memcpy(next+r->size,p,k);r->size+=k;next[r->size]=0;return k;
}
static size_t header(char *p,size_t w,size_t n,void *ctx){
    response *r=ctx;if(w&&n>SIZE_MAX/w)return 0;size_t k=w*n;
    if(k>=5U&&!strncasecmp(p,"ETag:",5)){
        size_t a=5,b=k;while(a<b&&(p[a]==' '||p[a]=='\t'||p[a]=='"'))a++;
        while(b>a&&(p[b-1]==' '||p[b-1]=='\r'||p[b-1]=='\n'||p[b-1]=='\t'||p[b-1]=='"'))b--;
        if(b-a>=sizeof(r->etag)||memchr(p+a,0,b-a)){r->bad_etag=true;return k;}
        memcpy(r->etag,p+a,b-a);r->etag[b-a]=0;
        if(*r->etag&&!visible(r->etag,sizeof(r->etag)))r->bad_etag=true;
    }return k;
}
static int cancelled(void *p,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;return active(p)?0:1;
}
static curl_socket_t open_public(void *unused,curlsocktype purpose,struct curl_sockaddr *a){
    (void)unused;struct sockaddr_storage storage={0};
    if(!a||purpose!=CURLSOCKTYPE_IPCXN||(size_t)a->addrlen>sizeof(storage)||
       (a->family!=AF_INET&&a->family!=AF_INET6)||a->socktype!=SOCK_STREAM)return CURL_SOCKET_BAD;
    if((a->family==AF_INET&&(size_t)a->addrlen!=sizeof(struct sockaddr_in))||
       (a->family==AF_INET6&&(size_t)a->addrlen!=sizeof(struct sockaddr_in6)))return CURL_SOCKET_BAD;
    memcpy(&storage,&a->addr,(size_t)a->addrlen);
    if(!vr_egress_public_address(&storage))return CURL_SOCKET_BAD;
    return socket(a->family,a->socktype,a->protocol);
}
static bool list_add(struct curl_slist **list,const char *s){
    struct curl_slist *next=curl_slist_append(*list,s);if(!next)return false;*list=next;return true;
}
static bool secret_header(struct curl_slist **list,const char *key,const char *s){
    size_t n=strlen(key)+strlen(s)+1U;char *v=malloc(n);if(!v)return false;
    (void)snprintf(v,n,"%s%s",key,s);bool ok=list_add(list,v);vr_crypto_clear(v,n);free(v);return ok;
}
static void clear_headers(struct curl_slist *v){
    for(struct curl_slist *p=v;p;p=p->next)if(p->data)vr_crypto_clear(p->data,strlen(p->data));
    curl_slist_free_all(v);
}
static char *query_url(CURL *c,const char *base,const pair *pairs,size_t n){
    char *out=malloc(65536U);if(!out)return NULL;size_t used=strlen(base);if(used>=65536U){free(out);return NULL;}
    memcpy(out,base,used+1U);
    for(size_t i=0;i<n;i++){
        char *a=curl_easy_escape(c,pairs[i].key,0),*b=curl_easy_escape(c,pairs[i].value,0);
        if(!a||!b||strlen(a)+strlen(b)+3U>65536U-used){
            curl_free(a);if(b){vr_crypto_clear(b,strlen(b));curl_free(b);}vr_crypto_clear(out,used);free(out);return NULL;}
        int m=snprintf(out+used,65536U-used,"%c%s=%s",i?'&':'?',a,b);
        curl_free(a);vr_crypto_clear(b,strlen(b));curl_free(b);if(m<0){vr_crypto_clear(out,used);free(out);return NULL;}used+=(size_t)m;
    }return out;
}
static CURLcode wire_content(const char *method,const char *base,const pair *pairs,size_t n,const secrets *s,
    const char *auth,const void *body,size_t length,const char *content_type,const atomic_bool *cancel,response *r,long *status,vr_error *e){
    *status=0;r->cancel=cancel;
    if(!enabled()||!active(cancel)||!vr_curl_runtime_init(e))return CURLE_FAILED_INIT;
    CURL *c=curl_easy_init();struct curl_slist *h=NULL;char *url=NULL;CURLcode code=CURLE_FAILED_INIT;
    if(!c||(url=query_url(c,base,pairs,n))==NULL)goto done;
    if(s&&(!secret_header(&h,"Cookie: ",s->cookie)||!list_add(&h,"Referer: " MEMBER "/")||!list_add(&h,"Origin: " MEMBER)))goto done;
    if(auth&&!secret_header(&h,"x-upos-auth: ",auth))goto done;
    if(body&&(!content_type||!list_add(&h,content_type)))goto done;
#define SET(opt,val) do{code=curl_easy_setopt(c,opt,val);if(code!=CURLE_OK)goto done;}while(0)
    SET(CURLOPT_URL,url);SET(CURLOPT_PROTOCOLS_STR,"https");SET(CURLOPT_REDIR_PROTOCOLS_STR,"https");
    SET(CURLOPT_OPENSOCKETFUNCTION,open_public);SET(CURLOPT_FOLLOWLOCATION,0L);SET(CURLOPT_FRESH_CONNECT,1L);SET(CURLOPT_FORBID_REUSE,1L);SET(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);SET(CURLOPT_PROXY,"");SET(CURLOPT_NOPROXY,"*");
    SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_SSL_VERIFYHOST,2L);SET(CURLOPT_NOSIGNAL,1L);
    SET(CURLOPT_USERAGENT,AGENT);SET(CURLOPT_TIMEOUT,s?45L:180L);
    SET(CURLOPT_HTTPHEADER,h);SET(CURLOPT_CUSTOMREQUEST,method);
    if(strcmp(method,"GET")){SET(CURLOPT_POSTFIELDS,body?body:"");SET(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)length);}
    SET(CURLOPT_WRITEFUNCTION,receive);SET(CURLOPT_WRITEDATA,r);SET(CURLOPT_HEADERFUNCTION,header);SET(CURLOPT_HEADERDATA,r);
    SET(CURLOPT_XFERINFOFUNCTION,cancelled);SET(CURLOPT_XFERINFODATA,cancel);SET(CURLOPT_NOPROGRESS,0L);
    code=curl_easy_perform(c);if(code==CURLE_OK)code=curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,status);
#undef SET
done:
    if(c)curl_easy_cleanup(c);clear_headers(h);if(url){vr_crypto_clear(url,strlen(url));free(url);}return code;
}
static CURLcode wire(const char *method,const char *base,const pair *pairs,size_t n,const secrets *s,
    const char *auth,const void *body,size_t length,bool octets,const atomic_bool *cancel,response *r,long *status,vr_error *e){
    return wire_content(method,base,pairs,n,s,auth,body,length,octets?"Content-Type: application/octet-stream":"Content-Type: application/json",cancel,r,status,e);
}
static const char *str(yyjson_val *v){const char *s=yyjson_is_str(v)?yyjson_get_str(v):NULL;return s&&strlen(s)==yyjson_get_len(v)?s:NULL;}
static bool bounded_copy(char *out,size_t cap,const char *s){if(!visible(s,cap))return false;memcpy(out,s,strlen(s)+1U);return true;}
static bool unique_value(yyjson_val *v,unsigned depth){
    if(depth>=127U)return false;
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>128U)return false;
        yyjson_val *k,*x;size_t i,n;yyjson_obj_foreach(v,i,n,k,x){
            const char *key=str(k);if(!key)return false;
            yyjson_val *other,*ignored;size_t j,m;yyjson_obj_foreach(v,j,m,other,ignored){
                (void)ignored;if(j>=i)break;const char *prior=str(other);if(!prior||!strcmp(prior,key))return false;
            }
            if(!unique_value(x,depth+1U))return false;
        }
    }else if(yyjson_is_arr(v)){
        yyjson_val *x;size_t i,n;yyjson_arr_foreach(v,i,n,x)if(!unique_value(x,depth+1U))return false;
    }else if(yyjson_is_str(v)&&!str(v))return false;
    return true;
}
static bool number(yyjson_val *v,int64_t *o){
    if(yyjson_is_sint(v)){*o=yyjson_get_sint(v);return true;}
    if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=(uint64_t)INT64_MAX){*o=(int64_t)yyjson_get_uint(v);return true;}
    return false;
}
static bool rate(yyjson_val *v){
    int64_t code;yyjson_val *x=yyjson_obj_get(v,"code");
    if(number(x,&code)&&(code==601||code==406||code==-702))return true;
    const char *s=str(x);if(s&&*s){
        const char *p=s;if(*p=='+'||*p=='-')p++;
        const char *start=p;while(*p>='0'&&*p<='9')p++;
        if(p>start&&!*p){errno=0;long long parsed=strtoll(s,NULL,10);
            if(!errno&&(parsed==601||parsed==406||parsed==-702))return true;}
    }
    static const char *keys[]={"message","msg"},*terms[]={"请求频率过高","投稿过于频繁","上传过快","上传视频过快"};
    for(size_t i=0;i<2;i++){s=str(yyjson_obj_get(v,keys[i]));if(s)for(size_t j=0;j<4;j++)if(strstr(s,terms[j]))return true;}
    return false;
}
static vr_bili_wire_outcome decode(CURLcode c,long status,response *r,bool upload,yyjson_doc **doc){
    *doc=NULL;if(c!=CURLE_OK)return VR_BILI_WIRE_UNCERTAIN;
    if(status==429)return VR_BILI_WIRE_RATE_LIMITED;
    if((status<200||status>=300)&&status!=406)return VR_BILI_WIRE_UNCERTAIN;
    *doc=yyjson_read(r->text,r->size,0);if(!*doc)return VR_BILI_WIRE_UNCERTAIN;
    yyjson_val *v=yyjson_doc_get_root(*doc);if(!yyjson_is_obj(v)||!unique_value(v,0))return VR_BILI_WIRE_UNCERTAIN;
    if(rate(v))return VR_BILI_WIRE_RATE_LIMITED;
    if(status<200||status>=300)return VR_BILI_WIRE_UNCERTAIN;
    int64_t n;if(!number(yyjson_obj_get(v,upload?"OK":"code"),&n))return VR_BILI_WIRE_UNCERTAIN;
    return n==(upload?1:0)?VR_BILI_WIRE_OK:VR_BILI_WIRE_REJECTED;
}
static bool same_file(int fd,const struct stat *s){
    struct stat a;return s&&fstat(fd,&a)==0&&S_ISREG(a.st_mode)&&S_ISREG(s->st_mode)&&a.st_dev==s->st_dev&&
        a.st_ino==s->st_ino&&a.st_size==s->st_size&&a.st_mtim.tv_sec==s->st_mtim.tv_sec&&a.st_mtim.tv_nsec==s->st_mtim.tv_nsec&&
        a.st_ctim.tv_sec==s->st_ctim.tv_sec&&a.st_ctim.tv_nsec==s->st_ctim.tv_nsec;
}
static bool official(const char *host){
    static const char *suffix[]={"bilivideo.com","bilivideo.cn","bilibili.com","biliimg.com"};
    size_t n=strlen(host);
    for(size_t i=0;i<4;i++){size_t m=strlen(suffix[i]);if(n>=m&&!strcasecmp(host+n-m,suffix[i])&&(n==m||host[n-m-1]=='.'))return true;}
    return false;
}
static bool parse_target(yyjson_val *v,target *t){
    const char *endpoint=str(yyjson_obj_get(v,"endpoint")),*uri=str(yyjson_obj_get(v,"upos_uri"));int64_t chunk;
    if(!endpoint||strncmp(endpoint,"//",2)||!uri||strncmp(uri,"upos://",7)||!bounded_copy(t->auth,sizeof(t->auth),str(yyjson_obj_get(v,"auth")))||
       !number(yyjson_obj_get(v,"biz_id"),&t->cid)||t->cid<=0||!number(yyjson_obj_get(v,"chunk_size"),&chunk)||chunk<=0||chunk>CHUNK_MAX)return false;
    if(!visible(endpoint,2048U)||!visible(uri,2048U)||strpbrk(endpoint+2,"/?#@\\")||strpbrk(uri+7,"?#@\\%")||strstr(uri,".."))return false;
    int n=snprintf(t->url,sizeof(t->url),"https:%s%s",endpoint,uri+6);if(n<=0||(size_t)n>=sizeof(t->url))return false;
    CURLU *u=curl_url();char *host=NULL,*port=NULL;bool ok=false;
    if(u&&curl_url_set(u,CURLUPART_URL,t->url,0)==CURLUE_OK&&curl_url_get(u,CURLUPART_HOST,&host,0)==CURLUE_OK&&
       curl_url_get(u,CURLUPART_PORT,&port,CURLU_DEFAULT_PORT)==CURLUE_OK&&official(host)&&!strcmp(port,"443")){
        const char *leaf=strrchr(uri,'/'),*dot=leaf?strrchr(leaf,'.'):NULL;
        if(leaf&&dot&&dot>leaf+1&&(size_t)(dot-leaf-1)<sizeof(t->name)){
            memcpy(t->name,leaf+1,(size_t)(dot-leaf-1));t->name[dot-leaf-1]=0;t->chunk=(uint64_t)chunk;ok=true;
        }
    }
    curl_free(host);curl_free(port);curl_url_cleanup(u);return ok;
}
static void decimal(char s[32],uint64_t v){(void)snprintf(s,32,"%" PRIu64,v);}
static bool md5(const void *bytes,size_t n,char out[1025]){
    unsigned char d[EVP_MAX_MD_SIZE];unsigned len=0;if(!EVP_Digest(bytes,n,d,&len,EVP_md5(),NULL)||len!=16)return false;
    for(unsigned i=0;i<len;i++)(void)snprintf(out+i*2U,3,"%02x",d[i]);vr_crypto_clear(d,sizeof(d));return true;
}
static bool delay(unsigned attempt,const atomic_bool *c){
    unsigned ticks=5U*(1U<<attempt);for(unsigned i=0;i<ticks;i++){if(!active(c))return false;struct timespec t={0,50000000L};if(nanosleep(&t,NULL)&&errno!=EINTR)return false;}return active(c);
}

static bool pread_exact(int fd,unsigned char *buffer,size_t n,uint64_t off,const struct stat *st,const atomic_bool *cancel){
    if(!same_file(fd,st)||off>(uint64_t)INT64_MAX)return false;
    size_t got=0;while(got<n&&active(cancel)){
        ssize_t k=pread(fd,buffer+got,n-got,(off_t)(off+got));
        if(k<0&&errno==EINTR)continue;if(k<=0)return false;got+=(size_t)k;
    }return got==n&&active(cancel)&&same_file(fd,st);
}
static bool retryable(CURLcode c,long status){
    if(c==CURLE_OK)return status==408||status==500||status==502||status==503||status==504;
    return c==CURLE_OPERATION_TIMEDOUT||c==CURLE_COULDNT_CONNECT||c==CURLE_SEND_ERROR||c==CURLE_RECV_ERROR||c==CURLE_PARTIAL_FILE;
}
static vr_bili_wire_outcome upload_part(const vr_bili_wire_operator *op,int fd,const struct stat *st,target *t,
    uint64_t size,uint64_t chunks,uint64_t idx,unsigned char *data,const atomic_bool *cancel,char etag[1025],vr_error *e){
    uint64_t off=idx*t->chunk,len=size-off<t->chunk?size-off:t->chunk;
    char a[32],b[32],c[32],d[32],f[32],g[32],h[32];decimal(a,idx+1U);decimal(b,idx);decimal(c,chunks);
    decimal(d,len);decimal(f,off);decimal(g,off+len);decimal(h,size);
    const pair pairs[]={{"partNumber",a},{"uploadId",t->id},{"chunk",b},{"chunks",c},{"size",d},{"start",f},{"end",g},{"total",h}};
    if(!authorize(op,VR_BILI_WIRE_PART,st,a,strlen(a),cancel,e)||!pread_exact(fd,data,(size_t)len,off,st,cancel))return VR_BILI_WIRE_HELD;
    vr_bili_wire_outcome outcome=VR_BILI_WIRE_UNCERTAIN;
    for(unsigned attempt=0;attempt<4;attempt++){
        if(!authorize(op,VR_BILI_WIRE_PART,st,a,strlen(a),cancel,e)||!same_file(fd,st))return VR_BILI_WIRE_HELD;
        response r={0};long status;CURLcode code=wire("PUT",t->url,pairs,8,NULL,t->auth,data,(size_t)len,true,cancel,&r,&status,e);
        if(code==CURLE_OK&&status==429){reset(&r);return VR_BILI_WIRE_RATE_LIMITED;}
        if(code==CURLE_OK&&status==200&&!r.bad_etag){
            bool ok=*r.etag?bounded_copy(etag,1025,r.etag):md5(data,(size_t)len,etag);
            reset(&r);return ok?VR_BILI_WIRE_OK:VR_BILI_WIRE_UNCERTAIN;
        }
        bool retry=retryable(code,status);reset(&r);
        if(!retry||attempt==3||!delay(attempt,cancel))break;
    }return outcome;
}
vr_bili_wire_outcome vr_bili_wire_upload_draft(const vr_bili_wire_operator *op,int fd,const struct stat *expected,
    const char *basename,unsigned requested,const atomic_bool *cancel,vr_bili_wire_upload *out,vr_error *e){
    if(out)memset(out,0,sizeof(*out));
    if(!out||!enabled()||!expected||!visible(basename,1025)||strchr(basename,'/')||
       !authorize(op,VR_BILI_WIRE_PREUPLOAD,expected,basename,strlen(basename),cancel,e)||
       !same_file(fd,expected)||expected->st_size<=0||(uint64_t)expected->st_size>FILE_MAX)return held(e);
    uint64_t size=(uint64_t)expected->st_size;
    secrets *s=calloc(1,sizeof(*s));target t={0};response r={0};yyjson_doc *doc=NULL;yyjson_mut_doc *parts_doc=NULL;
    unsigned char *data=NULL;char *complete=NULL;bool init_attempted=false;vr_bili_wire_outcome o=VR_BILI_WIRE_HELD;
    if(!s||!credentials(op,s,cancel,e)||!op->progress||!op->progress(op->context,0,true,cancel,e)||
       !authorize(op,VR_BILI_WIRE_PREUPLOAD,expected,basename,strlen(basename),cancel,e)||!same_file(fd,expected))goto done;
    char size_s[32],chunk_s[32],cid_s[32];decimal(size_s,size);
    const pair pre[]={{"name",basename},{"r","upos"},{"profile","ugcupos/bup"},{"ssl","0"},{"version","2.14.0"},{"build","2140000"},{"size",size_s}};
    long status;CURLcode code=wire("GET",MEMBER "/preupload",pre,7,s,NULL,NULL,0,false,cancel,&r,&status,e);
    o=decode(code,status,&r,true,&doc);
    if(o!=VR_BILI_WIRE_OK||!parse_target(yyjson_doc_get_root(doc),&t)){if(o==VR_BILI_WIRE_OK)o=VR_BILI_WIRE_UNCERTAIN;goto done;}
    uint64_t chunks=(size+t.chunk-1U)/t.chunk;
    uint64_t workers=requested<1U?1U:requested>8U?8U:requested;
    uint64_t budget=UINT64_C(128)*1024U*1024U/(2U*t.chunk);
    if(chunks<4U)workers=1U;else{if(workers>chunks)workers=chunks;if(workers>budget)workers=budget;}
    /* Original parallel modes held until bounded multi-handle qualification;
     * no silent reduced concurrency. Fail before multipart initialization. */
    if(!chunks||chunks>PART_MAX||workers!=1U){o=VR_BILI_WIRE_HELD;goto done;}
    yyjson_doc_free(doc);doc=NULL;reset(&r);
    vr_crypto_clear(s,sizeof(*s));free(s);s=NULL;
    decimal(chunk_s,t.chunk);decimal(cid_s,(uint64_t)t.cid);
    const pair init[]={{"uploads",""},{"output","json"},{"profile","ugcupos/bup"},{"filesize",size_s},{"partsize",chunk_s},{"biz_id",cid_s}};
    if(!authorize(op,VR_BILI_WIRE_INIT,expected,t.name,strlen(t.name),cancel,e)||!same_file(fd,expected)){o=VR_BILI_WIRE_HELD;goto done;}
    init_attempted=true;
    code=wire("POST",t.url,init,6,NULL,t.auth,NULL,0,false,cancel,&r,&status,e);o=decode(code,status,&r,true,&doc);
    if(o!=VR_BILI_WIRE_OK||!bounded_copy(t.id,sizeof(t.id),str(yyjson_obj_get(yyjson_doc_get_root(doc),"upload_id")))){if(o==VR_BILI_WIRE_OK)o=VR_BILI_WIRE_UNCERTAIN;goto done;}
    yyjson_doc_free(doc);doc=NULL;reset(&r);
    data=malloc((size_t)t.chunk);parts_doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=parts_doc?yyjson_mut_obj(parts_doc):NULL,*parts=parts_doc?yyjson_mut_arr(parts_doc):NULL;
    if(!data||!root||!parts||!yyjson_mut_obj_add_val(parts_doc,root,"parts",parts)){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
    yyjson_mut_doc_set_root(parts_doc,root);uint64_t completed=0;
    struct timespec last={0};if(clock_gettime(CLOCK_MONOTONIC,&last)!=0){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
    last.tv_sec-=2;
    for(uint64_t i=0;i<chunks;i++){
        char etag[1025]={0};
        o=upload_part(op,fd,expected,&t,size,chunks,i,data,cancel,etag,e);if(o!=VR_BILI_WIRE_OK)goto done;
        yyjson_mut_val *part=yyjson_mut_obj(parts_doc);
        if(!part||!yyjson_mut_obj_add_uint(parts_doc,part,"partNumber",i+1U)||
           !yyjson_mut_obj_add_strcpy(parts_doc,part,"eTag",etag)||!yyjson_mut_arr_append(parts,part)){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
        vr_crypto_clear(etag,sizeof(etag));
        completed+=size-completed<t.chunk?size-completed:t.chunk;
        struct timespec now;if(clock_gettime(CLOCK_MONOTONIC,&now)!=0){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
        if(completed==size||now.tv_sec-last.tv_sec>2||(now.tv_sec-last.tv_sec==2&&now.tv_nsec>=last.tv_nsec)){
            if(!op->progress(op->context,completed,true,cancel,e)){o=VR_BILI_WIRE_HELD;goto done;}last=now;
        }
    }
    size_t length=0;complete=yyjson_mut_write(parts_doc,0,&length);
    if(completed!=size||yyjson_mut_arr_size(parts)!=chunks||!complete||length>BODY_MAX||
       !authorize(op,VR_BILI_WIRE_COMPLETE,expected,complete,length,cancel,e)||!same_file(fd,expected)){o=VR_BILI_WIRE_HELD;goto done;}
    const pair final[]={{"output","json"},{"name",basename},{"profile","ugcupos/bup"},{"uploadId",t.id},{"biz_id",cid_s}};
    code=wire("POST",t.url,final,5,NULL,t.auth,complete,length,false,cancel,&r,&status,e);o=decode(code,status,&r,true,&doc);
    if(o==VR_BILI_WIRE_OK&&same_file(fd,expected)){memcpy(out->filename,t.name,sizeof(out->filename));out->cid=t.cid;}
    else if(o==VR_BILI_WIRE_OK)o=VR_BILI_WIRE_UNCERTAIN;
done:
    if(s){vr_crypto_clear(s,sizeof(*s));free(s);}if(data){vr_crypto_clear(data,(size_t)t.chunk);free(data);}
    if(complete){vr_crypto_clear(complete,strlen(complete));free(complete);}
    yyjson_doc_free(doc);yyjson_mut_doc_free(parts_doc);reset(&r);vr_crypto_clear(&t,sizeof(t));
    /* Once initialization may have reached UPOS, never present an
     * ordinary pre-admission hold or retryable rejection. Hold the
     * original upload intent for explicit reconciliation. */
    if(init_attempted&&o!=VR_BILI_WIRE_OK)o=VR_BILI_WIRE_UNCERTAIN;
    return o==VR_BILI_WIRE_HELD?held(e):result(o,e);
}
static bool credential_free(yyjson_val *v,unsigned depth){
    if(depth>=127U)return false;
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>128U)return false;
        yyjson_val *k,*x;size_t i,n;yyjson_obj_foreach(v,i,n,k,x){
            const char *name=str(k);if(!name)return false;
            static const char *blocked[]={"csrf","cookie","cookie_enc","sessdata","bili_jct","authorization","token","api_key","password","auth"};
            for(size_t j=0;j<sizeof(blocked)/sizeof(*blocked);j++)if(!strcasecmp(name,blocked[j]))return false;
            if(!credential_free(x,depth+1U))return false;
        }
    }else if(yyjson_is_arr(v)){yyjson_val *x;size_t i,n;yyjson_arr_foreach(v,i,n,x)if(!credential_free(x,depth+1U))return false;}
    else if(yyjson_is_str(v)&&!str(v))return false;
    return true;
}
static bool milliseconds(char text[32]){
    struct timespec t;if(clock_gettime(CLOCK_REALTIME,&t)||t.tv_sec<0||(uint64_t)t.tv_sec>UINT64_MAX/1000U-1U)return false;
    decimal(text,(uint64_t)t.tv_sec*1000U+(uint64_t)t.tv_nsec/1000000U);return true;
}
static bool bv_valid(const char *s){if(!s||strncmp(s,"BV",2)||strlen(s)>32U||strlen(s)<3U)return false;
    for(size_t i=2;s[i];i++){unsigned char c=(unsigned char)s[i];if(!((c>='0'&&c<='9')||(c>='a'&&c<='z')||(c>='A'&&c<='Z')))return false;}return true;}
static vr_bili_wire_outcome submit(const vr_bili_wire_operator *op,bool edit,int64_t aid,const char *document,size_t length,
    const atomic_bool *cancel,char **receipt,vr_error *e){
    if(receipt)*receipt=NULL;
    if(!enabled()||!document||!length||length>BODY_MAX||(!edit&&!receipt)||(edit&&aid<=0))return held(e);
    yyjson_doc *input=yyjson_read(document,length,0),*doc=NULL;yyjson_mut_doc *res=NULL;
    secrets *s=NULL;char *body=NULL;response r={0};bool post_attempted=false;vr_bili_wire_outcome o=VR_BILI_WIRE_HELD;
    if(!input)goto done;
    yyjson_val *v=yyjson_doc_get_root(input),*videos=yyjson_obj_get(v,"videos");int64_t value;
    if(!yyjson_is_obj(v)||!unique_value(v,0)||!credential_free(v,0)||!yyjson_is_arr(videos)||!yyjson_arr_size(videos)||
       (edit&&(!number(yyjson_obj_get(v,"aid"),&value)||value!=aid))||
       (edit?yyjson_arr_size(videos)!=2U:yyjson_arr_size(videos)>2U))goto done;
    int64_t previous=0;yyjson_val *part;size_t index,count;
    yyjson_arr_foreach(videos,index,count,part){
        int64_t cid;const char *filename=str(yyjson_obj_get(part,"filename")),*title=str(yyjson_obj_get(part,"title"));
        if(!yyjson_is_obj(part)||!number(yyjson_obj_get(part,"cid"),&cid)||cid<=0||cid==previous||
           !visible(filename,257U)||!visible(title,1025U))goto done;previous=cid;
    }
    if(!authorize(op,edit?VR_BILI_WIRE_EDIT:VR_BILI_WIRE_CREATE,NULL,document,length,cancel,e))goto done;
    s=calloc(1,sizeof(*s));if(!s||!credentials(op,s,cancel,e))goto done;
    /* Canonical parsed object plus qualified 32-lowercase-hex CSRF.
     * Keep secret in the explicitly wiped request body, not JSON arena. */
    size_t plain_n=0;char *plain=yyjson_write(input,0,&plain_n);char time[32];
    if(!plain||plain_n<2U||plain_n>BODY_MAX-48U||plain[plain_n-1U]!='}'||!milliseconds(time)){free(plain);goto done;}
    body=malloc(plain_n+48U);if(!body){free(plain);goto done;}
    memcpy(body,plain,plain_n-1U);
    int added=snprintf(body+plain_n-1U,49U,"%s\"csrf\":\"%s\"}",yyjson_obj_size(v)?",":"",s->csrf);
    free(plain);
    if(added<0||added>=49){vr_crypto_clear(body,plain_n+48U);free(body);body=NULL;goto done;}
    size_t n=plain_n-1U+(size_t)added;
    if(!authorize(op,edit?VR_BILI_WIRE_EDIT:VR_BILI_WIRE_CREATE,NULL,document,length,cancel,e))goto done;
    const pair q[]={{"csrf",s->csrf},{edit?"t":"ts",time}};long status;
    post_attempted=true;
    CURLcode code=wire("POST",edit?MEMBER "/x/vu/web/edit":MEMBER "/x/vu/web/add/v3",q,2,s,NULL,body,n,false,cancel,&r,&status,e);
    o=decode(code,status,&r,false,&doc);
    if(o==VR_BILI_WIRE_OK&&!edit){
        yyjson_val *data=yyjson_obj_get(yyjson_doc_get_root(doc),"data"),*actual_aid=yyjson_obj_get(data,"aid");
        const char *bv=str(yyjson_obj_get(data,"bvid"));res=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=res?yyjson_mut_obj(res):NULL;
        if(!bv_valid(bv)||!root||!yyjson_mut_obj_add_bool(res,root,"confirmed",true)||!yyjson_mut_obj_add_bool(res,root,"native_bilibili",true)||
           !yyjson_mut_obj_add_strcpy(res,root,"bvid",bv)||!yyjson_mut_obj_add_strcpy(res,root,"external_id",bv)||
           !yyjson_mut_obj_add_uint(res,root,"parts",yyjson_arr_size(videos))||
           !(actual_aid&&number(actual_aid,&value)&&value>0?yyjson_mut_obj_add_sint(res,root,"aid",value):
             (!actual_aid||yyjson_is_null(actual_aid))&&yyjson_mut_obj_add_null(res,root,"aid"))){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
        yyjson_mut_doc_set_root(res,root);*receipt=yyjson_mut_write(res,0,NULL);if(!*receipt)o=VR_BILI_WIRE_UNCERTAIN;
    }
done:
    if(s){vr_crypto_clear(s,sizeof(*s));free(s);}if(body){vr_crypto_clear(body,strlen(body));free(body);}
    /* yyjson owns copies; raw upstream buffer and explicit credentials
     * wiped above. Private allocator/wiping qualification still held. */
    yyjson_doc_free(input);yyjson_doc_free(doc);yyjson_mut_doc_free(res);reset(&r);
    if(post_attempted&&o!=VR_BILI_WIRE_OK)o=VR_BILI_WIRE_UNCERTAIN;
    return o==VR_BILI_WIRE_HELD?held(e):result(o,e);
}
vr_bili_wire_outcome vr_bili_wire_create_draft(const vr_bili_wire_operator *op,const char *document,size_t n,
    const atomic_bool *cancel,char **receipt,vr_error *e){return submit(op,false,0,document,n,cancel,receipt,e);}
vr_bili_wire_outcome vr_bili_wire_edit_draft(const vr_bili_wire_operator *op,int64_t aid,const char *document,size_t n,
    const atomic_bool *cancel,vr_error *e){return submit(op,true,aid,document,n,cancel,NULL,e);}
vr_bili_wire_outcome vr_bili_wire_owner_draft(const vr_bili_wire_operator *op,int64_t aid,const atomic_bool *cancel,char **owner,vr_error *e){
    if(owner)*owner=NULL;if(!owner||!enabled()||aid<=0)return held(e);
    char value[32];decimal(value,(uint64_t)aid);response r={0};yyjson_doc *doc=NULL;yyjson_mut_doc *out=NULL;secrets *s=NULL;
    vr_bili_wire_outcome o=VR_BILI_WIRE_HELD;
    if(!authorize(op,VR_BILI_WIRE_OWNER,NULL,value,strlen(value),cancel,e))goto done;
    s=calloc(1,sizeof(*s));if(!s||!credentials(op,s,cancel,e))goto done;
    if(!authorize(op,VR_BILI_WIRE_OWNER,NULL,value,strlen(value),cancel,e))goto done;
    const pair q[]={{"aid",value}};long status;
    CURLcode code=wire("GET",MEMBER "/x/vupre/web/archive/view",q,1,s,NULL,NULL,0,false,cancel,&r,&status,e);o=decode(code,status,&r,false,&doc);
    if(o!=VR_BILI_WIRE_OK)goto done;
    yyjson_val *data=yyjson_obj_get(yyjson_doc_get_root(doc),"data"),*a=yyjson_obj_get(data,"archive"),*v=yyjson_obj_get(data,"videos");int64_t actual;
    if(!yyjson_is_obj(a)||!yyjson_is_arr(v)||!number(yyjson_obj_get(a,"aid"),&actual)||actual!=aid||
       !credential_free(a,0)||!credential_free(v,0)){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
    out=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=out?yyjson_mut_obj(out):NULL;
    if(!root){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
    /* Preserve only the original append payload's read fields, never
     * unrelated account/author/debug JSON. Complete typed owner proof and
     * fresh post-edit owner verification belong to the trusted caller. */
    static const char *archive_fields[]={"aid","title","cover","cover43","copyright","source","tid","tag","desc","desc_v2",
       "desc_format_id","dynamic","recreate","interactive","act_reserve_create","no_disturbance","no_reprint","subtitle",
       "dolby","lossless_music","up_selection_reply","up_close_reply","up_close_danmu","web_os","is_only_self","topic_id",
       "mission_id","is_360","neutral_mark","human_type2"};
    yyjson_mut_val *archive=yyjson_mut_obj(out),*videos=yyjson_mut_arr(out);
    if(!archive||!videos||!yyjson_mut_obj_add_val(out,root,"archive",archive)||!yyjson_mut_obj_add_val(out,root,"videos",videos)){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
    for(size_t i=0;i<sizeof(archive_fields)/sizeof(*archive_fields);i++){
        yyjson_val *x=yyjson_obj_get(a,archive_fields[i]);
        if(x&&(!credential_free(x,0)||!yyjson_mut_obj_add_val(out,archive,archive_fields[i],yyjson_val_mut_copy(out,x)))){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
    }
    yyjson_val *part;size_t index,count;yyjson_arr_foreach(v,index,count,part){
        if(!yyjson_is_obj(part)){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
        yyjson_mut_val *node=yyjson_mut_obj(out);if(!node||!yyjson_mut_arr_append(videos,node)){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
        static const char *keys[]={"cid","filename","title","desc"};
        for(size_t i=0;i<4;i++){yyjson_val *x=yyjson_obj_get(part,keys[i]);
            if(x&&(!credential_free(x,0)||!yyjson_mut_obj_add_val(out,node,keys[i],yyjson_val_mut_copy(out,x)))){o=VR_BILI_WIRE_UNCERTAIN;goto done;}}
    }
    static const char *fields[]={"subtitle","no_disturbance","act_reserve_create"};
    for(size_t i=0;i<3;i++){
        yyjson_val *x=yyjson_obj_get(data,fields[i]);
        if(x&&!credential_free(x,0)){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
        if(!(x?yyjson_mut_obj_add_val(out,root,fields[i],yyjson_val_mut_copy(out,x)):yyjson_mut_obj_add_null(out,root,fields[i]))){o=VR_BILI_WIRE_UNCERTAIN;goto done;}
    }
    yyjson_mut_doc_set_root(out,root);*owner=yyjson_mut_write(out,0,NULL);if(!*owner)o=VR_BILI_WIRE_UNCERTAIN;
done:
    if(s){vr_crypto_clear(s,sizeof(*s));free(s);}yyjson_doc_free(doc);yyjson_mut_doc_free(out);reset(&r);
    return o==VR_BILI_WIRE_HELD?held(e):result(o,e);
}

/* Original BilibiliClient::upload_cover, only under the independently
 * qualified existing fixed wire gate and exact owned cover operator. */
static const char *cover_mime(const unsigned char *b,size_t n){
    static const unsigned char jpg[]={0xff,0xd8,0xff},png[]={0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a};
    if(n>=sizeof(jpg)&&!memcmp(b,jpg,sizeof(jpg)))return "image/jpeg";
    if(n>=sizeof(png)&&!memcmp(b,png,sizeof(png)))return "image/png";
    if(n>=12U&&!memcmp(b,"RIFF",4)&&!memcmp(b+8,"WEBP",4))return "image/webp";
    return NULL;
}
static bool cover_host(const char *url){
    if(!url||strncmp(url,"https://",8)||!visible(url,2048U))return false;
    CURLU *u=curl_url();char *host=NULL,*port=NULL,*user=NULL,*password=NULL,*query=NULL,*fragment=NULL;
    bool ok=false;
    if(u&&curl_url_set(u,CURLUPART_URL,url,0)==CURLUE_OK&&curl_url_get(u,CURLUPART_HOST,&host,0)==CURLUE_OK&&
       curl_url_get(u,CURLUPART_PORT,&port,CURLU_DEFAULT_PORT)==CURLUE_OK&&!strcmp(port,"443")){
        const char *suffix="hdslb.com";size_t n=strlen(host),m=strlen(suffix);
        bool image=official(host)||(n>=m&&!strcasecmp(host+n-m,suffix)&&(n==m||host[n-m-1]=='.'));
        ok=image&&curl_url_get(u,CURLUPART_USER,&user,0)==CURLUE_NO_USER&&
           curl_url_get(u,CURLUPART_PASSWORD,&password,0)==CURLUE_NO_PASSWORD&&
           curl_url_get(u,CURLUPART_QUERY,&query,0)==CURLUE_NO_QUERY&&
           curl_url_get(u,CURLUPART_FRAGMENT,&fragment,0)==CURLUE_NO_FRAGMENT;
    }
    curl_free(host);curl_free(port);curl_free(user);curl_free(password);curl_free(query);curl_free(fragment);curl_url_cleanup(u);return ok;
}
/* Independent registry authority absent; enabling a test macro and
 * supplying callbacks must not grant actual cover side effects. */
static bool qualified_cover_registry_authority(void){return false;}
bool vr_bili_wire_cover_ready_draft(void){
#if defined(VR_ENABLE_QUALIFIED_BILI_COVER_WIRE) && VR_ENABLE_QUALIFIED_BILI_COVER_WIRE == 1
    return enabled()&&qualified_cover_registry_authority();
#else
    return false;
#endif
}
vr_bili_wire_outcome vr_bili_wire_cover_draft(const vr_bili_wire_operator *op,int fd,const struct stat *expected,
    const atomic_bool *cancel,char **cover_url,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_BILI_COVER_WIRE) || VR_ENABLE_QUALIFIED_BILI_COVER_WIRE != 1
    (void)op;(void)fd;(void)expected;(void)cancel;(void)cover_url;return held(e);
#endif
    if(!qualified_cover_registry_authority()||!enabled()||!cover_url||*cover_url||!expected||expected->st_size<=0||(uint64_t)expected->st_size>8U*1024U*1024U||
       !authorize(op,VR_BILI_WIRE_COVER,expected,NULL,0,cancel,e)||!same_file(fd,expected))return held(e);
    size_t n=(size_t)expected->st_size,base64_len=4U*((n+2U)/3U);
    unsigned char *data=malloc(n);char *encoded=NULL,*cover=NULL,*form=NULL,*escaped=NULL,*csrf=NULL;
    CURL *encoder=NULL;secrets *s=NULL;response r={0};yyjson_doc *doc=NULL;bool attempted=false;
    vr_bili_wire_outcome o=VR_BILI_WIRE_HELD;
    if(!data||!pread_exact(fd,data,n,0,expected,cancel))goto done;
    const char *mime=cover_mime(data,n);if(!mime)goto done;
    encoded=malloc(base64_len+1U);if(!encoded||EVP_EncodeBlock((unsigned char*)encoded,data,(int)n)!=(int)base64_len)goto done;
    size_t prefix=strlen(mime)+13U;cover=calloc(prefix+base64_len+1U,1U);if(!cover)goto done;
    int written=snprintf(cover,prefix+base64_len+1U,"data:%s;base64,%s",mime,encoded);
    if(written<0||(size_t)written!=prefix+base64_len)goto done;
    s=calloc(1,sizeof(*s));
    if(!s||!credentials(op,s,cancel,e)||!vr_curl_runtime_init(e)||(encoder=curl_easy_init())==NULL)goto done;
    escaped=curl_easy_escape(encoder,cover,0);csrf=curl_easy_escape(encoder,s->csrf,0);
    if(!escaped||!csrf||strlen(escaped)>36U*1024U*1024U)goto done;
    size_t bytes=strlen(escaped)+strlen(csrf)+13U;form=calloc(bytes+1U,1U);if(!form)goto done;
    written=snprintf(form,bytes+1U,"csrf=%s&cover=%s",csrf,escaped);
    if(written<0||(size_t)written>bytes)goto done;
    char time[32];if(!milliseconds(time)||!authorize(op,VR_BILI_WIRE_COVER,expected,NULL,0,cancel,e)||!same_file(fd,expected))goto done;
    const pair pairs[]={{"ts",time}};long status;attempted=true;
    CURLcode code=wire_content("POST",MEMBER "/x/vu/web/cover/up",pairs,1,s,NULL,form,(size_t)written,
        "Content-Type: application/x-www-form-urlencoded",cancel,&r,&status,e);
    o=decode(code,status,&r,false,&doc);
    if(o==VR_BILI_WIRE_OK){
        const char *url=str(yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(doc),"data"),"url"));
        if(!cover_host(url)||!same_file(fd,expected)||!(*cover_url=strdup(url)))o=VR_BILI_WIRE_UNCERTAIN;
    }
done:
    if(data){vr_crypto_clear(data,n);free(data);}if(encoded){vr_crypto_clear(encoded,base64_len+1U);free(encoded);}
    if(cover){vr_crypto_clear(cover,strlen(cover));free(cover);}if(form){vr_crypto_clear(form,strlen(form));free(form);}
    if(escaped){vr_crypto_clear(escaped,strlen(escaped));curl_free(escaped);}if(csrf){vr_crypto_clear(csrf,strlen(csrf));curl_free(csrf);}
    if(s){vr_crypto_clear(s,sizeof(*s));free(s);}if(encoder)curl_easy_cleanup(encoder);
    yyjson_doc_free(doc);reset(&r);
    if(attempted&&o!=VR_BILI_WIRE_OK)o=VR_BILI_WIRE_UNCERTAIN;
    return o==VR_BILI_WIRE_HELD?held(e):result(o,e);
}
