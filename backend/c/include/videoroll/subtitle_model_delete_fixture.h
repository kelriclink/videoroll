#ifndef VIDEOROLL_SUBTITLE_MODEL_DELETE_FIXTURE_H
#define VIDEOROLL_SUBTITLE_MODEL_DELETE_FIXTURE_H
#include <stdbool.h>
/* Read-only, fixture-only admission: private marked root FD and fixed
 * synthetic root names. No config, child content, directory enumeration
 * or deletion capability. Existing directory is only WOULD_REMOVE. */
typedef enum {
    VR_DELETE_ROOT_MODELS,VR_DELETE_ROOT_MISSING,VR_DELETE_ROOT_FILE,
    VR_DELETE_ROOT_ALIAS,VR_DELETE_ROOT_DANGLING,VR_DELETE_ROOT_ABSOLUTE,
    VR_DELETE_ROOT_ESCAPE,VR_DELETE_ROOT_LOOP
} vr_model_delete_fixture_root;
typedef enum {
    VR_DELETE_HELD=0,VR_DELETE_WOULD_REMOVE=1,VR_DELETE_ABSENT_OK=200,
    VR_DELETE_INVALID=400,VR_DELETE_NOT_FOUND=404,VR_DELETE_IO=500
} vr_model_delete_fixture_result;
vr_model_delete_fixture_result vr_model_delete_fixture_inspect(int fixture_fd,
    vr_model_delete_fixture_root root,bool embedding,const char *qualified_ascii_name);
#endif
