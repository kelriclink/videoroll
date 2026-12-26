#define _POSIX_C_SOURCE 200809L
#include "sau_h1_import.h"
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
/* This intentionally is not an installed videoroll-c mode. Launcher
 * establishes an exclusive loopback listener and gives the inherited FD.
 * No caller-controlled CLI database URL, credential or external binding. */
_Static_assert(ATOMIC_BOOL_LOCK_FREE==2,"signal flag must be lock free");
static atomic_bool stopping=ATOMIC_VAR_INIT(false);
static void stop(int signum){(void)signum;atomic_store(&stopping,true);}
int main(int argc,char **argv){
    if(argc!=3||strcmp(argv[1],"--listener-fd")||!*argv[2]||
       strspn(argv[2],"0123456789")!=strlen(argv[2]))return 2;
    errno=0;char *end=NULL;long fd=strtol(argv[2],&end,10);
    if(errno||!end||*end||fd<3||fd>INT_MAX)return 2;
    struct sigaction action={.sa_handler=stop};
    if(sigemptyset(&action.sa_mask)||sigaction(SIGTERM,&action,NULL)||sigaction(SIGINT,&action,NULL)){
        (void)close((int)fd);return 2;
    }
    vr_config cfg;vr_error error={0};
    if(!vr_config_load_sau_readonly(&cfg,&error)){(void)close((int)fd);return 2;}
    const char *gate=getenv("VIDEOROLL_C_SAU_EXTERNAL_IMPORT");
    const char *root=getenv("VR_SAU_IMPORT_FIXTURE_ROOT"),*marker=getenv("VR_SAU_IMPORT_FIXTURE_MARKER");
    if(!root||!marker){(void)close((int)fd);return 2;}
    return vr_h1_owned_sau_import_run((int)fd,&cfg,gate&&!strcmp(gate,"true"),root,marker,&stopping,&error)==0?0:1;
}
