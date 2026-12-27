#define _POSIX_C_SOURCE 200809L
#include "sau_delete_proxy_private.h"
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
_Static_assert(ATOMIC_BOOL_LOCK_FREE==2,"signal flag must be lock free");
static atomic_bool stopping=ATOMIC_VAR_INIT(false);
static void stop(int signal){(void)signal;atomic_store(&stopping,true);}
int main(int argc,char **argv){
    if(argc!=3||strcmp(argv[1],"--listener-fd")||!*argv[2]||
       strspn(argv[2],"0123456789")!=strlen(argv[2]))return 2;
    errno=0;char *end=NULL;long fd=strtol(argv[2],&end,10);
    if(errno||!end||*end||fd<3||fd>INT_MAX)return 2;
    const char *gate=getenv("VIDEOROLL_C_SAU_DELETE_PROXY");
    if(!gate||strcmp(gate,"true")){(void)close((int)fd);return 2;}
    struct sigaction action={.sa_handler=stop};
    if(sigemptyset(&action.sa_mask)||sigaction(SIGTERM,&action,NULL)||sigaction(SIGINT,&action,NULL)){
        (void)close((int)fd);return 2;
    }
    /* Explicit operator startup config; this role has no DB/SQL or local
     * credential store, no dynamically supplied caller origin. */
    vr_config cfg={.internal_token=getenv("VIDEOROLL_V2_INTERNAL_TOKEN"),
        .legacy_internal_secret=getenv("INTERNAL_API_SECRET"),
        .social_publisher_url=getenv("VIDEOROLL_V2_SOCIAL_PUBLISHER_URL")};
    vr_error error={0};
    return vr_sau_delete_proxy_h1_run((int)fd,&cfg,&stopping,&error)==0?0:1;
}
