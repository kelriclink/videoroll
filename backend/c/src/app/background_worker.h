#ifndef VR_BACKGROUND_WORKER_H
#define VR_BACKGROUND_WORKER_H
#include <stdbool.h>
int vr_background_worker_main(bool outbox);
int vr_publish_batch_settle_main(const char *task_id, const char *batch_id);
#endif
