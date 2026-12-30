#ifndef VR_APP_WORKER_GROUP_H
#define VR_APP_WORKER_GROUP_H

/* Single-threaded CLI entry only. Pass just the explicit role names, then
 * return its status from main; the supervisor owns process signal state. */
int vr_worker_group_main(int count, char **roles);
int vr_download_local_pool_main(unsigned int count);

#endif
