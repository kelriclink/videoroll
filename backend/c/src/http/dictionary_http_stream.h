#ifndef VR_DICTIONARY_HTTP_STREAM_H
#define VR_DICTIONARY_HTTP_STREAM_H
#include "videoroll/db.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct vr_dictionary_http_stream vr_dictionary_http_stream;
/* Caller already holds authenticated dictionary reservation. Success
 * transfers busy ownership to worker, counts inflight until all work drains. */
int vr_dictionary_http_stream_start(vr_db_pool *,pthread_mutex_t *,atomic_bool *busy,
    atomic_uint *inflight,unsigned int limit,const char *boundary,size_t expected,
    vr_dictionary_http_stream **out);
/* Reactor-side bounded copy only, no FS or SQL. 100 continues; 400/503 hold. */
int vr_dictionary_http_stream_feed(vr_dictionary_http_stream *,const void *,size_t,bool *pause);
int vr_dictionary_http_stream_finish(vr_dictionary_http_stream *);
bool vr_dictionary_http_stream_low_water(vr_dictionary_http_stream *);
bool vr_dictionary_http_stream_result(vr_dictionary_http_stream *,unsigned int *,const char **);
/* Detach session reference and wake/cancel worker; worker has its own ref. */
void vr_dictionary_http_stream_cancel(vr_dictionary_http_stream **);
#endif
