#ifndef VIDEOROLL_MODEL_TRANSLATION_H
#define VIDEOROLL_MODEL_TRANSLATION_H
#include "videoroll/model_client.h"
#include "videoroll/model_provider.h"

/* One original translation_chat call, up to two network attempts. Dormant,
 * numeric loopback only through model_client. Caller owns the lease/cancel
 * policy and must drive this state machine on one thread, off HTTP reactor
 * if the optional per-attempt callback writes to DB. Callback must not
 * re-enter/free the operation; result is borrowed only during the callback.
 * Exactly once per observed completed network attempt (not pending/cancel/
 * local setup); a failed telemetry callback cannot change the model result. */
typedef struct vr_model_translation vr_model_translation;
typedef void (*vr_model_attempt_observer)(void *opaque,const vr_model_result *result);
bool vr_model_translation_start(const vr_model_provider *provider,const char *payload,size_t payload_length,
                                size_t max_response,vr_model_attempt_observer observer,void *opaque,
                                vr_model_translation **out,vr_error *error);
bool vr_model_translation_poll(vr_model_translation *operation,unsigned wait_ms,vr_error *error);
const vr_model_result *vr_model_translation_result(const vr_model_translation *operation);
bool vr_model_translation_fallback_pending(const vr_model_translation *operation);
unsigned vr_model_translation_attempts(const vr_model_translation *operation);
void vr_model_translation_cancel(vr_model_translation *operation);
void vr_model_translation_free(vr_model_translation *operation);

/* Outer batch retry decision, independent of inner thinking fallback.
 * attempt is zero-based. malformed_single must only represent parser/mapping
 * failure after successful envelope and existing content, one-row batch.
 * Caller owns delays, lease/cancel, subdivision and parsing, not this helper. */
bool vr_model_translation_retry_delay(unsigned configured_attempts,unsigned attempt,
                                      const vr_model_result *result,bool malformed_single,
                                      uint64_t *delay_ms);
#endif
