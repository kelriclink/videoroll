#ifndef VIDEOROLL_APP_DOWNLOAD_WORKER_H
#define VIDEOROLL_APP_DOWNLOAD_WORKER_H

typedef enum { VR_MEDIA_DOWNLOAD, VR_MEDIA_SUBTITLE, VR_MEDIA_RENDER, VR_MEDIA_DUBBING } vr_media_role;

/* Foreground CLI role. Owns process signal dispositions until exit. */
int vr_media_worker_main(vr_media_role worker);

#endif
