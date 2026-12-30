#ifndef VIDEOROLL_SUBTITLE_MODEL_PROXY_PRIVATE_H
#define VIDEOROLL_SUBTITLE_MODEL_PROXY_PRIVATE_H
#include "videoroll/db.h"
#include <curl/curl.h>
#include <pthread.h>
#include <stdatomic.h>

int vr_model_proxy_read(vr_db_pool *, pthread_mutex_t *, const atomic_bool *, char **);
bool vr_model_proxy_valid(const char *);
/* A null unsigned port pointer expects HTTPS port 443. A zero port permits any port. */
curl_socket_t vr_model_public_socket(void *, curlsocktype, struct curl_sockaddr *);
#endif
