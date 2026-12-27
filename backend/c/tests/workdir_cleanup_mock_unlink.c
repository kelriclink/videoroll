/* Test-only injection into the isolated cleanup binary. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <signal.h>
#include <unistd.h>
extern int __real_unlinkat(int, const char *, int);
extern int __real_fstatat(int, const char *, struct stat *, int);
extern int __real_renameat2(int,const char *,int,const char *,unsigned);
int __wrap_renameat2(int from,const char *name,int to,const char *target,unsigned flags){
    if(getenv("VIDEOROLL_TEST_TERMINAL_CROSS_DEVICE")&&target&&!strcmp(target,"content")){
        errno=EXDEV;return -1;
    }
    return __real_renameat2(from,name,to,target,flags);
}
int __wrap_fstatat(int fd,const char *path,struct stat *st,int flags){
    int result=__real_fstatat(fd,path,st,flags);
    if(!result&&path&&!strcmp(path,"content")&&S_ISREG(st->st_mode)){
        if(getenv("VIDEOROLL_TEST_KILL_TERMINAL_STAGED"))raise(SIGKILL);
        if(getenv("VIDEOROLL_TEST_DELAY_TERMINAL_STAGE"))sleep(3);
    }
    return result;
}
int __wrap_unlinkat(int fd, const char *path, int flags){
    if(getenv("VIDEOROLL_TEST_KILL_TERMINAL_FINALIZE")&&path&&!strcmp(path,"content")&&flags==0)
        raise(SIGKILL);
    if(getenv("VIDEOROLL_TEST_DELAY_UNLINK")&&path&&!strncmp(path,"delay-",6))
        sleep(2);
    const char *name=getenv("VIDEOROLL_TEST_UNLINK_FAILURE");
    if(name&&path&&!strcmp(name,path)){
        if(getenv("VIDEOROLL_TEST_KILL_ON_UNLINK"))raise(SIGKILL);
        const char *replacement=getenv("VIDEOROLL_TEST_REPLACEMENT_DIR");
        if(replacement)(void)mkdir(replacement,0700);
        errno=EACCES;return -1;
    }
    return __real_unlinkat(fd,path,flags);
}
