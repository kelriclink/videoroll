#ifndef VIDEOROLL_SUBTITLE_MODEL_PROXY_TEST_H
#define VIDEOROLL_SUBTITLE_MODEL_PROXY_TEST_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
/* Typed request rejection only, before URL/proxy semantics. No credential
 * decode, configuration/DB access, client, I/O, or input value echo.
 * Returns an owned generic/plain error or explicit unsupported response. */
int vr_subtitle_model_proxy_test_preflight(const char *body,size_t length,
    const atomic_bool *cancelled,char **response,bool *plain);
/* Internal validated typed shape bit, not HTTP success. Only normal
 * object/2-element sequence sets qualified; existing conservative holds
 * remain false. */
int vr_subtitle_model_proxy_test_qualify(const char *body,size_t length,
    const atomic_bool *cancelled,char **response,bool *plain,bool *qualified);
#endif
