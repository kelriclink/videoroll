#ifndef VIDEOROLL_SUBTITLE_ASR_TEST_H
#define VIDEOROLL_SUBTITLE_ASR_TEST_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
typedef enum {VR_ASR_TEST_EXTERNAL,VR_ASR_TEST_GROQ,VR_ASR_TEST_CLOUDFLARE} vr_asr_test_kind;
/* Pure request preflight only. No DB/settings/credentials/transport/audio.
 * Return owned response; plain indicates framework parse-style error. */
int vr_subtitle_asr_test_preflight(vr_asr_test_kind kind,const char *body,size_t length,
                                  const atomic_bool *cancelled,char **response,bool *plain);
/* Source worker admission: only recognized ordinary typed request gets
 * qualified=true; existing 501 holds remain distinguishable. No transport. */
int vr_subtitle_asr_test_qualify(vr_asr_test_kind kind,const char *body,size_t length,
    const atomic_bool *cancelled,char **response,bool *plain,bool *qualified);
#endif
