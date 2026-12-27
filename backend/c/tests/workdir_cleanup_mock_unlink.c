/* Test-only injection into the isolated cleanup binary. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <signal.h>
extern int __real_unlinkat(int, const char *, int);
int __wrap_unlinkat(int fd, const char *path, int flags){
    const char *name=getenv("VIDEOROLL_TEST_UNLINK_FAILURE");
    if(name&&path&&!strcmp(name,path)){
        if(getenv("VIDEOROLL_TEST_KILL_ON_UNLINK"))raise(SIGKILL);
        const char *replacement=getenv("VIDEOROLL_TEST_REPLACEMENT_DIR");
        if(replacement)(void)mkdir(replacement,0700);
        errno=EACCES;return -1;
    }
    return __real_unlinkat(fd,path,flags);
}
