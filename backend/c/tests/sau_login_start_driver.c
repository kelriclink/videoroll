/* Test-only guarded typed SAU login admission caller, no worker or request admission. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/db.h"
#include "videoroll/agent_verification.h"
#include "videoroll/sau_native_read.h"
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
    const char *url=getenv("VR_SAU_INTAKE_FIXTURE_DATABASE_URL"),*root=getenv("VR_SAU_INTAKE_FIXTURE_ROOT"),*marker=getenv("VR_SAU_INTAKE_FIXTURE_MARKER");
    struct stat st;vr_db_pool *db=NULL;vr_db_result *r=NULL;vr_error err;
    if(argc!=5||(strcmp(argv[1],"true")&&strcmp(argv[1],"false"))||!fixture_root(root)||
       lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&077U)||
       !marker||strlen(marker)!=32||!hex32(marker)||!exact_fixture_url(url,root)||!clean_pg_env()||!private_net()||!private_socket(root)||
       !vr_db_pool_open(url,2,3,&db,&err))return 2;
    const char *p[]={marker};
    bool guard=vr_db_query_params(db,"SELECT 1 FROM sau_direct_intake_fixture_marker WHERE marker=$1",1,p,&r,&err)&&vr_db_result_rows(r)==1;
    vr_db_result_free(r);
    if(!guard){vr_db_pool_close(db);return 2;}
    char *body=NULL;unsigned status=vr_sau_native_session_start(db,!strcmp(argv[1],"true"),argv[2],argv[3],!strcmp(argv[4],"-")?NULL:argv[4],NULL,&body);
    if(!body)body=strdup("{\"detail\":\"internal server error\"}");
    printf("{\"status\":%u,\"body\":%s}\n",status,body?body:"null");free(body);vr_db_pool_close(db);return 0;
}
