#ifndef VR_SUBSCRIPTION_INTAKE_HEARTBEAT_H
#define VR_SUBSCRIPTION_INTAKE_HEARTBEAT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* One zero-initialized clock per worker claim. No DB access or background
 * thread: check only between transactions. Never reuse a failed claim. */
typedef struct {
    int64_t last_ms, next_ms;
    bool held;
} vr_intake_heartbeat;

typedef enum { VR_INTAKE_HELD, VR_INTAKE_WAIT, VR_INTAKE_RENEW } vr_intake_beat_state;

static inline bool vr_intake_heartbeat_sample(vr_intake_heartbeat *beat) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0 || t.tv_sec < 0 ||
        t.tv_sec > INT64_MAX / 1000 - 1 || t.tv_nsec < 0 || t.tv_nsec >= 1000000000L)
        return false;
    int64_t now = (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
    if (now < beat->last_ms) return false;
    beat->last_ms = now;
    return true;
}

/* Sample before a claim/renewal write, not on entry to finish: time spent
 * writing or enumerating must not extend the perceived lease. */
static inline bool vr_intake_heartbeat_start(vr_intake_heartbeat *beat, int64_t ttl) {
    if (!beat || beat->held) return false;
    beat->held = true;
    if (ttl < 60 || ttl > 3600) return false; /* worker's effective TTL */
    int64_t seconds = ttl / 3;
    int64_t interval_ms = (seconds > 60 ? 60 : seconds) * 1000;
    if (!vr_intake_heartbeat_sample(beat) || beat->last_ms > INT64_MAX - interval_ms) return false;
    beat->next_ms = beat->last_ms + interval_ms;
    beat->held = false;
    return true;
}

/* RENEW stays due until the synchronous renewal path calls start. The
 * caller must abandon the claim on any failure or unknown commit ACK.
 * WAIT is a timing decision, not proof of database ownership. */
static inline vr_intake_beat_state vr_intake_heartbeat_check(vr_intake_heartbeat *beat,
                                                           const atomic_bool *cancel) {
    if (!beat || beat->held) return VR_INTAKE_HELD;
    if (!beat->next_ms || !cancel || atomic_load(cancel) || !vr_intake_heartbeat_sample(beat)) {
        beat->held = true;
        return VR_INTAKE_HELD;
    }
    return beat->last_ms < beat->next_ms ? VR_INTAKE_WAIT : VR_INTAKE_RENEW;
}

#endif
