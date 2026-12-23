#ifndef VIDEOROLL_EGRESS_POLICY_H
#define VIDEOROLL_EGRESS_POLICY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#define VR_EGRESS_BODY_LIMIT 32768U
#define VR_EGRESS_URL_LIMIT 4096U
#define VR_EGRESS_HOST_LIMIT 253U
#define VR_EGRESS_HEADER_LIMIT 16U
#define VR_EGRESS_ADDRESS_LIMIT 64U

/* Pure, OFFLINE policy stage. No lookup, socket, HTTP client, or authorization
 * token. A successful parsed candidate is NOT cleared for network use.
 * This target is built only for tests; /fetch remains unimplemented. */
typedef struct {
    char canonical_url[VR_EGRESS_URL_LIMIT+1U];
    char host[VR_EGRESS_HOST_LIMIT+1U]; /* no IPv6 brackets */
    uint16_t port;
    bool https;
    bool literal;
    struct sockaddr_storage address; /* valid only when literal */
} vr_egress_target;

typedef struct {
    char name[64U];
    char value[4097U];
} vr_egress_header;

typedef struct {
    vr_egress_target target;
    double timeout_seconds;
    uint32_t max_bytes;
    uint8_t redirects;
    size_t headers_count;
    vr_egress_header headers[VR_EGRESS_HEADER_LIMIT];
} vr_egress_request;

typedef struct {
    unsigned int status; /* 403 destination/header, 413 body, 422 JSON/limits */
    const char *detail;   /* static message; never echoes input or secrets */
} vr_egress_rejection;

/* Strict parse, no DNS. Success only admits a syntactic candidate. */
bool vr_egress_target_candidate(const char *,size_t,vr_egress_target *,vr_egress_rejection *);
bool vr_egress_request_candidate(const char *,size_t,vr_egress_request *,vr_egress_rejection *);
/* Address policy only. Inputs supplied by an isolated resolver in future.
 * Reject empty, excessive, malformed, scoped, mixed-private and mismatched
 * literal answers. Preserve first resolver preference on success. */
bool vr_egress_public_address(const struct sockaddr_storage *);
bool vr_egress_validate_answers(const vr_egress_target *,
                                const struct sockaddr_storage *,size_t,
                                struct sockaddr_storage *,
                                vr_egress_rejection *);
#endif
