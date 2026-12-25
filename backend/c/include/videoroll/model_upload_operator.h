#ifndef VIDEOROLL_MODEL_UPLOAD_OPERATOR_H
#define VIDEOROLL_MODEL_UPLOAD_OPERATOR_H
#include "videoroll/model_fs_owner.h"
typedef struct {
    const char *approved_whisper_root;
    vr_model_fs_root_proof root;
    bool operator_qualified,config_generation_qualified;
} vr_upload_operator_input;
typedef enum {
    VR_UPLOAD_OP_OK,VR_UPLOAD_OP_EXISTS,VR_UPLOAD_OP_INVALID,VR_UPLOAD_OP_LIMIT,
    VR_UPLOAD_OP_CANCELLED,VR_UPLOAD_OP_IO,VR_UPLOAD_OP_HELD,VR_UPLOAD_OP_UNCERTAIN
} vr_upload_op_result;
typedef struct vr_model_upload_operator vr_model_upload_operator;
typedef struct {
    char path[4097];size_t path_len;uint64_t bytes;bool committed;
} vr_upload_operator_receipt;
/* Trusted caller only, private registered authority deliberately absent.
 * On unknown keep opaque operator even if no live token, poison domain. */
vr_upload_op_result vr_upload_operator_reserve(const vr_upload_operator_input *,const char *name,
    int64_t deadline,const atomic_bool *,vr_model_upload_operator **);
vr_upload_op_result vr_upload_operator_append(vr_model_upload_operator *,const unsigned char *,size_t);
vr_upload_op_result vr_upload_operator_seal(vr_model_upload_operator *,uint64_t bytes);
/* Caller zero-initializes receipt and never overwrites committed evidence. */
vr_upload_op_result vr_upload_operator_extract(vr_model_upload_operator *,vr_upload_operator_receipt *);
/* Known abort or already confirmed released transaction; consumes only
 * true. Retention only poisons/detaches, no syscall or retry. */
bool vr_upload_operator_dispose(vr_model_upload_operator **);
void vr_upload_operator_retain(vr_model_upload_operator *);
#endif
