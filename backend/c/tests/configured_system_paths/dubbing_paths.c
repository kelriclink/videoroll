#include "dubbing_engine_control_draft.c"
#include <assert.h>

int main(int argc, char **argv) {
    assert(argc == 3);
    bool expected = !strcmp(argv[2], "true");
    atomic_bool cancel = ATOMIC_VAR_INIT(getenv("VR_TEST_CANCEL") != NULL);
    if (!strcmp(argv[1], "start") || !strcmp(argv[1], "stop")) {
        assert(service_verb(!strcmp(argv[1], "start"), &cancel) == expected);
    } else if (!strcmp(argv[1], "gpu")) {
        int64_t mib = -1;
        assert(yd_gpu_probe(&mib, &cancel) == expected);
        if (expected) assert(mib == 32768);
    } else if (!strcmp(argv[1], "defaults")) {
        assert(!strcmp(vr_config_systemctl_path(), "/usr/bin/systemctl"));
        assert(!strcmp(vr_config_nvidia_smi_path(), "/usr/bin/nvidia-smi"));
        assert(!strcmp(vr_config_embedding_model_root(), "/models/embeddings"));
    } else assert(false);
    return 0;
}
