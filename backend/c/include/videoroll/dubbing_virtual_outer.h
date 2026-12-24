#ifndef VIDEOROLL_DUBBING_VIRTUAL_OUTER_H
#define VIDEOROLL_DUBBING_VIRTUAL_OUTER_H
#include <stdbool.h>
#include <stdint.h>

/* Synthetic non-Echo outer receipt only. All flags are fictional marker
 * outcomes, never an actual runtime, config, lock, process, provider,
 * model, DB, admission, service control, audio, GPU or network operation. */
typedef enum {VR_DVO_ABSENT,VR_DVO_FALSE,VR_DVO_TRUE,VR_DVO_NONBOOL} vr_dvo_marker;
typedef enum {VR_DVO_LOCK_OK,VR_DVO_LOCK_IO,VR_DVO_LOCK_JOIN,VR_DVO_LOCK_INVALID} vr_dvo_lock;
typedef enum {VR_DVO_START_ERROR,VR_DVO_START_REUSED,VR_DVO_START_NEW} vr_dvo_start;

typedef struct {
    bool enabled,restart,model_marker,original_object,ready,active_ok;
    bool stop_ok,persist_ok,compensate_ok,status_ok;
    vr_dvo_marker requested,prior;
    vr_dvo_lock lock;
    vr_dvo_start start;
    uint64_t python_count,rust_count;
} vr_dvo_input;

typedef struct {
    unsigned attempts; /* lock1/count2/start4/stop8/write16/compensate32/drop64/status128 */
    bool has_requested,requested,has_active;
    uint64_t active_count;
    bool persisted,preserved_marker,persisted_enabled,persisted_resident;
    unsigned status;
    const char *detail; /* fixed fictional public error, NULL on success */
} vr_dvo_result;

/* Pure marker receipt; status200 is theoretical source outcome only. */
bool vr_dubbing_virtual_outer(const vr_dvo_input *,vr_dvo_result *);
#endif
