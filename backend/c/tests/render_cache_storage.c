/* cc -std=c11 -Wall -Wextra -Werror backend/c/tests/render_cache_storage.c -o /tmp/vr-cache-test */
#define _GNU_SOURCE
#include "../src/services/render_cache_storage.h"
#include <assert.h>
#include <signal.h>
#include <sys/wait.h>

int main(void) {
    char base[]="/tmp/vr-ass-test-XXXXXX",ns[128];
    assert(mkdtemp(base));
    snprintf(ns,sizeof(ns),"%s/videoroll-ass-v1-%ju",base,(uintmax_t)geteuid());
    assert(!setenv("VIDEOROLL_V2_ASS_CACHE_DIR",base,1));
    assert(!setenv("VIDEOROLL_V2_ASS_CACHE_GLOBAL_MIB","2",1));
    const char *reason=NULL;
    vr_cache_lease a,b;
    int ready[2];
    assert(!pipe(ready));
    pid_t child=fork();
    assert(child>=0);
    if (!child) {
        close(ready[0]);
        int fd=cache_acquire(&a,1<<20,64,64,1,1,&reason);
        assert(fd>=0);
        int file=openat(fd,"frame.png",O_CREAT|O_EXCL|O_WRONLY,0600);
        assert(file>=0);
        close(file);
        assert(write(ready[1],a.name,sizeof(a.name))==sizeof(a.name));
        close(ready[1]);
        for (;;) pause();
    }
    close(ready[1]);
    assert(read(ready[0],a.name,sizeof(a.name))==sizeof(a.name));
    close(ready[0]);
    int root=open(ns,O_RDONLY|O_DIRECTORY);
    assert(root>=0);
    assert(cache_acquire(&b,1<<20,64,64,1,1,&reason)<0);
    assert(!strcmp(reason,"global cache budget exhausted"));
    assert(!faccessat(root,a.name,F_OK,0));
    assert(!kill(child,SIGKILL));
    int status;
    assert(waitpid(child,&status,0)==child&&WIFSIGNALED(status));
    assert(!mkdirat(root,"unrelated",0700));
    int fd=cache_acquire(&b,1<<20,64,64,1,1,&reason);
    assert(fd>=0&&faccessat(root,a.name,F_OK,0)<0&&errno==ENOENT);
    assert(!faccessat(root,b.name,F_OK,0));
    cache_release(&b,fd);
    assert(faccessat(root,b.name,F_OK,0)<0&&errno==ENOENT);
    assert(cache_acquire(&b,1<<20,512,512,1,1,&reason)<0); /* transient PNGs */
    assert(!setenv("VIDEOROLL_V2_ASS_CACHE_GLOBAL_MIB","0",1));
    assert(cache_acquire(&b,1<<20,64,64,1,1,&reason)<0);
    assert(!unlinkat(root,"unrelated",AT_REMOVEDIR));
    close(root);
    assert(!rmdir(ns)&&!rmdir(base));
    puts("PASS: configured cache root, live reservations, transient budget, SIGKILL recovery and clean release");
}
