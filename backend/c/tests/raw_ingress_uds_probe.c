#define _POSIX_C_SOURCE 200809L
/* Installed LWS filesystem Unix socket capability probe only.
 * No TCP bind, raw admission/HTTP parser, production paths or services. */
#include <libwebsockets.h>
#include <net/if.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static volatile sig_atomic_t stopping;
static void stop_signal(int n){(void)n;stopping=1;}
static bool private_net(const char *parent,const char *expected){
    char actual[128];ssize_t n=readlink("/proc/self/ns/net",actual,sizeof(actual)-1U);
    if(n<=0)return false;
    actual[n]=0;if(!strcmp(actual,parent)||strcmp(actual,expected))return false;
    struct if_nameindex *ifs=if_nameindex();if(!ifs)return false;
    bool lo=false,other=false;
    for(struct if_nameindex *i=ifs;i->if_index;++i){if(!strcmp(i->if_name,"lo"))lo=true;else other=true;}
    if_freenameindex(ifs);return lo&&!other;
}
static int callback(struct lws *wsi,enum lws_callback_reasons reason,void *user,void *in,size_t len){
    (void)user;
    if(reason==LWS_CALLBACK_HTTP){
        static const unsigned char body[]="{\"status\":\"synthetic-only\"}";
        unsigned char h[LWS_PRE+512U],*p=h+LWS_PRE,*end=h+sizeof(h);
        bool valid=in&&len==7U&&!memcmp(in,"/health",7U);
        if(!valid)return -1;
        if(lws_add_http_header_status(wsi,200U,&p,end)||
           lws_add_http_header_content_length(wsi,(lws_filepos_t)(sizeof(body)-1U),&p,end)||
           lws_add_http_header_by_token(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,(const unsigned char*)"application/json",16,&p,end)||
           lws_add_http_header_by_name(wsi,(const unsigned char*)"connection:",(const unsigned char*)"close",5,&p,end)||
           lws_finalize_write_http_header(wsi,h+LWS_PRE,&p,end))return -1;
        return lws_callback_on_writable(wsi)<0?-1:0;
    }
    if(reason==LWS_CALLBACK_HTTP_WRITEABLE){
        static const unsigned char body[]="{\"status\":\"synthetic-only\"}";
        unsigned char bytes[LWS_PRE+sizeof(body)-1U];memcpy(bytes+LWS_PRE,body,sizeof(body)-1U);
        int n=lws_write(wsi,bytes+LWS_PRE,sizeof(body)-1U,LWS_WRITE_HTTP_FINAL);
        if(n!=(int)sizeof(body)-1)return -1;
        return -1;
    }
    return lws_callback_http_dummy(wsi,reason,user,in,len);
}
int main(int argc,char **argv){
    static const char prefix[]="/tmp/vr-uds-boundary-";
    if(argc!=5||strcmp(argv[1],"--fixture-only")||!private_net(argv[2],argv[3]))return 2;
    const char *root=argv[4];
    if(strncmp(root,prefix,sizeof(prefix)-1U)||strchr(root+sizeof(prefix)-1U,'/'))return 2;
    struct stat st;
    if(lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid())return 2;
    char path[100];int n=snprintf(path,sizeof(path),"%s/listener.sock",root);
    if(n<=0||(size_t)n>=sizeof(path)||lstat(path,&st)==0)return 2;
    static const struct lws_protocols protocols[]={{"http",callback,0,0,0,NULL,0},{NULL,NULL,0,0,0,NULL,0}};
    struct lws_context_creation_info info={0};
    info.options=LWS_SERVER_OPTION_UNIX_SOCK;info.iface=path;info.port=0;
    info.unix_socket_perms="daemon:nogroup"; /* fixture-only expected installed POSIX identities */
    info.protocols=protocols;info.uid=(uid_t)-1;info.gid=(gid_t)-1;
    struct sigaction sa={0};sa.sa_handler=stop_signal;sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM,&sa,NULL);sigaction(SIGINT,&sa,NULL);
    lws_set_log_level(LLL_ERR|LLL_WARN,NULL);
    struct lws_context *ctx=lws_create_context(&info);if(!ctx)return 2;
    int rc=0;
    while(!stopping){if(lws_service(ctx,50)<0){rc=2;break;}}
    lws_context_destroy(ctx);return rc;
}
