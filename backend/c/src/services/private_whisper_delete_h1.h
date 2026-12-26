#ifndef VIDEOROLL_PRIVATE_WHISPER_DELETE_H1_H
#define VIDEOROLL_PRIVATE_WHISPER_DELETE_H1_H
#include "videoroll/config.h"
#include "videoroll/model_fs_domain.h"
#include "videoroll/subtitle_model_delete_draft.h"
#include <stdatomic.h>
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
#define vr_private_whisper_delete_h1_run vr_private_embedding_delete_h1_run
#define vr_private_whisper_delete_frame_fixture vr_private_embedding_delete_frame_fixture
#endif
/* Noninstalled, dedicated loopback listener. Actual root-parent seqpacket
 * proof is required before accepting a request. This consumes the listener
 * on valid empty retention destinations and takes the supervisor socket only
 * through domain_receive. Caller keeps opaque retained evidence on any
 * uncertain mutation/release; no automatic replay or ordinary LWS caller. */
int vr_private_whisper_delete_h1_run(int listener,int *supervisor_socket,
    const vr_config *config,const atomic_bool *stop,vr_model_fs_domain **retained_domain,
    vr_model_delete_retained **retained_delete,vr_error *error);
#ifdef VR_PRIVATE_WHISPER_DELETE_FRAME_FIXTURE
/* Test-only pure admission on a private socketpair; 0 means parser-ready,
 * never a deletion or business receipt. */
int vr_private_whisper_delete_frame_fixture(const char *wire,size_t length,
    const char *token,char name[65]);
#endif
#endif
