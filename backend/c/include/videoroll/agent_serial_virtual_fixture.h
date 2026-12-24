#ifndef VR_AGENT_SERIAL_VIRTUAL_FIXTURE_H
#define VR_AGENT_SERIAL_VIRTUAL_FIXTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT 256U
#define VR_AGENT_SERIAL_VIRTUAL_ENCODED_LIMIT (4U*1024U*1024U)

typedef enum {VR_SERIAL_ACTION_OTHER,VR_SERIAL_ACTION_FINISH,VR_SERIAL_ACTION_KNOWLEDGE,VR_SERIAL_ACTION_WEB} vr_serial_virtual_action;
typedef enum {VR_SERIAL_ROLE_OTHER,VR_SERIAL_ROLE_ASSISTANT,VR_SERIAL_ROLE_USER} vr_serial_virtual_role;
typedef enum {VR_SERIAL_RESERVE_MODEL,VR_SERIAL_RESERVE_KNOWLEDGE,VR_SERIAL_RESERVE_WEB,VR_SERIAL_RESERVE_WIKI,VR_SERIAL_RESERVE_PAGE} vr_serial_virtual_kind;
typedef enum {VR_SERIAL_VIRTUAL_OK,VR_SERIAL_VIRTUAL_INVALID,VR_SERIAL_VIRTUAL_SIZE,
    VR_SERIAL_VIRTUAL_UNSUPPORTED,VR_SERIAL_VIRTUAL_BUDGET,VR_SERIAL_VIRTUAL_HELD} vr_serial_virtual_status;
typedef struct {size_t max_steps,max_web;bool gate;} vr_serial_virtual_limits;
typedef struct {uint64_t model,knowledge,web;} vr_serial_virtual_counts;
typedef struct {uint64_t index;vr_serial_virtual_action action;} vr_serial_virtual_step;
typedef struct {
    uint32_t revision;
    vr_serial_virtual_counts calls;
    bool gate_present,pending_present;
    size_t gate_count;
    vr_serial_virtual_action pending_action;
    const vr_serial_virtual_role *roles;
    size_t role_count;
    const vr_serial_virtual_step *steps;
    size_t step_count,knowledge_count,web_count;
} vr_serial_virtual_shape;

/* Dormant virtual bookkeeping over qualified synthetic counts/markers only.
 * Not real checkpoint decoding, encoding, restoration, persistence or a
 * provider/tool invocation. Measured bytes are supplied by the caller from
 * an already-encoded fictional compact JSON value. No serialization parity
 * is claimed. Limits are the original bounded settings n=1..8/web=0..4. */
vr_serial_virtual_status vr_serial_virtual_size(uint64_t measured_bytes);
vr_serial_virtual_status vr_serial_virtual_validate(const vr_serial_virtual_limits *,
    const vr_serial_virtual_shape *,uint64_t measured_bytes);

/* Independent of validation, changes exactly one virtual counter on success;
 * unsupported/exhausted/held calls leave all counters unchanged. */
vr_serial_virtual_status vr_serial_virtual_reserve(const vr_serial_virtual_limits *,
    vr_serial_virtual_counts *,vr_serial_virtual_kind);

#endif
