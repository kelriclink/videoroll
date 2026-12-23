#include "videoroll/agent_verification.h"

#include <stdio.h>
#include <string.h>

/* Test executable only, not an API or worker. stdin is model JSON;
 * arguments are already-approved test UUIDs. */
int main(int argc, char **argv) {
    if (argc < 1 || argc > 11) return 2;
    unsigned char allowed[10][16];
    for (int i = 1; i < argc; ++i) {
        if (!vr_agent_uuid_parse(argv[i], strlen(argv[i]), allowed[i - 1])) return 2;
    }
    static char raw[VR_AGENT_VERIFICATION_MAX_BYTES + 1U];
    size_t length = fread(raw, 1, sizeof(raw), stdin);
    if (ferror(stdin)) return 2;
    vr_error error;
    vr_agent_verification decision;
    if (!vr_agent_verification_decision(raw, length, (const unsigned char (*)[16])allowed,
                                        (size_t)(argc - 1), &decision, &error)) {
        puts(error.code == VR_ERROR_UNAVAILABLE ? "parse-error" : error.message);
    } else {
        printf("%s %zu %zu %u\n", vr_agent_verification_accepted(&decision) ? "accepted" : "rejected",
               decision.evidence_count, decision.reason_length,
               decision.should_auto_approve ? 1U : 0U);
    }
    return 0;
}
