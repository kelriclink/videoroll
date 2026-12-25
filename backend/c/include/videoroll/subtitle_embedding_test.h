#ifndef VIDEOROLL_SUBTITLE_EMBEDDING_TEST_H
#define VIDEOROLL_SUBTITLE_EMBEDDING_TEST_H
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

/* Existing HTTP preflight does not copy credentials or open destinations. */
int vr_subtitle_embedding_test_preflight(const char *body,size_t length,
                                        const atomic_bool *cancelled,char **response,bool *plain);
/* Owned typed extractor DTO for dormant worker diagnostics only. */
typedef struct {
    char *text,*provider,*model,*api_key,*base_url,*model_dir,*device;
    size_t text_length,api_key_length,dimensions;
    double timeout_seconds;
    bool has_dimensions,has_timeout;
} vr_embedding_test_input;
void vr_embedding_test_input_clear(vr_embedding_test_input *);
int vr_embedding_test_parse(const char *body,size_t length,const atomic_bool *cancelled,
                            vr_embedding_test_input *input,char **response,bool *plain);
#endif
