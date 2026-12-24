#ifndef VR_SUBTITLE_INTEL_PROJECTION_H
#define VR_SUBTITLE_INTEL_PROJECTION_H
#include <stdbool.h>
#include <yyjson.h>

typedef enum {
    VR_INTEL_UNCONFIGURED,
    VR_INTEL_INVOKE_SUCCESS,
    VR_INTEL_INVOKE_ERROR
} vr_intel_invoke_outcome;

typedef struct {
    bool node_exists, sys_exists;
    /* Already selected effective render string and synthetic metadata.
     * NULL metadata is absent; empty text is distinct from absent. */
    const char *render, *vendor, *pci_id, *pci_slot, *driver;
    vr_intel_invoke_outcome outcome;
    /* Borrowed already-returned, normalized JSON Value; may be null.
     * Not an IPC envelope. No provider calls in this component. */
    const yyjson_val *result;
} vr_intel_projection_input;

/* Synthetic pure complete DTO; allocated body on success, NULL on refusal.
 * No host checks, environment, executable, IPC, DB, routes or network. */
bool vr_subtitle_intel_project(const vr_intel_projection_input *,char **body);
#endif
