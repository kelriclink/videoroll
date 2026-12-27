/* Test-only injection into the isolated cleanup binary. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <signal.h>
#include <unistd.h>
extern int __real_unlinkat(int, const char *, int);
int __wrap_unlinkat(int fd, const char *path, int flags){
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
