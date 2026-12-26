#ifndef VR_PRIVATE_WHISPER_DOWNLOAD_H1_H
#define VR_PRIVATE_WHISPER_DOWNLOAD_H1_H
#include "videoroll/config.h"
#include <stdatomic.h>
/* Optional noninstalled listener for one immutable anonymous snapshot.
 * Domain supervisor socket and exact connection are startup-owned; retained
 * opaque evidence remains held for supervisor recovery, never reused. */
typedef struct vr_private_whisper_download_retained vr_private_whisper_download_retained;
int vr_private_whisper_download_h1_run(int listener,int *supervisor_socket,
    const vr_config *,const atomic_bool *,vr_private_whisper_download_retained **,vr_error *);
#ifdef VR_PRIVATE_WHISPER_DOWNLOAD_FRAME_FIXTURE
/* Parser/typed plan only. 0 is admission, not a download or effect. */
int vr_private_whisper_download_frame_fixture(const char *,size_t,const char *,char name[65]);
#endif
#endif
