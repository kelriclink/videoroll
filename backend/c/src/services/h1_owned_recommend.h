#ifndef VIDEOROLL_H1_OWNED_RECOMMEND_PRIVATE_H
#define VIDEOROLL_H1_OWNED_RECOMMEND_PRIVATE_H
#include "videoroll/config.h"
#include <stdatomic.h>
/* Noninstalled target only. Caller keeps exclusive nonblocking exact loopback listening socket,
 * immutable config and stop flag alive. Accepts and closes at most one socket,
 * no exported frame/authority or callback. Returns locally written HTTP status, not peer receipt (never
 * success until business independently qualified), 0 no accept, -1 uncertain.
 * Diagnostic path: never calls DB/business core. Not wired into normal server. */
int vr_h1_owned_recommend_accept_once(int listener,const vr_config *config,
    const atomic_bool *stop,vr_error *error);
/* Standalone noninstalled lifecycle takes exclusive listener ownership on
 * entry, creates its own dedicated pool from a deep copy of this trusted
 * immutable startup config, serves one frame at a time, and closes both
 * after at most one business attempt (never reuse an uncertain lease).
 * Optional independent accounting pool/queue created at startup; at most
 * one post-response synchronous best-effort drain, may block outside request
 * deadline. Stop storage must stay valid until return. Startup connect may block;
 * outside request deadline. No caller DB/authority argument or normal caller. */
int vr_h1_owned_recommend_run(int listener,const vr_config *config,
    const atomic_bool *stop,vr_error *error);
#endif
