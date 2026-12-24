#ifndef VIDEOROLL_SUBTITLE_EMBEDDING_TEST_H
#define VIDEOROLL_SUBTITLE_EMBEDDING_TEST_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
/* Pure typed extractor and text validation only; no config, credential,
 * endpoint, database or provider access. Caller frees owned response. */
int vr_subtitle_embedding_test_preflight(const char *body,size_t length,
                                        const atomic_bool *cancelled,char **response,bool *plain);
#endif
