#ifndef VR_LOCAL_EMBEDDING_RECEIPT_H
#define VR_LOCAL_EMBEDDING_RECEIPT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <yyjson.h>
typedef struct {const char *text;size_t len;} vr_embedding_specimen;
typedef struct {
    /* Already-loaded synthetic local settings, never actual settings data. */
    bool load_qualified;
    vr_embedding_specimen provider,model,device;
    double timeout;
    uint64_t dims;
    /* Already-typed synthetic overrides. NULL optional text means absent. */
    vr_embedding_specimen text,override_provider,override_model,override_device;
    bool key_present,base_present,model_dir_present,timeout_present,dims_present;
    double override_timeout;
    uint64_t override_dims;
    /* Synthetic trusted root/model-path/runtime success assumption only. */
    bool prior_local_qualified;
    const yyjson_val *returned_value;
} vr_local_embedding_input;
typedef struct {unsigned status;const char *detail;char *body;} vr_local_embedding_result;
/* Pure synthetic local branch; 200 with owned five-field fixture receipt,
 * 0 conservative hold, other status static original business error. Caller
 * frees body. No real config, key, endpoint, provider, model/path, I/O or HTTP. */
vr_local_embedding_result vr_local_embedding_receipt(const vr_local_embedding_input *);
#endif
