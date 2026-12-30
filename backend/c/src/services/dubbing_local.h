#ifndef VR_DUBBING_LOCAL_H
#define VR_DUBBING_LOCAL_H

#include "dubbing_private.h"

/* A claimed local_render_ready continuation with a verified durable source
 * pin and completed audio-only bridge status. Never invokes inference. */
bool vr_dub_local(vr_dubbing *d,yyjson_val *result,vr_error *error);

/* Called after registration and dubbing proof, under the current running
 * lease. Consume the full job result JSON without committing the transaction. */
bool vr_dub_local_finish(vr_dubbing *d,vr_db_transaction *tx,const char *receipt,vr_error *error);

#endif
