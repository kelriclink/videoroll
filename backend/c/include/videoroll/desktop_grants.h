#ifndef VIDEOROLL_DESKTOP_GRANTS_H
#define VIDEOROLL_DESKTOP_GRANTS_H

#include <stdatomic.h>
#include "videoroll/db.h"
#include "videoroll/desktop_grants_policy.h"

/* Gate for isolated fixture callers only. No ordinary HTTP adapter can
 * enable this gate from request input. */
typedef enum {
    VR_DESKTOP_GRANTS_DISABLED = 0,
    VR_DESKTOP_GRANTS_ISOLATED_FIXTURE
} vr_desktop_grants_mode;
typedef struct {
    vr_desktop_grants_mode mode;
    bool raw_target_validated;
    bool ordered_cookie_headers_validated;
    bool trusted_proxy_scope_validated;
} vr_desktop_grants_gate;

typedef struct {
    vr_desktop_span original_uri, grant, resource;
    size_t original_uri_count, grant_count, resource_count;
} vr_desktop_grants_proxy_headers;

typedef struct {
    unsigned status;
    const char *detail; /* fixed public literal; never DB/credential content */
    char token[44], desktop_type[8], resource_id[37], expires_at[40];
    unsigned reconnect_limit;
} vr_desktop_grants_reply;

/* Header-phase preflight for the isolated transport. */
unsigned vr_desktop_grants_preflight(vr_db_pool *db, const char *legacy_secret,
    const vr_desktop_grants_gate *gate, const vr_desktop_span *cookies,
    size_t cookie_count);
unsigned vr_desktop_grants_issue(vr_db_pool *db, const char *legacy_secret,
    const vr_desktop_grants_gate *gate, const vr_desktop_span *cookies,
    size_t cookie_count, vr_desktop_span body, vr_desktop_grants_reply *reply);
/* Fixture-only guarded issue uses the same core, but revalidates the
 * private owner/liveness immediately before every actual insert. A lost
 * acknowledgement after insertion is never a retry permission. */
unsigned vr_desktop_grants_issue_guarded(vr_db_pool *,const char *,
    const vr_desktop_grants_gate *,const vr_desktop_span *,size_t,vr_desktop_span,
    bool (*permit)(void *),void *,const char *fixture_marker,vr_desktop_grants_reply *);
unsigned vr_desktop_grants_authorize(vr_db_pool *db, const char *legacy_secret,
    const vr_desktop_grants_gate *gate, const vr_desktop_span *cookies,
    size_t cookie_count, const vr_desktop_grants_proxy_headers *headers,
    vr_desktop_grants_reply *reply);
/* Private owner-guarded authorization: revalidate before row acquisition,
 * mutation and commit. Uncertain commit is never a replay permission. */
unsigned vr_desktop_grants_authorize_guarded(vr_db_pool *,const char *,
    const vr_desktop_grants_gate *,const vr_desktop_span *,size_t,
    const vr_desktop_grants_proxy_headers *,bool (*permit)(void *),void *,
    const char *fixture_marker,vr_desktop_grants_reply *);
/* Call after consuming the response, even on failure. Token is returned only
 * by successful issuance; never log or persist the plaintext token. */
void vr_desktop_grants_reply_clear(vr_desktop_grants_reply *reply);

/* V1 service entry points for authenticated HTTP adapters. Pass complete
 * Cookie fields in receive order, without joining repeats. Preflight can
 * run before body intake; issue authenticates again and accepts at most
 * VR_DESKTOP_GRANT_BODY_MAX bytes. Never retry after an uncertain insert. */
unsigned vr_desktop_grants_v1_preflight(vr_db_pool *db, const char *legacy_secret,
    const vr_desktop_span *cookies, size_t cookie_count);
unsigned vr_desktop_grants_v1_issue(vr_db_pool *db, const char *legacy_secret,
    const vr_desktop_span *cookies, size_t cookie_count, vr_desktop_span body,
    vr_desktop_grants_reply *reply);
/* Invoke only from a trusted noVNC proxy channel which overwrites all scope
 * fields. This is a service entry point, so caller authentication for the
 * proxy channel must be done before invocation. Cookie ownership is still
 * independently checked here. A lost response must never replay a check. */
unsigned vr_desktop_grants_v1_authorize(vr_db_pool *db, const char *legacy_secret,
    const vr_desktop_span *cookies, size_t cookie_count,
    const vr_desktop_grants_proxy_headers *headers, vr_desktop_grants_reply *reply);


/* B172 dormant private listener lifecycle. Request authority is opaque and
 * unminted; no constructor or normal server caller. The trusted worker must
 * provide a complete raw literal target, exact ordered header occurrences,
 * framed body and proxy-derived overwrite proof. Numeric flags do not grant it.
 * Reply must be zero initialized. Owned body contains sensitive token on 200;
 * deliver once without logging and clear. effect_attempted prohibits retries
 * even after a response allocation/disconnect failure or ambiguous DB commit. */
typedef struct vr_desktop_listener_request vr_desktop_listener_request;
typedef struct vr_desktop_listener_ticket vr_desktop_listener_ticket;
typedef struct {
    unsigned status;
    bool handled,effect_attempted;
    char *json;
    size_t length;
} vr_desktop_listener_reply;
unsigned vr_desktop_listener_begin(vr_desktop_listener_request *,int64_t deadline,
    const atomic_bool *,vr_desktop_listener_ticket **,vr_desktop_listener_reply *);
unsigned vr_desktop_listener_feed(vr_desktop_listener_ticket **,const void *,size_t,
    const atomic_bool *,vr_desktop_listener_reply *);
unsigned vr_desktop_listener_finish(vr_desktop_listener_ticket **,bool complete_frame,
    const atomic_bool *,vr_desktop_listener_reply *);
void vr_desktop_listener_abort(vr_desktop_listener_ticket **);
unsigned vr_desktop_listener_authorize(vr_desktop_listener_request *,int64_t deadline,
    const atomic_bool *,vr_desktop_listener_reply *);
void vr_desktop_listener_reply_clear(vr_desktop_listener_reply *);

#endif
