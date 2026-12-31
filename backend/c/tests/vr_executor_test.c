#include "videoroll/vr_executor.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>

typedef struct {
    pthread_mutex_t gate;
    pthread_t owner;
    atomic_uint ran;
    unsigned delivered, cancelled;
} fixture;
static void *run(void *arg) {
    fixture *f = arg;
    pthread_mutex_lock(&f->gate);
    atomic_fetch_add(&f->ran, 1U);
    pthread_mutex_unlock(&f->gate);
    return NULL;
}
static void finish(void *arg, bool cancelled) {
    fixture *f = arg;
    assert(pthread_equal(pthread_self(), f->owner));
    ++f->delivered;
    if (cancelled) ++f->cancelled;
}
int main(void) {
    fixture f = {.gate = PTHREAD_MUTEX_INITIALIZER, .owner = pthread_self()};
    atomic_init(&f.ran, 0);
    pthread_mutex_lock(&f.gate);
    vr_executor *e = vr_executor_create(NULL, NULL);
    assert(e);
    vr_exec_ticket *last = NULL;
    for (int i = 0; i < 20; ++i) {
        last = vr_executor_submit(e, VR_EXEC_DB, run, &f, finish);
        assert(last);
    }
    assert(!vr_executor_submit(e, VR_EXEC_DB, run, &f, finish));
    assert(vr_executor_stats(e, VR_EXEC_DB).rejected == 1);
    assert(vr_executor_submit(e, VR_EXEC_READY, run, &f, finish));
    vr_executor_cancel(last);
    vr_executor_stop(e);
    assert(!vr_executor_submit(e, VR_EXEC_FILE, run, &f, finish));
    pthread_mutex_unlock(&f.gate);
    vr_executor_destroy(e);
    assert(f.delivered == 21 && f.cancelled == 1 && atomic_load(&f.ran) == 20);
    pthread_mutex_destroy(&f.gate);
    return 0;
}
