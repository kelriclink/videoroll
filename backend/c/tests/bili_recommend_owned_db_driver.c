/* Synthetic fixture only: exact private Unix PG + namespace/marker guard. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/db.h"
#include "videoroll/db_recommend_read.h"
#include "videoroll/bilibili_auth.h"
#include "videoroll/secret_compat.h"
#include <time.h>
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
    static const char prefix[]="/tmp/vr-bili-recommend-";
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
static int64_t deadline(void){
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC,&now)||now.tv_sec<0||now.tv_sec>INT64_MAX/1000-16)return -1;
    return (int64_t)now.tv_sec*1000+now.tv_nsec/1000000+15000;
}
static bool equal(vr_db_result *r,size_t col,const char *value){
    size_t n=0;const char *s=vr_db_result_value(r,0U,col,&n);
    return s&&n==strlen(value)&&!memcmp(s,value,n);
}
static bool contains(vr_db_result *r,size_t col,const char *needle){
    const char *s=vr_db_result_value(r,0U,col,NULL);
    return s&&strstr(s,needle)!=NULL;
}
int main(int argc,char **argv){
    (void)argv;
    const char *url=getenv("VR_BILI_RECOMMEND_FIXTURE_DATABASE_URL"),
        *root=getenv("VR_BILI_RECOMMEND_FIXTURE_ROOT"),*marker=getenv("VR_BILI_RECOMMEND_FIXTURE_MARKER");
    struct stat st;vr_db_pool *db=NULL;vr_db_result *r=NULL;vr_error e={0};vr_db_recommend_read *owned=NULL;
    int status=2;atomic_bool cancel=false,stop=false;
    char *header=NULL;size_t header_n=0;
    if(argc!=1||!fixture_root(root)||lstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&077U)||
       !marker||strlen(marker)!=32U||!hex32(marker)||!exact_fixture_url(url,root)||!clean_pg_env()||!private_net()||
       !private_socket(root)||!vr_db_pool_open(url,1U,1U,&db,&e))goto done;
    if(!vr_db_query_params(db,"SELECT 1 FROM bili_recommend_fixture_marker WHERE marker=$1",1,&marker,&r,&e)||
       vr_db_result_rows(r)!=1U)goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_recommend_read_begin(db,VR_DB_RECOMMEND_COOKIE,deadline(),&cancel,&stop,&owned,&e)||
       !vr_db_recommend_read_query(owned,VR_DB_RECOMMEND_READ_COOKIE,0,NULL,&r,&e))goto done;
    if(contains(r,0U,"MUST-NOT-PROJECT")||!contains(r,0U,"cookie_enc"))goto done;
    size_t value_n=0;const char *value=vr_db_result_value(r,0U,0U,&value_n);
    if(!vr_bilibili_cookie_decode_owned_projection(value,value_n,&header,&header_n,&e)||
       strcmp(header,"SESSDATA=synthetic-session; bili_jct=synthetic-xsrf"))goto done;
    vr_secret_compat_free(header,header_n);header=NULL;header_n=0U;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_recommend_read_finish(&owned,&e))goto done;
    static const char *const task="bilibili.tags.11111111-1111-4111-8111-111111111111";
    const char *const params[]={"fixture-provider","fixture-model","https://fixture.invalid/v1","https://fixture.invalid/v1/chat/completions"};
    const char *const wrong[]={"other-provider","fixture-model","https://fixture.invalid/v1","https://fixture.invalid/v1/chat/completions"};
    if(!vr_db_recommend_read_begin(db,VR_DB_RECOMMEND_SNAPSHOT,deadline(),&cancel,&stop,&owned,&e)||
       vr_db_recommend_read_query(owned,VR_DB_RECOMMEND_READ_CREDENTIAL,4,params,&r,&e)||r||
       !vr_db_recommend_read_query(owned,VR_DB_RECOMMEND_READ_BOUNDS,1,&task,&r,&e)||!equal(r,0U,"t"))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_recommend_read_query(owned,VR_DB_RECOMMEND_READ_PROFILE,0,NULL,&r,&e)||
       !contains(r,0U,"fixture-provider")||!contains(r,1U,"openai")||contains(r,0U,"MUST-NOT-PROJECT"))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_recommend_read_query(owned,VR_DB_RECOMMEND_READ_SELECTION,4,params,&r,&e)||
       !equal(r,0U,"2")||!equal(r,1U,"true")||!equal(r,2U,"true")||!equal(r,3U,"true"))goto done;
    vr_db_result_free(r);r=NULL;
    if(vr_db_recommend_read_query(owned,VR_DB_RECOMMEND_READ_CREDENTIAL,4,wrong,&r,&e)||r||
       !vr_db_recommend_read_query(owned,VR_DB_RECOMMEND_READ_CREDENTIAL,4,params,&r,&e)||
       !contains(r,0U,"dbplain:v1:synthetic-provider-key")||contains(r,0U,"MUST-NOT-PROJECT")||
       contains(r,0U,"other-provider"))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_recommend_read_query(owned,VR_DB_RECOMMEND_READ_SUMMARY,1,&task,&r,&e)||
       !equal(r,0U,"synthetic summary")||!equal(r,1U,"t"))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_recommend_read_finish(&owned,&e))goto done;
    atomic_store(&cancel,true);
    if(vr_db_recommend_read_begin(db,VR_DB_RECOMMEND_COOKIE,deadline(),&cancel,&stop,&owned,&e))goto done;
    puts("PASS scoped PostgreSQL recommendation projections, order, selected credential, summary and cancellation");
    status=0;
done:
    vr_secret_compat_free(header,header_n);vr_db_result_free(r);
    if(owned)vr_db_recommend_read_abort(&owned);
    if(db)vr_db_pool_close(db);
    return status;
}
