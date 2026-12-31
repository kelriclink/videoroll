/* Offline budget exhaustion: a read consumes 31 monotonic seconds without
 * sleeping. Only the selected regular file triggers it; wall/DB time is real. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int expired;

int clock_gettime(clockid_t clock, struct timespec *value) {
    int (*next)(clockid_t,struct timespec *)=dlsym(RTLD_NEXT,"clock_gettime");
    int result=next(clock,value);
    if (!result && expired && clock==CLOCK_MONOTONIC) value->tv_sec+=31;
    return result;
}

ssize_t pread(int fd, void *buffer, size_t size, off_t offset) {
    ssize_t (*next)(int,void *,size_t,off_t)=dlsym(RTLD_NEXT,"pread");
    struct stat actual,target;
    const char *path=getenv("VR_SLOW_TARGET");
    if (path && !offset && !fstat(fd,&actual) && !stat(path,&target) &&
        actual.st_dev==target.st_dev && actual.st_ino==target.st_ino) expired=1;
    return next(fd,buffer,size,offset);
}
