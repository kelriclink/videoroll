#define _POSIX_C_SOURCE 200809L
#include "videoroll/knowledge_rebuild_noop_fixture.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;
static bool private_socket(const char *path,const char *marker){
    static const char prefix[]="/tmp/vr-knowledge-rebuild-";
    const char *expected=getenv("VR_KNOWLEDGE_REBUILD_TEST_SOCKET");
    const char *expected_marker=getenv("VR_KNOWLEDGE_REBUILD_TEST_MARKER");
    if(!path||!expected||strcmp(path,expected)||!marker||!expected_marker||strcmp(marker,expected_marker)||
       strlen(marker)!=32U||strspn(marker,"0123456789abcdef")!=32U||
       strncmp(path,prefix,sizeof(prefix)-1U)||strstr(path,".."))return false;
    size_t n=strlen(path);
    if(n>=96U||n<=sizeof(prefix)-1U+7U||strcmp(path+n-7U,"/socket"))return false;
    for(size_t i=sizeof(prefix)-1U;i<n-7U;++i){
        unsigned char c=(unsigned char)path[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'))return false;
    }
    for(char **e=environ;e&&*e;++e)if(!strncmp(*e,"PG",2U))return false;
    char root[96],sock[128];memcpy(root,path,n-7U);root[n-7U]=0;
    struct stat st;
    if(lstat(root,&st)||!S_ISDIR(st.st_mode)||(st.st_mode&0777U)!=0700U||st.st_uid!=geteuid()||lstat(path,&st)||!S_ISDIR(st.st_mode))return false;
    int written=snprintf(sock,sizeof(sock),"%s/.s.PGSQL.5432",path);
    return written>0&&(size_t)written<sizeof(sock)&&!lstat(sock,&st)&&S_ISSOCK(st.st_mode);
}
int main(int argc,char **argv){
    if((argc!=6&&argc!=7)||!private_socket(argv[1],argv[2])||(argc==7&&strcmp(argv[6],"cancel")))return 2;
    char *end=NULL;errno=0;long limit=strtol(argv[5],&end,10);
    if(errno||!end||*end||limit<1||limit>10000)return 2;
    char conninfo[192];
    int written=snprintf(conninfo,sizeof(conninfo),"host=%s port=5432 dbname=postgres user=postgres connect_timeout=2 passfile=/dev/null",argv[1]);
    if(written<=0||(size_t)written>=sizeof(conninfo))return 2;
    vr_db_pool *db=NULL;vr_error error={0};
    if(!vr_db_pool_open(conninfo,1U,2U,&db,&error))return 2;
    atomic_bool cancelled=ATOMIC_VAR_INIT(false);
    if(argc==7)atomic_store(&cancelled,true);
    char *body=NULL;
    int result=vr_knowledge_rebuild_noop_fixture(db,argv[2],!strcmp(argv[3],"-")?NULL:argv[3],
        !strcmp(argv[4],"-")?NULL:argv[4],(int64_t)limit,&cancelled,&body,&error);
    if(result==200&&body)printf("200 %s\n",body);
    else printf("%d\n",result);
    free(body);vr_db_pool_close(db);return 0;
}
