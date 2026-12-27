#ifndef VIDEOROLL_MODEL_FS_DOMAIN_H
#define VIDEOROLL_MODEL_FS_DOMAIN_H
#include "videoroll/model_fs_owner.h"
/* Private same-host startup protocol. The root supervisor is a trusted
 * deployment principal, never an HTTP/request peer. It provisions a
 * dedicated UID, private mount namespace and exclusive all-model-user
 * domain, opens these exact descriptors, and sends one offer from the
 * inherited unnamed AF_UNIX SOCK_SEQPACKET socket. No self-asserted
 * "verified" boolean or unqualified current shared-root registration. */
#define VR_MODEL_DOMAIN_MAGIC "VRMDOM1"
#define VR_MODEL_DOMAIN_ROOT_MAX 4096U
#define VR_MODEL_DOMAIN_RIGHTS 6U
typedef enum {
    VR_MODEL_DOMAIN_WHISPER=1,VR_MODEL_DOMAIN_EMBEDDING=2
} vr_model_domain_kind;
enum {
    VR_MODEL_DOMAIN_ANCHOR=0,VR_MODEL_DOMAIN_ROOT,VR_MODEL_DOMAIN_LOCK,
    VR_MODEL_DOMAIN_SUPERVISOR_MOUNT_NS,VR_MODEL_DOMAIN_CHILD_MOUNT_NS,
    VR_MODEL_DOMAIN_USER_NS
};
/* Native same-host fixed ABI; zero-initialize complete offer before filling.
 * All numeric identities are checked against the received descriptors and
 * the child's actual identity, not treated as authority by themselves.
 * Root bytes must exactly equal the separately selected startup config. */
typedef struct {
    char magic[8];
    uint32_t version,kind,child_pid,supervisor_pid,uid,gid,root_length,reserved;
    uint64_t anchor_dev,anchor_ino,root_dev,root_ino,root_mount,lock_dev,lock_ino;
    char root[VR_MODEL_DOMAIN_ROOT_MAX+1U];
    uint8_t reserved_tail[7];
} vr_model_domain_offer;
typedef struct vr_model_fs_domain vr_model_fs_domain;
/* Enabled private implementation validates output and allocates an evidence
 * holder before taking ownership of *socket_fd. Once consumed it sets
 * the caller descriptor to -1 even on failure; an uncertain close retains
 * a poisoned *out, never retries numeric fd. Default stub leaves descriptor
 * untouched. Requires
 * actual root parent peer + root message credentials, live parent pidfd,
 * exact ordered descriptor transfer, dedicated nonroot child identity,
 * namespace/capability constraints and exact immutable configured path.
 * No creation, mutation, download, lock provisioning or production gate. */
vr_model_fs_result vr_model_fs_domain_receive(int *socket_fd,vr_model_domain_kind,
    const char *configured_root,int64_t deadline,const atomic_bool *,vr_model_fs_domain **);
vr_model_fs_result vr_model_fs_domain_verify(vr_model_fs_domain *);
vr_model_fs_result vr_model_fs_domain_reader_acquire(vr_model_fs_domain *,const char *model_name,
    int64_t deadline,const atomic_bool *,vr_model_fs_reader **);
/* Owner excludes new calls, confirms all managed children and operations
 * stopped/reaped before close. This never unlocks an active reader's
 * independent OFD. Uncertain domain must be retained, not reused. */
vr_model_fs_result vr_model_fs_domain_close(vr_model_fs_domain **);
#endif
