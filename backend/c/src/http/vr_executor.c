#define _POSIX_C_SOURCE 200809L
#include "videoroll/vr_executor.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

struct vr_exec_ticket {
    struct vr_exec_ticket *next;
    void *(*run)(void *);
    void (*finish)(void *, bool);
    void *arg;
    atomic_bool cancelled;
    uint64_t queued;
    vr_exec_class kind;
};

typedef struct { vr_exec_ticket *head, *tail; } fifo;
typedef struct {
    vr_executor *owner;
    fifo pending;
    vr_exec_stats stats;
    pthread_t threads[4];
    unsigned started;
} lane;
struct vr_executor {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    bool stopping;
    void (*wake)(void *);
    void *arg;
    lane lanes[VR_EXEC_COUNT];
    fifo done;
};
static const unsigned widths[] = {4, 2, 2, 4, 1};
/* Include running and undelivered completions, not just waiting jobs. */
static const unsigned caps[] = {20, 8, 6, 12, 8};

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000U + (uint64_t)t.tv_nsec / 1000U;
}
static void push(fifo *q, vr_exec_ticket *t) {
    if (q->tail) q->tail->next = t;
    else q->head = t;
    q->tail = t;
}
static vr_exec_ticket *pop(fifo *q) {
    vr_exec_ticket *t = q->head;
    if (t) {
        q->head = t->next;
        t->next = NULL;
        if (!q->head) q->tail = NULL;
    }
    return t;
}
static void *worker(void *arg) {
    lane *l = arg;
    vr_executor *e = l->owner;
    pthread_mutex_lock(&e->lock);
    for (;;) {
        while (!l->pending.head && !e->stopping) pthread_cond_wait(&e->ready, &e->lock);
        vr_exec_ticket *t = pop(&l->pending);
        if (!t) break;
        pthread_mutex_unlock(&e->lock);
        uint64_t start = now_us();
        if (!atomic_load(&t->cancelled)) {
            bool read = t->finish && (t->kind == VR_EXEC_DB || t->kind == VR_EXEC_READY);
            if (read) vr_db_bind_read_cancel(&t->cancelled);
            t->run(t->arg);
            if (read) vr_db_bind_read_cancel(NULL);
        }
        uint64_t end = now_us();
        pthread_mutex_lock(&e->lock);
        l->stats.wait_us += start - t->queued;
        l->stats.run_us += end - start;
        push(&e->done, t);
        /* Serialize with stop: no wake after it returns. */
        if (!e->stopping && e->wake) e->wake(e->arg);
    }
    pthread_mutex_unlock(&e->lock);
    return NULL;
}
vr_executor *vr_executor_create(void (*wake)(void *), void *arg) {
    vr_executor *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    if (pthread_mutex_init(&e->lock, NULL)) { free(e); return NULL; }
    if (pthread_cond_init(&e->ready, NULL)) {
        pthread_mutex_destroy(&e->lock);
        free(e);
        return NULL;
    }
    e->wake = wake;
    e->arg = arg;
    for (unsigned i = 0; i < VR_EXEC_COUNT; ++i) {
        lane *l = &e->lanes[i];
        l->owner = e;
        while (l->started < widths[i]) {
            if (pthread_create(&l->threads[l->started], NULL, worker, l)) {
                vr_executor_destroy(e);
                return NULL;
            }
            ++l->started;
        }
    }
    return e;
}
vr_exec_ticket *vr_executor_submit(vr_executor *e, vr_exec_class kind, void *(*run)(void *),
                                   void *arg, void (*finish)(void *, bool)) {
    if (!e || (unsigned)kind >= VR_EXEC_COUNT || !run) return NULL;
    lane *l = &e->lanes[kind];
    vr_exec_ticket *t = calloc(1, sizeof(*t));
    pthread_mutex_lock(&e->lock);
    if (!t || e->stopping || l->stats.admitted >= caps[kind]) {
        ++l->stats.rejected;
        pthread_mutex_unlock(&e->lock);
        free(t);
        return NULL;
    }
    atomic_init(&t->cancelled, false);
    t->kind = kind;
    t->run = run;
    t->arg = arg;
    t->finish = finish;
    t->queued = now_us();
    ++l->stats.admitted;
    push(&l->pending, t);
    pthread_cond_broadcast(&e->ready);
    pthread_mutex_unlock(&e->lock);
    return t;
}
void vr_executor_cancel(vr_exec_ticket *t) {
    if (t && t->finish) atomic_store(&t->cancelled, true);
}
void vr_executor_complete(vr_executor *e) {
    pthread_mutex_lock(&e->lock);
    vr_exec_ticket *t;
    while ((t = pop(&e->done))) {
        vr_exec_stats *s = &e->lanes[t->kind].stats;
        --s->admitted;
        ++s->completed;
        bool cancelled = atomic_load(&t->cancelled);
        if (cancelled) ++s->cancelled;
        pthread_mutex_unlock(&e->lock);
        if (t->finish) t->finish(t->arg, cancelled);
        free(t);
        pthread_mutex_lock(&e->lock);
    }
    pthread_mutex_unlock(&e->lock);
}
vr_exec_stats vr_executor_stats(vr_executor *e, vr_exec_class kind) {
    if (!e || (unsigned)kind >= VR_EXEC_COUNT) return (vr_exec_stats){0};
    pthread_mutex_lock(&e->lock);
    vr_exec_stats stats = e->lanes[kind].stats;
    pthread_mutex_unlock(&e->lock);
    return stats;
}
void vr_executor_stop(vr_executor *e) {
    if (!e) return;
    pthread_mutex_lock(&e->lock);
    e->stopping = true;
    pthread_cond_broadcast(&e->ready);
    pthread_mutex_unlock(&e->lock);
}
void vr_executor_destroy(vr_executor *e) {
    if (!e) return;
    vr_executor_stop(e);
    for (unsigned i = 0; i < VR_EXEC_COUNT; ++i)
        for (unsigned j = 0; j < e->lanes[i].started; ++j)
            pthread_join(e->lanes[i].threads[j], NULL);
    vr_executor_complete(e);
    pthread_cond_destroy(&e->ready);
    pthread_mutex_destroy(&e->lock);
    free(e);
}
