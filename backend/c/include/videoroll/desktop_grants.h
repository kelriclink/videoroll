#ifndef VIDEOROLL_DESKTOP_GRANTS_H
#define VIDEOROLL_DESKTOP_GRANTS_H

#include "videoroll/db.h"
#include "videoroll/desktop_grants_policy.h"

/* No live ingress is qualified. Only the isolated fixture can explicitly
 * enable this service; production integration requires a new reviewed gate.
 * These facts must be established by the caller's trusted boundary, NEVER
 * parsed from request headers/body or configuration/environment toggles. */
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

/* Optional header-phase preflight for a future trusted transport. It must
 * precede any body intake; issue re-authenticates before parsing the body.
 * No production HTTP registration or authority provider exists yet. */
unsigned vr_desktop_grants_preflight(vr_db_pool *db, const char *legacy_secret,
    const vr_desktop_grants_gate *gate, const vr_desktop_span *cookies,
    size_t cookie_count);
unsigned vr_desktop_grants_issue(vr_db_pool *db, const char *legacy_secret,
    const vr_desktop_grants_gate *gate, const vr_desktop_span *cookies,
    size_t cookie_count, vr_desktop_span body, vr_desktop_grants_reply *reply);
unsigned vr_desktop_grants_authorize(vr_db_pool *db, const char *legacy_secret,
    const vr_desktop_grants_gate *gate, const vr_desktop_span *cookies,
    size_t cookie_count, const vr_desktop_grants_proxy_headers *headers,
    vr_desktop_grants_reply *reply);
/* Call after consuming the response, even on failure. Token is returned only
 * by successful issuance; never log or persist the plaintext token. */
void vr_desktop_grants_reply_clear(vr_desktop_grants_reply *reply);

#endif
