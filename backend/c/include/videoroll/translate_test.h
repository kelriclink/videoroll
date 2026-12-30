#ifndef VIDEOROLL_TRANSLATE_TEST_H
#define VIDEOROLL_TRANSLATE_TEST_H
#include "videoroll/model_provider.h"
#include "videoroll/error.h"
#include "videoroll/db.h"

/* Translation diagnostic request shaping. No DB access, route,
 * transport or telemetry. Caller supplies synthetic/isolated snapshots. */
typedef struct {
    char *source,*target,*style;
    size_t source_length,target_length,style_length;
} vr_translate_test_input;
typedef struct {
    vr_model_provider provider; /* internal owned secret; never serialize */
    yyjson_mut_doc *body;
    const char *operation,*user_agent; /* static, NULL for generic OpenAI */
    bool index_translate;
} vr_translate_test_plan;
/* 400 syntax/semantic validation, 422 typed extractor rejection, 200 valid. */
char *vr_index_translate_url(const char *raw,vr_error *error);
int vr_translate_test_parse(const char *body,size_t length,vr_translate_test_input *out,vr_error *error);
void vr_translate_test_input_clear(vr_translate_test_input *input);
bool vr_translate_test_prepare(const vr_translate_test_input *input,yyjson_val *settings,yyjson_val *profile,
                               yyjson_val *catalog,const char *index_endpoint,vr_translate_test_plan *out,vr_error *error);
void vr_translate_test_plan_clear(vr_translate_test_plan *plan);
bool vr_translate_test_response(const vr_translate_test_input *input,bool index_translate,yyjson_val *envelope,
                                yyjson_mut_doc **response,vr_error *error);
/* Only a qualified request can proceed to a provider. Other 501s are holds. */
int vr_translate_test_admit(vr_db_pool *,const char *,size_t,const char **,bool *,vr_error *,bool *);
/* Validation-only partial HTTP boundary. Reads only selected nonsecret
 * metadata; never resolves/decodes a key or opens an endpoint. Valid
 * diagnostic requests stop at 501. plain indicates an extractor error. */
int vr_translate_test_validate(vr_db_pool *db,const char *body,size_t length,
                               const char **detail,bool *plain,vr_error *error);
#endif
