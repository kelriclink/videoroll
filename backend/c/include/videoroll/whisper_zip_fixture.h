#ifndef VIDEOROLL_WHISPER_ZIP_FIXTURE_H
#define VIDEOROLL_WHISPER_ZIP_FIXTURE_H
#include <stdint.h>
#include <stdatomic.h>
/* Dormant fixture-only extraction. The caller owns an isolated private
 * directory fd (0700, marked synthetic-only); fixed input.zip and output
 * extracted names, no external path/real model/HTTP access. A successful
 * result is complete regular output logical bytes, after no-replace rename.
 * No destination is ever removed, even on error.
 */
typedef enum {
    VR_ZIP_OK=0,VR_ZIP_INVALID,VR_ZIP_LIMIT,VR_ZIP_HELD,VR_ZIP_IO,VR_ZIP_CANCELLED,VR_ZIP_EXISTS
} vr_zip_result;
vr_zip_result vr_whisper_zip_fixture_extract(int root_fd,const atomic_bool *cancelled,uint64_t *size);
#endif
