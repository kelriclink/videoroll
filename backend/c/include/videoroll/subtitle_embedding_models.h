#ifndef VIDEOROLL_SUBTITLE_EMBEDDING_MODELS_H
#define VIDEOROLL_SUBTITLE_EMBEDDING_MODELS_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <pthread.h>
/* Pure selection: 200 + NULL root means the chosen path contains NUL and
 * cannot exist. Otherwise caller frees root. No filesystem access. */
int vr_subtitle_embedding_root_select(const char *configured,size_t configured_len,
                                       const char *supplied,size_t supplied_len,char **root);
/* GET read-only server-configured root; no mkdir or delete. */
int vr_subtitle_embedding_models_read(vr_db_pool *db,pthread_mutex_t *config_lane,
                                       const atomic_bool *cancelled,char **response,vr_error *error);
/* Pure typed ModelDirRequest parser; status 200 returns owned optional
 * string + original length, failures return owned plain error if available. */
int vr_subtitle_embedding_dir_request(const char *body,size_t length,
                                      char **supplied,size_t *supplied_len,
                                      char **response);
/* POST accepts an authenticated user-supplied root like original
 * ModelDirRequest. Input length-aware; no filesystem mutation/load. */
int vr_subtitle_embedding_models_list(vr_db_pool *db,pthread_mutex_t *config_lane,
                                       const char *body,size_t length,const atomic_bool *cancelled,
                                       char **response,vr_error *error);
/* Original Whisper list initializes the operator-configured directory only
 * when missing, filters dot directories, and sorts without case folding. */
int vr_subtitle_whisper_models_read(const atomic_bool *cancelled,char **response,vr_error *error);
#endif
