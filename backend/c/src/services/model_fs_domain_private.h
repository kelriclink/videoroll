#ifndef VR_MODEL_FS_DOMAIN_PRIVATE_H
#define VR_MODEL_FS_DOMAIN_PRIVATE_H
#include "videoroll/model_fs_domain.h"
/* Internal managed Whisper mutator boundary. Never export the root proof,
 * arbitrary SQL/path or caller-supplied verification flags. Root output
 * is borrowed immutable domain storage, initially NULL. Checks real
 * supervisor/domain, exact startup-selected current environment root and
 * actual V1 write gate. No authority for dynamic embedding config. */
vr_model_fs_result vr_model_fs_domain_whisper_root(vr_model_fs_domain *,const char **root);
/* A selected validated model name acquires the exact existing EX OFD and
 * rechecks orphan absence under that same lock. Initial owner/root NULL.
 * On uncertainty retain owner, poison domain; never retry. Specific
 * delete/snapshot adapters retain separate operation/config/transport
 * authority; this does not authorize generic arbitrary mutations. */
vr_model_fs_result vr_model_fs_domain_whisper_writer_acquire(vr_model_fs_domain *,
    const char *model_name,int64_t deadline,const atomic_bool *,
    vr_model_fs_owner **out,const char **root);
/* Embedding operation has a separately acquired settings snapshot; expected
 * is the actual approved selected root, never a request-supplied path.
 * Internal only, explicit embedding domain kind and write gate. */
vr_model_fs_result vr_model_fs_domain_embedding_root(vr_model_fs_domain *,const char *expected,const char **root);
vr_model_fs_result vr_model_fs_domain_embedding_writer_acquire(vr_model_fs_domain *,const char *expected,
    const char *model_name,int64_t deadline,const atomic_bool *,vr_model_fs_owner **out,const char **root);
void vr_model_fs_domain_retain_uncertain(vr_model_fs_domain *);
#endif
