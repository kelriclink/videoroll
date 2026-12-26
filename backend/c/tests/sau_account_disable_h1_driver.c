/* Noninstalled synthetic fixture only. Guards inherited from typed account disable driver. */
#define _GNU_SOURCE
#include "videoroll/db.h"
#include "../src/services/sau_account_disable_h1.h"
#include <netinet/in.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <fcntl.h>
extern char **environ;
static bool hex32(const char *s){
    if(!s)return false;
    for(size_t i=0;i<32;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
static bool fixture_root(const char *root){
    static const char prefix[]="/tmp/vr-sau-intake-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U))return false;
    const char *p=root+sizeof(prefix)-1U;size_t n=strlen(p);
    if(n<8U||n>32U)return false;
    for(size_t i=0;i<n;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",p[i]))return false;
    return true;
}
static bool exact_fixture_url(const char *url,const char *root){
    static const char prefix[]="postgresql://postgres:",suffix[]="@localhost/postgres?host=";
    if(!url||strncmp(url,prefix,sizeof(prefix)-1U))return false;
    const char *p=url+sizeof(prefix)-1U;
    if(!hex32(p)||strncmp(p+32,suffix,sizeof(suffix)-1U))return false;
    p+=32+sizeof(suffix)-1U;
    char path[256];size_t n=0;
    for(size_t i=0;root[i];i++){
        if(root[i]=='/'){if(n+3U>=sizeof(path))return false;memcpy(path+n,"%2F",3);n+=3U;}
        else{if(n+1U>=sizeof(path))return false;path[n++]=root[i];}
    }
    if(n+6U>=sizeof(path))return false;
    memcpy(path+n,"%2Fpg",6U);return !strcmp(p,path);
}
/* libpq environment may alter an otherwise explicit URI (PGHOSTADDR,
 * PGPORT, service and related defaults). Reject all PG* before DB open. */
static bool clean_pg_env(void){
    for(char **e=environ;e&&*e;e++)if(!strncmp(*e,"PG",2))return false;
    return true;
}
static bool private_socket(const char *root){
    int fd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return false;
    int pg=openat(fd,"pg",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    struct stat st;bool ok=pg>=0&&!fstatat(pg,".s.PGSQL.5432",&st,AT_SYMLINK_NOFOLLOW)&&S_ISSOCK(st.st_mode);
    if(pg>=0)close(pg);
    close(fd);return ok;
}
static bool private_net(void){
    struct ifaddrs *head=NULL;if(getifaddrs(&head))return false;bool ok=head!=NULL;
    for(struct ifaddrs *i=head;i;i=i->ifa_next)if(!i->ifa_name||strcmp(i->ifa_name,"lo")){ok=false;break;}
    freeifaddrs(head);return ok;
}
int main(int argc,char **argv){
    (void)argv;
    const char *url=getenv("VR_SAU_INTAKE_FIXTURE_DATABASE_URL"),*root=getenv("VR_SAU_INTAKE_FIXTURE_ROOT"),*marker=getenv("VR_SAU_INTAKE_FIXTURE_MARKER");
    struct stat st;vr_db_pool *db=NULL;vr_db_result *r=NULL;vr_error err={0};
    if(argc!=1||!fixture_root(root)||lstat(root,&st)||!S_ISDIR(st.st_mode)||
       st.st_uid!=geteuid()||(st.st_mode&077U)||!marker||strlen(marker)!=32U||
       !hex32(marker)||!exact_fixture_url(url,root)||!clean_pg_env()||
       !private_net()||!private_socket(root)||!vr_db_pool_open(url,1U,3U,&db,&err))return 2;
    const char *p[]={marker};
    bool guard=vr_db_query_params(db,"SELECT 1 FROM sau_direct_intake_fixture_marker WHERE marker=$1",1,p,&r,&err)&&vr_db_result_rows(r)==1U;
    vr_db_result_free(r);vr_db_pool_close(db);
    if(!guard)return 2;
    int listener=socket(AF_INET,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,IPPROTO_TCP);
    struct sockaddr_in addr={.sin_family=AF_INET,.sin_addr={.s_addr=htonl(INADDR_LOOPBACK)},.sin_port=0};
    socklen_t len=sizeof(addr);
    if(listener<0||bind(listener,(struct sockaddr *)&addr,sizeof(addr))||listen(listener,4)||
       getsockname(listener,(struct sockaddr *)&addr,&len)||len!=sizeof(addr)){
        if(listener>=0)close(listener);
        return 2;
    }
    printf("%u\n",(unsigned)ntohs(addr.sin_port));fflush(stdout);
    atomic_bool stop=false;
    vr_config cfg={.database_url=url,.legacy_internal_secret="synthetic-sau-intake-fixture-hmac-only"};
    return vr_sau_account_disable_h1_run(listener,&cfg,&stop,&err)==0?0:3;
}
