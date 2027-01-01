#include "dubbing_engine_control_draft.c"
#include <assert.h>

static void loaded_index_echo_fields(void) {
    assert(!setenv("INTERNAL_API_SECRET", "0123456789abcdef0123456789abcdef", 1));
    assert(!setenv("VIDEOROLL_V2_EGRESS_BIND", "127.0.0.1:8020", 1));
    assert(!setenv("SAU_EXECUTABLE", "/fixture/sau", 1));
    assert(!unsetenv("VIDEOROLL_V2_HTTP_SOCKET"));
    vr_config config;
    vr_error error;
    assert(vr_config_load_egress(&config, &error));
    assert(!strcmp(config.index_echo_2b_model_dir, vr_config_index_echo_2b_model_dir()));
    assert(!strcmp(config.index_echo_9b_model_dir, vr_config_index_echo_9b_model_dir()));
    assert(!strcmp(config.index_echo_service_unit, vr_config_index_echo_service_unit()));
}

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
    } else if (!strcmp(argv[1], "export-2b")) {
        assert(export_installed(MODEL_2B) == expected);
    } else if (!strcmp(argv[1], "export-9b")) {
        assert(export_installed(MODEL_9B) == expected);
    } else if (!strcmp(argv[1], "export-invalid")) {
        assert(!export_installed(MODEL_INVALID));
    } else if (!strcmp(argv[1], "defaults")) {
        assert(!strcmp(vr_config_systemctl_path(), "/usr/bin/systemctl"));
        assert(!strcmp(vr_config_nvidia_smi_path(), "/usr/bin/nvidia-smi"));
        assert(!strcmp(vr_config_embedding_model_root(), "/models/embeddings"));
        assert(!strcmp(vr_config_index_echo_2b_model_dir(), "/4t/ai-models/Index-Echo-S2ST-2B"));
        assert(!strcmp(vr_config_index_echo_9b_model_dir(), "/4t/ai-models/Index-Echo-S2ST-9B"));
        assert(!strcmp(vr_config_index_echo_service_unit(), "videoroll-index-echo.service"));
        loaded_index_echo_fields();
    } else if (!strcmp(argv[1], "configured")) {
        assert(!strcmp(vr_config_index_echo_2b_model_dir(), getenv("INDEX_ECHO_2B_MODEL_DIR")));
        assert(!strcmp(vr_config_index_echo_9b_model_dir(), getenv("INDEX_ECHO_9B_MODEL_DIR")));
        assert(!strcmp(vr_config_index_echo_service_unit(), getenv("INDEX_ECHO_SERVICE_UNIT")));
        loaded_index_echo_fields();
    } else assert(false);
    return 0;
}
