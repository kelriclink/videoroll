#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
/* Test only: reap the exact synthetic leader before supervisor cleanup, and
 * trace every SIGKILL. Never substitute or signal a different actual PID. */
static void trace(const char *kind,pid_t pid){
    const char *file=getenv("VR_PROBE_TRACE");if(!file)return;
    int saved=errno;
    int fd=open(file,O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0600);
    if(fd>=0){char line[96];int n=snprintf(line,sizeof(line),"%s %ld\n",kind,(long)pid);if(n>0)(void)write(fd,line,(size_t)n);close(fd);}
    errno=saved;
}
int waitid(idtype_t type,id_t id,siginfo_t *info,int options){
    int (*real)(idtype_t,id_t,siginfo_t*,int)=dlsym(RTLD_NEXT,"waitid");
    int result=real(type,id,info,options);
    if(result==0&&type==P_PID&&(options&WNOWAIT)&&info->si_pid>1){
        static unsigned int observed;
        ++observed;trace("observe",info->si_pid);
        const char *mode=getenv("VR_PROBE_REAP_MODE");
        if(mode&&((!strcmp(mode,"eof_echild")&&observed==1U)||
                  (!strcmp(mode,"cleanup_echild")&&observed==2U)||
                  (!strcmp(mode,"mismatch")&&observed==1U))){
            pid_t (*reap)(pid_t,int*,int)=dlsym(RTLD_NEXT,"waitpid");
            int status;pid_t child=info->si_pid;
            if(reap(child,&status,0)==child){
                trace("external-reap",child);
                if(!strcmp(mode,"mismatch")){info->si_pid=child+1;trace("mismatch",info->si_pid);return 0;}
                errno=ECHILD;return -1;
            }
        }
    }
    return result;
}
int kill(pid_t pid,int sig){
    int (*real)(pid_t,int)=dlsym(RTLD_NEXT,"kill");
    if(sig==SIGKILL)trace("kill",pid);
    return real(pid,sig);
}
int posix_spawn(pid_t *pid,const char *path,const posix_spawn_file_actions_t *actions,
    const posix_spawnattr_t *attr,char *const argv[],char *const envp[]){
    int (*real)(pid_t*,const char*,const posix_spawn_file_actions_t*,const posix_spawnattr_t*,char*const[],char*const[])=dlsym(RTLD_NEXT,"posix_spawn");
    const char *mode=getenv("VR_PROBE_REAP_MODE");
    if(mode&&!strcmp(mode,"invalid_pid")){*pid=1;trace("invalid-pid",1);return 0;}
    return real(pid,path,actions,attr,argv,envp);
}
