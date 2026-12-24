#ifndef VIDEOROLL_UPLOAD_TERMINAL_FIXTURE_H
#define VIDEOROLL_UPLOAD_TERMINAL_FIXTURE_H

#include "videoroll/whisper_upload_wire.h"

/* Fixed virtual admission/stream scenarios, never actual multipart or files. */
typedef enum {
    VR_UT_OK, VR_UT_INVALID_NAME, VR_UT_DISABLED, VR_UT_FIELD_ERROR,
    VR_UT_NO_FIELD, VR_UT_WRONG_FIELD, VR_UT_NOT_ZIP, VR_UT_ROOT_ERROR,
    VR_UT_PROBE_ERROR, VR_UT_EXISTS, VR_UT_OPEN_ERROR, VR_UT_CHUNK_ERROR,
    VR_UT_SIZE_LIMIT, VR_UT_SIZE_OVERFLOW, VR_UT_WRITE_ERROR, VR_UT_FLUSH_ERROR,
    VR_UT_SYNC_ERROR, VR_UT_NO_CHUNKS, VR_UT_MAX_WIRE
} vr_ut_wire_case;

typedef enum {
    VR_UT_EXTRACT_OK, VR_UT_EXTRACT_EXISTS, VR_UT_EXTRACT_INVALID,
    VR_UT_EXTRACT_ENTRY_LIMIT, VR_UT_EXTRACT_EXPECTED_LIMIT,
    VR_UT_EXTRACT_ACTUAL_LIMIT, VR_UT_EXTRACT_IO, VR_UT_JOIN_ERROR
} vr_ut_extract_case;

typedef struct {
    vr_ut_wire_case wire;
    vr_ut_extract_case extraction;
    uint64_t size_marker; /* qualified successful receipt size only */
    bool cleanup_ok; /* ignored result of hypothetical temporary cleanup */
} vr_ut_input;

typedef struct {
    vr_upload_wire_result wire;
    unsigned terminal_attempts; /* 1 virtual blocking outcome, 2 virtual temp cleanup */
    unsigned status;
    const char *detail; /* fixed public error, NULL on synthetic success */
    const char *path_marker;
    uint64_t size_marker;
} vr_ut_result;

/* Pure synthetic receipt, no actual model, path, ZIP, thread, deletion,
 * cleanup or I/O. True only for qualified marker outcomes. */
bool vr_upload_terminal_fixture(const vr_ut_input *input, vr_ut_result *out);
#endif
