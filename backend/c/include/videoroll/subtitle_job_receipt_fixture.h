#ifndef VR_SUBTITLE_JOB_RECEIPT_FIXTURE_H
#define VR_SUBTITLE_JOB_RECEIPT_FIXTURE_H
#include <stdbool.h>
#include <stdint.h>
#include <yyjson.h>
/* Closed fixture vocabulary; never receives actual job ID, DB row or state. */
typedef struct {
    uint64_t mode,state;
    bool present,id_decodes,state_decodes;
} vr_subtitle_job_receipt_fixture_input;
bool vr_subtitle_job_receipt_fixture(const vr_subtitle_job_receipt_fixture_input *in,
                                     yyjson_mut_doc **out);
#endif
