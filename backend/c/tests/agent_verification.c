#include "videoroll/agent_verification.h"

#include <stdio.h>
#include <string.h>

/* Test executable only, not an API or worker. argv[1] is the model's JSON
 * reply; remaining arguments are the already-approved test UUIDs. */
int main(int argc, char **argv) {
    if (argc < 2 || argc > 12) return 2;
    unsigned char allowed[10][16];
    for (int i = 2; i < argc; ++i) {
        if (!vr_agent_uuid_parse(argv[i], strlen(argv[i]), allowed[i - 2])) return 2;
    }
    vr_json_document *raw = NULL;
    vr_error error;
    if (!vr_json_parse(argv[1], strlen(argv[1]), 256U * 1024U, &raw, &error)) {
        puts("parse-error");
        return 0;
    }
    vr_agent_verification decision;
    if (!vr_agent_verification_decision(raw, (const unsigned char (*)[16])allowed,
                                        (size_t)(argc - 2), &decision, &error)) {
        puts(error.message);
    } else {
        printf("%s %zu %zu %u\n", vr_agent_verification_accepted(&decision) ? "accepted" : "rejected",
               decision.evidence_count, decision.reason_length,
               decision.should_auto_approve ? 1U : 0U);
    }
    vr_json_document_free(raw);
    return 0;
}
