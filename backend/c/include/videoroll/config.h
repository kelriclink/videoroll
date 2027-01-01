#ifndef VIDEOROLL_CONFIG_H
#define VIDEOROLL_CONFIG_H

#include "videoroll/error.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VR_CONFIG_HOST_CAPACITY 46U
#define VR_CONFIG_NORMALIZED_DSN_CAPACITY 8192U
#define VR_CONFIG_COOKIE_PATH_CAPACITY 4096U
#define VR_CONFIG_EXECUTABLE_PATH_CAPACITY 4096U

typedef struct {
    const char *database_url;
    const char *storage_root;
    const char *internal_token;
    const char *legacy_internal_secret;
    const char *bootstrap_secret;
    const char *worker_gateway;
    const char *download_binary;
    const char *youtube_proxy;
    const char *youtube_cookie_file;
    const char *ffmpeg_binary;
    const char *ffprobe_binary;
    const char *asr_endpoint;
    const char *asr_api_key;
    const char *asr_model;
    const char *youdub_python;
    const char *youdub_bridge;
    const char *youdub_runtime;
    const char *legacy_orchestrator_url;
    const char *social_publisher_url;
    const char *social_storage_root;
    const char *native_bilibili_cookie;
    const char *native_bilibili_csrf;
    const char *native_bilibili_api_base;
    const char *embedding_endpoint;
    const char *embedding_model;
    const char *embedding_api_key;
    const char *compat_orchestrator_url;
    const char *playout_root;
    const char *trusted_proxy_cidrs;
    const char *trusted_proxy_hosts;
    const char *sau_runtime_dir;
    const char *sau_cookies_dir;
    const char *sau_executable;
    const char *systemctl_path;
    const char *nvidia_smi_path;
    const char *embedding_model_root;
    const char *index_echo_2b_model_dir;
    const char *index_echo_9b_model_dir;
    const char *index_echo_service_unit;
    char bind_host[VR_CONFIG_HOST_CAPACITY];
    uint16_t bind_port;
    uint32_t worker_count;
    uint32_t worker_poll_seconds;
    uint32_t job_lease_seconds;
    uint64_t cleanup_grace_seconds;
    bool secure_cookies;
    bool legacy_publish_allowed;
    bool native_bilibili_allowed;
    bool social_publish_allowed;
    bool sau_login_cancel_allowed;
    bool sau_external_checker;
    bool sau_external_publisher;
    bool sau_external_login;
    bool sau_native_import;
    const char *sau_login_browser_url;
    bool native_bilibili_subtitles;
    bool source_scanner_enabled;
    bool remote_renderer_enabled;
    bool compat_writes_allowed;
    /* Optional exclusive filesystem listener; role TCP bind must be absent. */
    const char *http_socket_path;
    /* Only the desktop authorizer uses the configured local proxy UID. */
    uint32_t desktop_proxy_uid;
    /* Zero disables both qualified SAU account DELETE routes. */
    uint32_t sau_account_delete_proxy_uid;
    /* Optional API -> SAU DELETE hop. Never falls back to TCP on failure. */
    const char *sau_delete_upstream_socket;
    /* Backing storage for database_url when translating a legacy URI scheme. */
    char normalized_database_url[VR_CONFIG_NORMALIZED_DSN_CAPACITY];
    /* Backing storage when YOUTUBE_COOKIE_FILE has trailing whitespace. */
    char normalized_youtube_cookie_file[VR_CONFIG_COOKIE_PATH_CAPACITY];
    /* Backing storage for explicit or runtime-derived SAU_EXECUTABLE. */
    char resolved_sau_executable[VR_CONFIG_EXECUTABLE_PATH_CAPACITY];
} vr_config;

/* Environment strings are borrowed and must not be changed after load.
 * For a shallow copy, the originally loaded config must remain alive. */
bool vr_config_load(vr_config *config, vr_error *error);
/* Lightweight path accessors: no database, service token or filesystem access.
 * Unset/empty values use deployment-compatible defaults. Returned strings are
 * borrowed, so the environment must not change while callers use them. */
const char *vr_config_sau_runtime_dir(void);
const char *vr_config_sau_cookies_dir(void);
const char *vr_config_systemctl_path(void);
const char *vr_config_nvidia_smi_path(void);
const char *vr_config_embedding_model_root(void);
const char *vr_config_index_echo_2b_model_dir(void);
const char *vr_config_index_echo_9b_model_dir(void);
const char *vr_config_index_echo_service_unit(void);
/* Copies SAU_EXECUTABLE or derives <SAU_RUNTIME_DIR>/.venv/bin/sau.
 * Reports an error rather than truncating when output_capacity is too small. */
bool vr_config_sau_executable(char *output, size_t output_capacity, vr_error *error);
/* Lexical path validation only; actual owner/permissions checked at HTTP startup. */
bool vr_config_socket_path_valid(const char *path);
/* Standalone egress role has no orchestrator DB/storage/token dependency. */
bool vr_config_load_egress(vr_config *config, vr_error *error);
/* Standalone SAU HTTP admission. Execution belongs to a separately owned worker. */
bool vr_config_load_sau_readonly(vr_config *config, vr_error *error);
/* Standalone noVNC authorization role. Requires a private filesystem socket. */
bool vr_config_load_desktop_authorizer(vr_config *config, vr_error *error);
bool vr_config_validate_internal_service(const vr_config *config, vr_error *error);
bool vr_config_validate_service_bind(const vr_config *config,vr_error *error);
bool vr_config_internal_service_secret(const vr_config *config, char *output,
                                      size_t output_capacity, vr_error *error);

#endif
