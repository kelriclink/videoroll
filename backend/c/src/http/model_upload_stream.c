#define _GNU_SOURCE
#include "model_upload_stream.h"
#include "videoroll/dictionary_import_core.h"
#include "videoroll/subtitle_model_store.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define QUEUE_BYTES (1024U * 1024U)
#define CHUNK_BYTES (64U * 1024U)
#define HEADER_BYTES 8192U
#define MARKER_BYTES 74U
#define WORKERS 2U

struct vr_model_upload_stream {
    atomic_uint refs;
    atomic_bool cancelled, done;
    atomic_uint *inflight;
    pthread_mutex_t mutex;
    pthread_cond_t ready;
    uint64_t expected, accepted;
    size_t head, used;
    bool input_done;
    char name[65], marker[MARKER_BYTES + 1U];
    size_t marker_n;
    unsigned char *queue;
    unsigned status;
    char *body;
    const char *detail;
};

static const char malformed[] = "invalid input: malformed model multipart";
static const char malformed_chunk[] = "invalid input: malformed ZIP upload chunk";

static void release(vr_model_upload_stream *s) {
    if (atomic_fetch_sub(&s->refs, 1U) != 1U) return;
    pthread_cond_destroy(&s->ready);
    pthread_mutex_destroy(&s->mutex);
    free(s->queue);
    free(s->body);
    free(s);
}

void vr_model_upload_stream_cancel(vr_model_upload_stream **out) {
    if (!out || !*out) return;
    vr_model_upload_stream *s = *out;
    *out = NULL;
    atomic_store(&s->cancelled, true);
    pthread_mutex_lock(&s->mutex);
    pthread_cond_signal(&s->ready);
    pthread_mutex_unlock(&s->mutex);
    release(s);
}

typedef enum { START, HEADERS, FILE_DATA, COMPLETE } upload_phase;
typedef struct {
    unsigned char chunk[CHUNK_BYTES + HEADER_BYTES + MARKER_BYTES + 4U];
    size_t used;
    upload_phase phase;
    vr_model_upload *upload;
} upload_parser;

static void used_bytes(upload_parser *p, size_t consumed) {
    p->used -= consumed;
    if (p->used && consumed) memmove(p->chunk, p->chunk + consumed, p->used);
}

/* Process the first part only. Retain a short delimiter prefix across
 * callbacks so the next read can distinguish ordinary binary data. */
static int parse(vr_model_upload_stream *s, upload_parser *p) {
    if (p->phase == START) {
        s->detail = malformed;
        if (p->used < s->marker_n) return 200;
        if (memcmp(p->chunk, s->marker + 2U, s->marker_n - 2U)) return 400;
        const unsigned char *suffix = p->chunk + s->marker_n - 2U;
        if (!memcmp(suffix, "--", 2U)) {
            s->detail = "invalid input: model upload file is required";
            return 400;
        }
        if (memcmp(suffix, "\r\n", 2U)) return 400;
        used_bytes(p, s->marker_n);
        p->phase = HEADERS;
    }
    if (p->phase == HEADERS) {
        const unsigned char *end = memmem(p->chunk, p->used, "\r\n\r\n", 4U);
        s->detail = malformed;
        if (!end) return p->used > HEADER_BYTES + 3U ? 400 : 200;
        size_t n = (size_t)(end - p->chunk);
        if (n > HEADER_BYTES) return 400;
        int status = vr_multipart_model_file_header((const char *)p->chunk, n, &s->detail);
        if (status != 200) return status;
        status = vr_model_upload_open(s->name, &s->cancelled, &p->upload, &s->detail);
        if (status != 200) return status;
        used_bytes(p, n + 4U);
        p->phase = FILE_DATA;
    }
    if (p->phase == FILE_DATA) {
        size_t at = 0;
        while (at < p->used) {
            const unsigned char *delimiter = memmem(p->chunk + at, p->used - at, s->marker, s->marker_n);
            if (!delimiter) break;
            size_t offset = (size_t)(delimiter - p->chunk);
            if (p->used - offset < s->marker_n + 2U) {
                int status = vr_model_upload_write(p->upload, p->chunk, offset, &s->detail);
                if (status == 200) used_bytes(p, offset);
                return status;
            }
            const unsigned char *suffix = delimiter + s->marker_n;
            if (!memcmp(suffix, "--", 2U) || !memcmp(suffix, "\r\n", 2U)) {
                int status = vr_model_upload_write(p->upload, p->chunk, offset, &s->detail);
                p->phase = COMPLETE;
                p->used = 0;
                return status;
            }
            at = offset + 1U;
        }
        if (p->used >= s->marker_n) {
            size_t n = p->used - s->marker_n + 1U;
            int status = vr_model_upload_write(p->upload, p->chunk, n, &s->detail);
            if (status == 200) used_bytes(p, n);
            return status;
        }
    }
    if (p->phase == COMPLETE) p->used = 0;
    return 200;
}

