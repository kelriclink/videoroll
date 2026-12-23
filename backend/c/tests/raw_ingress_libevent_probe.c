#define _POSIX_C_SOURCE 200809L
/* Capability observation only. Compile in a disposable test directory
 * against installed libevent; never link into VideoRoll or run live. */
#include <event2/event.h>
#include <event2/http.h>
#include <event2/buffer.h>
#include <event2/keyvalq_struct.h>
#include <net/if.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
static bool private_net(const char *parent,const char *expected){
    char actual[128];ssize_t n=readlink("/proc/self/ns/net",actual,sizeof(actual)-1U);
    if(n<=0)return false;
    actual[n]=0;if(!strcmp(actual,parent)||strcmp(actual,expected))return false;
    struct if_nameindex *list=if_nameindex();if(!list)return false;
    bool lo=false,other=false;
    for(struct if_nameindex *p=list;p->if_index;++p){if(!strcmp(p->if_name,"lo"))lo=true;else other=true;}
    if_freenameindex(list);return lo&&!other;
}
static bool append_hex(struct evbuffer *out,const unsigned char *p,size_t n){
    static const char hex[]="0123456789abcdef";char bytes[2];
    for(size_t i=0;i<n;++i){bytes[0]=hex[p[i]>>4U];bytes[1]=hex[p[i]&15U];if(evbuffer_add(out,bytes,2U))return false;}
    return true;
}
static void observe(struct evhttp_request *req,void *unused){
    (void)unused;const char *uri=evhttp_request_get_uri(req);
    struct evbuffer *input=evhttp_request_get_input_buffer(req);
    size_t n=evbuffer_get_length(input);unsigned char *body=evbuffer_pullup(input,-1);
    unsigned auth=0,cl=0,te=0;size_t first_len=0;bool sentinel=false;
    struct evkeyvalq *headers=evhttp_request_get_input_headers(req);
    for(struct evkeyval *h=headers?headers->tqh_first:NULL;h;h=h->next.tqe_next){
        if(!strcasecmp(h->key,"x-videoroll-internal-token")){
            if(!auth){first_len=strlen(h->value);sentinel=!strcmp(h->value,"synthetic-marker");}
            ++auth;
        }else if(!strcasecmp(h->key,"content-length"))++cl;
        else if(!strcasecmp(h->key,"transfer-encoding"))++te;
    }
    struct evbuffer *out=evbuffer_new();if(!out){evhttp_send_error(req,500,NULL);return;}
    bool ok=uri&&(!n||body)&&evbuffer_add_printf(out,"{\"raw_hex\":\"")>=0&&
        append_hex(out,(const unsigned char*)uri,strlen(uri))&&
        evbuffer_add_printf(out,"\",\"body_hex\":\"")>=0&&append_hex(out,body,n)&&
        evbuffer_add_printf(out,"\",\"body_bytes\":%zu,\"auth_count\":%u,\"first_auth_len\":%zu,\"first_marker\":%s,\"cl_count\":%u,\"te_count\":%u}",
            n,auth,first_len,sentinel?"true":"false",cl,te)>=0;
    if(ok){
        struct evkeyvalq *output=evhttp_request_get_output_headers(req);
        evhttp_add_header(output,"Content-Type","application/json");
        evhttp_add_header(output,"Connection","close");
        /* This is a diagnostic marker, not authentication. The whole
         * point is to observe when the generic callback becomes visible. */
        evhttp_send_reply(req,auth?200:401,NULL,out);
    }else evhttp_send_error(req,500,NULL);
    evbuffer_free(out);
}
static void stop_probe(evutil_socket_t sig,short what,void *arg){(void)sig;(void)what;event_base_loopbreak(arg);}
int main(int argc,char **argv){
    if(argc!=4||strcmp(argv[1],"--fixture-only")||!private_net(argv[2],argv[3]))return 2;
    struct event_base *base=event_base_new();if(!base)return 2;
    struct evhttp *http=evhttp_new(base);struct event *signal=evsignal_new(base,SIGTERM,stop_probe,base);
    int rc=2;
    if(http&&signal&&event_add(signal,NULL)==0){
        evhttp_set_max_headers_size(http,8192);
        evhttp_set_max_body_size(http,32768);
        evhttp_set_timeout(http,3);
        evhttp_set_allowed_methods(http,EVHTTP_REQ_GET|EVHTTP_REQ_POST|EVHTTP_REQ_HEAD);
        evhttp_set_gencb(http,observe,NULL);
        if(evhttp_bind_socket(http,"127.0.0.1",18200)==0)rc=event_base_dispatch(base)<0?2:0;
    }
    if(signal)event_free(signal);
    if(http)evhttp_free(http);
    event_base_free(base);return rc;
}
