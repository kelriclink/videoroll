#ifndef VR_EXECUTOR_H
#define VR_EXECUTOR_H
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>

typedef enum { VR_EXEC_DB, VR_EXEC_FILE, VR_EXEC_EXTERNAL, VR_EXEC_NETWORK, VR_EXEC_READY, VR_EXEC_COUNT } vr_exec_class;
typedef struct vr_executor vr_executor;
typedef struct vr_exec_ticket vr_exec_ticket;
typedef struct {
    uint64_t completed, rejected, cancelled, wait_us, run_us;
    unsigned admitted;
} vr_exec_stats;

/* Single owner thread submits, cancels and drains. The worker never touches
 * the connection. A ticket expires on delivery. finish runs exactly once on
 * the owner, including after cancellation (then only release owned data).
 * Legacy jobs with NULL finish own their own cancellation and cleanup. */
vr_executor *vr_executor_create(void (*wake)(void *), void *arg);
vr_exec_ticket *vr_executor_submit(vr_executor *, vr_exec_class, void *(*run)(void *),
                                   void *arg, void (*finish)(void *, bool cancelled));
void vr_executor_cancel(vr_exec_ticket *);
/* Executor/PG bridge: borrowed only for the calling worker's read scope. */
void vr_db_bind_read_cancel(const atomic_bool *flag);
void vr_executor_complete(vr_executor *);
vr_exec_stats vr_executor_stats(vr_executor *, vr_exec_class);
/* Before destroying the wake target, then after cancelling its sessions. */
void vr_executor_stop(vr_executor *);
void vr_executor_destroy(vr_executor *);
#endif