static void *worker(void *arg) {
    vr_model_upload_stream *s = arg;
    upload_parser p = {0};
    int status = 200;
    for (;;) {
        pthread_mutex_lock(&s->mutex);
        while (!s->used && !s->input_done && !atomic_load(&s->cancelled))
            pthread_cond_wait(&s->ready, &s->mutex);
        if (atomic_load(&s->cancelled)) {
            pthread_mutex_unlock(&s->mutex);
            status = 503;
            s->detail = "model upload cancelled";
            break;
        }
        size_t n = s->used;
        if (n > CHUNK_BYTES) n = CHUNK_BYTES;
        if (n > QUEUE_BYTES - s->head) n = QUEUE_BYTES - s->head;
        if (n) {
            memcpy(p.chunk + p.used, s->queue + s->head, n);
            p.used += n;
            s->head = (s->head + n) % QUEUE_BYTES;
            s->used -= n;
        }
        bool end = s->input_done && !s->used;
        pthread_mutex_unlock(&s->mutex);
        if (n) status = parse(s, &p);
        if (status != 200) break;
        if (end) {
            if (p.phase == COMPLETE) status = vr_model_upload_install(p.upload, &s->body, &s->detail);
            else { status = 400; s->detail = p.phase == FILE_DATA ? malformed_chunk : malformed; }
            break;
        }
    }
    vr_model_upload_close(p.upload);
    s->status = (unsigned)status;
    atomic_uint *inflight = s->inflight;
    atomic_store(&s->done, true);
    release(s);
    atomic_fetch_sub(inflight, 1U);
    return NULL;
}

int vr_model_upload_stream_start(atomic_uint *inflight, const char *name, const char *boundary,
                                 uint64_t content_length, vr_model_upload_stream **out) {
    if (atomic_fetch_add(inflight, 1U) >= WORKERS) {
        atomic_fetch_sub(inflight, 1U);
        return 503;
    }
    vr_model_upload_stream *s = calloc(1, sizeof(*s));
    bool mutex = false, cond = false;
    if (!s) goto failed;
    size_t b = strlen(boundary);
    if (!b || b > MARKER_BYTES - 4U || strlen(name) >= sizeof(s->name) ||
        !content_length || content_length > VR_MODEL_MULTIPART_MAX) goto failed;
    s->queue = malloc(QUEUE_BYTES);
    if (!s->queue || pthread_mutex_init(&s->mutex, NULL)) goto failed;
    mutex = true;
    if (pthread_cond_init(&s->ready, NULL)) goto failed;
    cond = true;
    atomic_init(&s->refs, 2U);
    atomic_init(&s->cancelled, false);
    atomic_init(&s->done, false);
    s->inflight = inflight;
    s->expected = content_length;
    memcpy(s->name, name, strlen(name) + 1U);
    memcpy(s->marker, "\r\n--", 4U);
    memcpy(s->marker + 4U, boundary, b);
    s->marker_n = b + 4U;
    pthread_attr_t attr;
    pthread_t thread;
    int rc = pthread_attr_init(&attr);
    if (!rc) {
        rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!rc) rc = pthread_create(&thread, &attr, worker, s);
        pthread_attr_destroy(&attr);
    }
    if (rc) goto failed;
    *out = s;
    return 100;
failed:
    if (s) {
        if (cond) pthread_cond_destroy(&s->ready);
        if (mutex) pthread_mutex_destroy(&s->mutex);
        free(s->queue);
        free(s);
    }
    atomic_fetch_sub(inflight, 1U);
    return 500;
}

int vr_model_upload_stream_feed(vr_model_upload_stream *s, const void *data, size_t n, bool *pause) {
    *pause = false;
    if (atomic_load(&s->done)) return 100;
    int status = 100;
    pthread_mutex_lock(&s->mutex);
    if (s->input_done || (uint64_t)n > s->expected - s->accepted) status = 400;
    else if (n > QUEUE_BYTES - s->used) status = 503;
    else if (n) {
        size_t tail = (s->head + s->used) % QUEUE_BYTES;
        size_t first = n < QUEUE_BYTES - tail ? n : QUEUE_BYTES - tail;
        memcpy(s->queue + tail, data, first);
        if (first < n) memcpy(s->queue, (const unsigned char *)data + first, n - first);
        s->used += n;
        s->accepted += n;
        *pause = s->used >= QUEUE_BYTES / 2U;
        pthread_cond_signal(&s->ready);
    }
    pthread_mutex_unlock(&s->mutex);
    return status;
}

bool vr_model_upload_stream_finish(vr_model_upload_stream *s) {
    if (atomic_load(&s->done)) return true;
    pthread_mutex_lock(&s->mutex);
    bool complete = s->accepted == s->expected;
    if (complete) {
        s->input_done = true;
        pthread_cond_signal(&s->ready);
    }
    pthread_mutex_unlock(&s->mutex);
    return complete;
}

bool vr_model_upload_stream_low_water(vr_model_upload_stream *s) {
    pthread_mutex_lock(&s->mutex);
    bool ready = s->used <= QUEUE_BYTES / 4U;
    pthread_mutex_unlock(&s->mutex);
    return ready;
}

bool vr_model_upload_stream_result(vr_model_upload_stream *s, unsigned *status,
                                   const char **body, const char **detail) {
    if (!atomic_load(&s->done)) return false;
    *status = s->status;
    *body = s->body;
    *detail = s->detail;
    return true;
}
