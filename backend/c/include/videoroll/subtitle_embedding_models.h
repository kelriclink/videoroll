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
/* B190 distinct owner-bound inspection. No registered owner constructor,
 * no arbitrary caller path authority. Never creates root, lock or model.
 * Retained inspection ownership is private, never a response DTO. */
typedef enum {VR_INVENTORY_EMBEDDING_GET,VR_INVENTORY_EMBEDDING_POST,VR_INVENTORY_WHISPER_GET} vr_inventory_kind;
typedef struct vr_inventory_owner vr_inventory_owner;
typedef struct vr_inventory_retained vr_inventory_retained;
typedef struct {unsigned status;bool plain,ownership_uncertain;char *body;vr_inventory_retained *retained;} vr_inventory_result;
bool vr_inventory_owner_ready(const vr_inventory_owner *,vr_inventory_kind,vr_db_pool *,pthread_mutex_t *);
void vr_model_inventory_execute(vr_inventory_kind,vr_db_pool *,pthread_mutex_t *,const vr_inventory_owner *,
    const char *body,size_t length,int64_t deadline,const atomic_bool *,vr_inventory_result *);
#endif
