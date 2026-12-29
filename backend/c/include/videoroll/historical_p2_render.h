#ifndef VIDEOROLL_HISTORICAL_P2_RENDER_H
#define VIDEOROLL_HISTORICAL_P2_RENDER_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <signal.h>

bool vr_historical_p2_enqueue(vr_db_pool *database, const char *execution_id,
                              const char *reason, vr_error *error);
bool vr_historical_p2_render_tick(vr_db_pool *database, const char *storage_root,
                                  const char *ffmpeg_binary,
                                  const char *ffprobe_binary,
                                  bool *processed, vr_error *error);

/* Same durable lane as the one-shot tick; stop is set by the CLI signal handler. */
bool vr_historical_p2_render_tick_resident(vr_db_pool *database, const char *storage_root,
                                           const char *ffmpeg_binary, const char *ffprobe_binary,
                                           const volatile sig_atomic_t *stop,
                                           bool *processed, vr_error *error);

#endif
