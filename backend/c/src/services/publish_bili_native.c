#include "videoroll/publish_bili_native.h"

#if defined(VR_TEST_ONLY_PUBLISH_BILI_NATIVE) && VR_TEST_ONLY_PUBLISH_BILI_NATIVE == 1
/* This symbol does not exist in the ordinary bridge object. Its isolated
 * test link includes a mandatory, non-networking wire fixture. */
extern vr_bili_worker_bridge_result vr_bili_worker_wire_bridge_fixture(vr_db_pool *,
    const vr_config *, const char *, const vr_bili_worker_item *,
    const vr_bili_worker_wire_prerequisites *, const atomic_bool *, vr_error *);
#endif

vr_bili_worker_bridge_result vr_publish_bili_native_execute(vr_db_pool *db,
    const vr_config *config, const char *marker, const vr_bili_worker_item *item,
    const vr_bili_worker_wire_prerequisites *prerequisites,
    const atomic_bool *cancel, vr_error *error){
#if defined(VR_TEST_ONLY_PUBLISH_BILI_NATIVE) && VR_TEST_ONLY_PUBLISH_BILI_NATIVE == 1
    return vr_bili_worker_wire_bridge_fixture(db,config,marker,item,prerequisites,cancel,error);
#else
    return vr_bili_worker_wire_bridge_draft(db,config,marker,item,prerequisites,cancel,error);
#endif
}
