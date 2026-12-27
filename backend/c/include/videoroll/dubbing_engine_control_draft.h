#ifndef VIDEOROLL_DUBBING_ENGINE_CONTROL_DRAFT_H
#define VIDEOROLL_DUBBING_ENGINE_CONTROL_DRAFT_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
/* Source-only staged engine-control adapter. No HTTP dispatcher may call
 * this until the raw ingress, operator runtime trust, process identity and
 * isolated full-contract gates have been independently qualified.
 * Hard-false authority before environment/FS/DB/process (default 501);
 * Index-Echo and native YouDub orchestration; resident process operator
 * remains absent and separately hard-held. */
unsigned int vr_dubbing_engine_control_draft(const vr_config *,vr_db_pool *,
        const char *body,size_t length,const atomic_bool *cancel,char **response,bool *plain_error);
/* Authenticated HTTP adapter may call only this pure, bounded pre-effect
 * contract. No runtime, database, process or operator authority. */
unsigned int vr_dubbing_engine_control_preflight(const char *body,size_t length,
        const atomic_bool *cancel,char **response,bool *plain_error);
#endif
