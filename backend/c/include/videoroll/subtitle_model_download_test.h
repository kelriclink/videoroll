#ifndef VIDEOROLL_SUBTITLE_MODEL_DOWNLOAD_TEST_H
#define VIDEOROLL_SUBTITLE_MODEL_DOWNLOAD_TEST_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
/* Typed extractor and pre-filesystem snapshot admission only. No path
 * resolution, file, DB, credentials, URL resolution or network. */
int vr_subtitle_model_download_preflight(const char *body,size_t length,
                                        const atomic_bool *cancelled,char **response,bool *plain);
/* Distinguish ordinary typed pre-filesystem ready request from explicit
 * conservative holds. No actual path or operation. */
int vr_subtitle_model_download_qualify(const char *body,size_t length,
    const atomic_bool *cancelled,char **response,bool *plain,bool *qualified);
#endif
