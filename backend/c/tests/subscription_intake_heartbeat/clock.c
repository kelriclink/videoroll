#define _POSIX_C_SOURCE 200809L
#include "subscription_intake_heartbeat.h"

#include <assert.h>
#include <stdio.h>

/* The optimizer cannot see the linker's redirection of clock_gettime. */
static volatile int64_t ms;
static volatile unsigned reads;
static atomic_bool stop;

int __wrap_clock_gettime(clockid_t id, struct timespec *t) {
    assert(id == CLOCK_MONOTONIC);
    ++reads;
    if (ms < 0) return -1;
    t->tv_sec = (time_t)(ms / 1000);
    t->tv_nsec = (long)(ms % 1000) * 1000000L;
    return 0;
}

static void interval(int64_t ttl, int64_t delay) {
    vr_intake_heartbeat beat = {0};
    ms = 123;
    assert(vr_intake_heartbeat_start(&beat, ttl));
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_WAIT);
    ms += delay - 1;
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_WAIT);
    ++ms;
    unsigned before = reads;
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_RENEW);
    assert(reads == before + 1);
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_RENEW);
    ms += 4 * delay + 99;
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_RENEW);
    ++ms;
    assert(vr_intake_heartbeat_start(&beat, ttl)); /* only start reschedules */
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_WAIT);
    ms += delay - 1;
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_WAIT);
    ++ms;
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_RENEW);
}

static void terminal(vr_intake_heartbeat *beat) {
    unsigned before = reads;
    ms = 300000;
    atomic_store(&stop, false);
    assert(vr_intake_heartbeat_check(beat, &stop) == VR_INTAKE_HELD);
    assert(!vr_intake_heartbeat_start(beat, 60));
    assert(reads == before);
}

int main(void) {
    interval(60, 20000);
    interval(125, 41000);
    interval(179, 59000);
    interval(180, 60000);
    interval(900, 60000);
    interval(3600, 60000);

    vr_intake_heartbeat beat = {0};
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_HELD);
    terminal(&beat);
    assert(!vr_intake_heartbeat_start(&(vr_intake_heartbeat){0}, 59));
    assert(!vr_intake_heartbeat_start(&(vr_intake_heartbeat){0}, 3601));

    beat = (vr_intake_heartbeat){0};
    ms = 0;
    assert(vr_intake_heartbeat_start(&beat, 60));
    ms = 19000;
    assert(vr_intake_heartbeat_start(&beat, 60)); /* provider renewed */
    ms = 20000;
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_WAIT);
    --ms; /* behind the last check, but still ahead of start */
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_HELD);
    terminal(&beat);

    beat = (vr_intake_heartbeat){0};
    assert(vr_intake_heartbeat_start(&beat, 60));
    --ms;
    assert(!vr_intake_heartbeat_start(&beat, 60));
    terminal(&beat);

    beat = (vr_intake_heartbeat){0};
    assert(vr_intake_heartbeat_start(&beat, 60));
    ms += 20000;
    atomic_store(&stop, true);
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_HELD);
    terminal(&beat);

    beat = (vr_intake_heartbeat){0};
    assert(vr_intake_heartbeat_start(&beat, 60));
    ms = -1;
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_HELD);
    assert(!vr_intake_heartbeat_start(&(vr_intake_heartbeat){0}, 60));
    terminal(&beat);

    beat = (vr_intake_heartbeat){0};
    ms = INT64_MAX - 40000;
    assert(vr_intake_heartbeat_start(&beat, 60));
    ms += 20000;
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_RENEW);
    ++ms;
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_RENEW);
    assert(!vr_intake_heartbeat_start(&beat, 60));
    assert(vr_intake_heartbeat_check(&beat, &stop) == VR_INTAKE_HELD);
    terminal(&beat);
    puts("subscription intake heartbeat: OK");
    return 0;
}
