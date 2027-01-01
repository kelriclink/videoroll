#define _POSIX_C_SOURCE 200809L

#include "videoroll/config.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/un.h>

static const char *env_nonempty(const char *name) {
    const char *value = getenv(name);
    return value != NULL && value[0] != '\0' ? value : NULL;
}

static const char *env_path(const char *name, const char *fallback) {
    const char *value = env_nonempty(name);
    return value ? value : fallback;
}

const char *vr_config_sau_runtime_dir(void) {
    return env_path("SAU_RUNTIME_DIR", "/opt/social-auto-upload-rust");
}

const char *vr_config_sau_cookies_dir(void) {
    return env_path("SAU_COOKIES_DIR", "/opt/social-auto-upload-rust/cookies");
}

const char *vr_config_systemctl_path(void) {
    return env_path("SYSTEMCTL_PATH", "/usr/bin/systemctl");
}

const char *vr_config_nvidia_smi_path(void) {
    return env_path("NVIDIA_SMI_PATH", "/usr/bin/nvidia-smi");
}

const char *vr_config_embedding_model_root(void) {
    return env_path("EMBEDDING_MODEL_ROOT", "/models/embeddings");
}

const char *vr_config_index_echo_2b_model_dir(void) {
    return env_path("INDEX_ECHO_2B_MODEL_DIR", "/4t/ai-models/Index-Echo-S2ST-2B");
}

const char *vr_config_index_echo_9b_model_dir(void) {
    return env_path("INDEX_ECHO_9B_MODEL_DIR", "/4t/ai-models/Index-Echo-S2ST-9B");
}

const char *vr_config_index_echo_service_unit(void) {
    return env_path("INDEX_ECHO_SERVICE_UNIT", "videoroll-index-echo.service");
}

bool vr_config_sau_executable(char *output, size_t output_capacity, vr_error *error) {
    static const char suffix[] = "/.venv/bin/sau";
    if (!output || output_capacity == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "SAU executable output must not be empty");
        return false;
    }
    output[0] = '\0';
    const char *explicit_path = env_nonempty("SAU_EXECUTABLE");
    const char *base = explicit_path ? explicit_path : vr_config_sau_runtime_dir();
    size_t length = strlen(base);
    /* Keep a single separator, including when the configured runtime is '/'. */
    if (!explicit_path) while (length > 0U && base[length - 1U] == '/') --length;
    const size_t suffix_length = explicit_path ? 0U : sizeof(suffix) - 1U;
    if (length >= output_capacity || suffix_length >= output_capacity - length) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "SAU_EXECUTABLE or derived SAU runtime executable path is too long");
        return false;
    }
    memcpy(output, base, length);
    if (suffix_length) memcpy(output + length, suffix, suffix_length);
    output[length + suffix_length] = '\0';
    vr_error_clear(error);
    return true;
}

static bool load_paths(vr_config *config, vr_error *error) {
    config->sau_runtime_dir = vr_config_sau_runtime_dir();
    config->sau_cookies_dir = vr_config_sau_cookies_dir();
    config->systemctl_path = vr_config_systemctl_path();
    config->nvidia_smi_path = vr_config_nvidia_smi_path();
    config->embedding_model_root = vr_config_embedding_model_root();
    config->index_echo_2b_model_dir = vr_config_index_echo_2b_model_dir();
    config->index_echo_9b_model_dir = vr_config_index_echo_9b_model_dir();
    config->index_echo_service_unit = vr_config_index_echo_service_unit();
    if (!vr_config_sau_executable(config->resolved_sau_executable,
                                 sizeof(config->resolved_sau_executable), error)) return false;
    config->sau_executable = config->resolved_sau_executable;
    return true;
}

static bool load_database_url(vr_config *config, vr_error *error) {
    static const char scheme[] = "postgresql://";
    static const char *const aliases[] = {
        "postgresql+psycopg://", "postgresql+psycopg2://",
        "postgresql+asyncpg://",
    };
    const char *raw = env_nonempty("DATABASE_URL");
    if (raw == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION, "DATABASE_URL is required");
        return false;
    }
    for (size_t i = 0U; i < sizeof(aliases) / sizeof(aliases[0]); ++i) {
        const size_t alias_length = strlen(aliases[i]);
        if (strncmp(raw, aliases[i], alias_length) != 0) continue;
        const char *suffix = raw + alias_length;
        const size_t suffix_length = strlen(suffix);
        if (suffix_length > sizeof(config->normalized_database_url) - sizeof(scheme)) {
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "legacy DATABASE_URL is too long; configure a native PostgreSQL DSN");
            return false;
        }
        /* Do not decode or reconstruct the authority, socket path or query. */
        memcpy(config->normalized_database_url, scheme, sizeof(scheme) - 1U);
        memcpy(config->normalized_database_url + sizeof(scheme) - 1U, suffix, suffix_length + 1U);
        raw = config->normalized_database_url;
        break;
    }
    config->database_url = raw;
    return true;
}

/* Rust str::trim uses Unicode White_Space irrespective of the host locale. */
static size_t unicode_space_width(const char *p) {
    const unsigned char *s = (const unsigned char *)p;
    if (s[0] == ' ' || (s[0] >= '\t' && s[0] <= '\r')) return 1U;
    if (s[0] == 0xC2U && (s[1] == 0x85U || s[1] == 0xA0U)) return 2U;
    if (!s[0] || !s[1] || !s[2]) return 0U;
    if ((s[0] == 0xE1U && s[1] == 0x9AU && s[2] == 0x80U) ||
        (s[0] == 0xE2U && s[1] == 0x80U &&
            ((s[2] >= 0x80U && s[2] <= 0x8AU) || s[2] == 0xA8U ||
             s[2] == 0xA9U || s[2] == 0xAFU)) ||
        (s[0] == 0xE2U && s[1] == 0x81U && s[2] == 0x9FU) ||
        (s[0] == 0xE3U && s[1] == 0x80U && s[2] == 0x80U)) return 3U;
    return 0U;
}

static bool load_youtube_cookie_file(vr_config *config, vr_error *error) {
    const char *start = getenv("YOUTUBE_COOKIE_FILE");
    if (!start) return true;
    size_t width;
    while ((width = unicode_space_width(start)) != 0U) start += width;
    if (!*start) return true;
    const char *end = start + strlen(start);
    const char *original_end = end;
    while (end > start) {
        const char *last = end - 1;
        while (last > start && ((unsigned char)*last & 0xC0U) == 0x80U) --last;
        if (unicode_space_width(last) != (size_t)(end - last)) break;
        end = last;
    }
    if (end == original_end) {
        config->youtube_cookie_file = start;
        return true;
    }
    const size_t length = (size_t)(end - start);
    if (length >= sizeof(config->normalized_youtube_cookie_file)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION, "YOUTUBE_COOKIE_FILE path is too long");
        return false;
    }
    memcpy(config->normalized_youtube_cookie_file, start, length);
    config->normalized_youtube_cookie_file[length] = '\0';
    config->youtube_cookie_file = config->normalized_youtube_cookie_file;
    return true;
}

static const char *env_nonempty_trimmed(const char *name) {
    const char *value = getenv(name);
    const char *cursor;
    if (value == NULL) {
        return NULL;
    }
    for (cursor = value; *cursor != '\0'; ++cursor) {
        if (isspace((unsigned char)*cursor) == 0) {
            return value;
        }
    }
    return NULL;
}

static bool env_exact_true(const char *name) {
    const char *value = getenv(name);
    return value != NULL && strcmp(value, "true") == 0;
}

static uint64_t cleanup_grace_seconds(void) {
    const char *raw = getenv("FAILED_TASK_RESOURCE_RETENTION_HOURS");
    char *end = NULL;
    long long hours;
    /* Rust i64::from_str rejects leading whitespace; strtoll skips it. */
    if (raw == NULL || raw[0] == '\0' || isspace((unsigned char)raw[0])) {
        return 48U * 3600U;
    }
    errno = 0;
    hours = strtoll(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0') {
        return 48U * 3600U;
    }
    if (hours < 1) {
        hours = 1;
    } else if (hours > 3650LL * 24LL) {
        hours = 3650LL * 24LL;
    }
    return (uint64_t)hours * 3600U;
}

static bool parse_port(const char *text, uint16_t *port) {
    char *end = NULL;
    unsigned long parsed;
    const char *cursor;

    if (text == NULL || text[0] == '\0') {
        return false;
    }
    for (cursor = text; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9') {
            return false;
        }
    }
    errno = 0;
    parsed = strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || parsed == 0UL || parsed > 65535UL) {
        return false;
    }
    *port = (uint16_t)parsed;
    return true;
}

static bool parse_bind(const char *text, char *host, size_t host_capacity, uint16_t *port) {
    const char *port_text;
    const char *host_start;
    size_t host_length;
    struct in_addr ipv4;
    struct in6_addr ipv6;

    if (text == NULL || text[0] == '\0') {
        return false;
    }

    if (text[0] == '[') {
        const char *close = strchr(text, ']');
        if (close == NULL || close[1] != ':') {
            return false;
        }
        host_start = text + 1;
        host_length = (size_t)(close - host_start);
        port_text = close + 2;
        if (host_length == 0U || host_length >= host_capacity) {
            return false;
        }
        memcpy(host, host_start, host_length);
        host[host_length] = '\0';
        if (inet_pton(AF_INET6, host, &ipv6) != 1) {
            return false;
        }
    } else {
        const char *colon = strrchr(text, ':');
        if (colon == NULL || strchr(text, ':') != colon) {
            return false;
        }
        host_start = text;
        host_length = (size_t)(colon - text);
        port_text = colon + 1;
        if (host_length == 0U || host_length >= host_capacity) {
            return false;
        }
        memcpy(host, host_start, host_length);
        host[host_length] = '\0';
        if (inet_pton(AF_INET, host, &ipv4) != 1) {
            return false;
        }
    }

    return parse_port(port_text, port);
}

bool vr_config_socket_path_valid(const char *path) {
    if(!path || path[0]!='/' || path[1]=='\0')return false;
    const size_t n=strlen(path);
    if(n>=sizeof(((struct sockaddr_un *)0)->sun_path) ||
       n<7U || strcmp(path+n-5U,".sock"))return false;
    /* No abstract socket, traversal, alternate separators, empty segments,
     * controls, relative paths or non-ASCII names. At least one directory
     * segment separates the leaf from the root. */
    bool have_dir=false;
    const char *segment=path+1;
    for(const char *c=segment;;++c){
        const unsigned char ch=(unsigned char)*c;
        if(ch=='/'||ch=='\0'){
            const size_t len=(size_t)(c-segment);
            if(!len||(len==1U&&segment[0]=='.')||
               (len==2U&&segment[0]=='.'&&segment[1]=='.'))return false;
            if(!ch)return have_dir&&len>5U;
            have_dir=true;segment=c+1;
        }else if(!((ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||
                   (ch>='0'&&ch<='9')||ch=='_'||ch=='-'||ch=='.'))return false;
    }
}

static bool select_http_socket(vr_config *config,const char *explicit_bind,
                               vr_error *error) {
    const char *path=getenv("VIDEOROLL_V2_HTTP_SOCKET");
    if(!path)return true;
    if(explicit_bind || !vr_config_socket_path_valid(path)){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,
            "VIDEOROLL_V2_HTTP_SOCKET requires an absolute safe filesystem .sock path and no explicit role TCP bind");
        return false;
    }
    config->http_socket_path=path;
    return true;
}

static bool parse_proxy_uid(const char *text, uint32_t *uid) {
    uint32_t value = 0U;
    if (!text || !*text) return false;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        const uint32_t digit = (uint32_t)(*p - '0');
        if (value > (UINT32_MAX - digit) / 10U) return false;
        value = value * 10U + digit;
    }
    if (value == 0U || value == UINT32_MAX) return false;
    *uid = value;
    return true;
}

static bool select_sau_account_delete_proxy(vr_config *config, vr_error *error) {
    const char *uid = getenv("VIDEOROLL_C_SAU_DELETE_PROXY_UID");
    if (!uid) return true;
    if (!config->http_socket_path || !parse_proxy_uid(uid, &config->sau_account_delete_proxy_uid)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
            "VIDEOROLL_C_SAU_DELETE_PROXY_UID requires an exclusive HTTP filesystem socket and a nonroot proxy UID");
        return false;
    }
    return true;
}

bool vr_config_load_desktop_authorizer(vr_config *config, vr_error *error) {
    if (!config) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "config output must not be NULL");
        return false;
    }
    memset(config, 0, sizeof(*config));
    if (!load_paths(config, error)) return false;
    if (!load_database_url(config, error)) return false;
    config->legacy_internal_secret = env_nonempty("INTERNAL_API_SECRET");
    if (!config->legacy_internal_secret) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
            "desktop authorizer requires INTERNAL_API_SECRET");
        return false;
    }
    config->http_socket_path = env_nonempty("VIDEOROLL_C_DESKTOP_AUTH_SOCKET");
    if (!vr_config_socket_path_valid(config->http_socket_path)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
            "VIDEOROLL_C_DESKTOP_AUTH_SOCKET must be an absolute safe filesystem .sock path");
        return false;
    }
    if (!parse_proxy_uid(getenv("VIDEOROLL_C_DESKTOP_PROXY_UID"), &config->desktop_proxy_uid)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
            "VIDEOROLL_C_DESKTOP_PROXY_UID must identify the nonroot desktop proxy worker");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_config_load_egress(vr_config *config, vr_error *error) {
    if (config == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "config output must not be NULL");
        return false;
    }
    memset(config, 0, sizeof(*config));
    if (!load_paths(config, error)) return false;
    config->legacy_internal_secret = env_nonempty("INTERNAL_API_SECRET");
    if (!vr_config_validate_internal_service(config, error)) return false;
    const char *bind = getenv("VIDEOROLL_V2_EGRESS_BIND");
    if(!select_http_socket(config,bind,error))return false;
    if(config->http_socket_path){vr_error_clear(error);return true;}
    if (bind == NULL) bind = "127.0.0.1:8020";
    if (!parse_bind(bind, config->bind_host, sizeof(config->bind_host), &config->bind_port)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "VIDEOROLL_V2_EGRESS_BIND must be an IPv4 or bracketed IPv6 socket address");
        return false;
    }
    struct in_addr v4;
    struct in6_addr v6;
    bool loopback = (inet_pton(AF_INET, config->bind_host, &v4) == 1 &&
                     (ntohl(v4.s_addr) >> 24U) == 127U) ||
                    (inet_pton(AF_INET6, config->bind_host, &v6) == 1 &&
                     IN6_IS_ADDR_LOOPBACK(&v6));
    if (!loopback && !env_exact_true("VIDEOROLL_V2_EGRESS_ALLOW_CONTAINER_BIND")) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "VIDEOROLL_V2_EGRESS_BIND must be loopback unless container bind is explicitly allowed");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_config_load_sau_readonly(vr_config *config,vr_error *error) {
    if(!config){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"config output must not be NULL");return false;}
    memset(config,0,sizeof(*config));
    if(!load_paths(config,error))return false;
    if(!load_database_url(config,error))return false;
    config->legacy_internal_secret=env_nonempty("INTERNAL_API_SECRET");
    if(!vr_config_validate_internal_service(config,error))return false;
    /* These flags enable the shared durable admission protocol, not a browser
     * or publisher executor in this HTTP process. Keep the legacy browser
     * outbox closed; the separately owned worker consumes operation_inbox. */
    if(env_exact_true("VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX")){
         vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,
              "C SAU browser outbox is not migrated");
         return false;
    }
    const bool native_check=env_exact_true("VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK");
    const bool native_login=env_exact_true("VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN");
    const bool native_publish=env_exact_true("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH");
    const bool external_check=env_exact_true("VIDEOROLL_C_SAU_EXTERNAL_CHECKER");
    const bool external_login=env_exact_true("VIDEOROLL_C_SAU_EXTERNAL_LOGIN");
    const bool external_publish=env_exact_true("VIDEOROLL_C_SAU_EXTERNAL_PUBLISHER");
    if((native_check&&external_check)||(native_login&&external_login)||(native_publish&&external_publish)){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"SAU native and external owners are mutually exclusive per operation");
        return false;
    }
    if((native_login||native_publish)&&!native_check){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"SAU native login/publish requires native check admission");
        return false;
    }
    /* The HTTP ingress uses the shared inbox for either executor. */
    config->sau_external_checker=native_check||external_check;
    config->sau_external_publisher=native_publish||external_publish;
    config->sau_external_login=native_login||external_login;
    config->sau_native_import=env_exact_true("VIDEOROLL_C_SAU_NATIVE_IMPORT");
    if(config->sau_native_import&&!config->sau_external_checker){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"SAU account import requires a checker");
        return false;
    }
    config->sau_login_browser_url=getenv("SOCIAL_LOGIN_BROWSER_URL");
    config->sau_login_cancel_allowed=native_login||env_exact_true("VIDEOROLL_C_SAU_LOGIN_CANCEL");
    const char *bind=getenv("VIDEOROLL_V2_SAU_BIND");
    if(!select_http_socket(config,bind,error)||!select_sau_account_delete_proxy(config,error))return false;
    if(config->http_socket_path){vr_error_clear(error);return true;}
    if(!bind)bind="127.0.0.1:18087";
    if(!parse_bind(bind,config->bind_host,sizeof(config->bind_host),&config->bind_port)){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"VIDEOROLL_V2_SAU_BIND must be an IPv4 or bracketed IPv6 socket address");
        return false;
    }
    struct in_addr v4;struct in6_addr v6;
    bool loopback=(inet_pton(AF_INET,config->bind_host,&v4)==1&&(ntohl(v4.s_addr)>>24U)==127U)||
        (inet_pton(AF_INET6,config->bind_host,&v6)==1&&IN6_IS_ADDR_LOOPBACK(&v6));
    if(!loopback && (config->sau_login_cancel_allowed || config->sau_external_checker ||
                     config->sau_external_publisher || config->sau_external_login || config->sau_native_import)){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"SAU mutations require a local listener");
        return false;
    }
    if(!loopback&&!env_exact_true("VIDEOROLL_V2_SAU_ALLOW_CONTAINER_BIND")){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"SAU must bind loopback unless container binding explicitly enabled");
        return false;
    }
    vr_error_clear(error);return true;
}

static uint32_t worker_count(void) {
    const char *raw = getenv("VIDEOROLL_V2_WORKERS");
    char *end = NULL;
    unsigned long parsed;

    /* Match Rust usize::from_str: one optional plus, no spaces or minus. */
    if (raw && raw[0] == '+') ++raw;
    if (raw == NULL || raw[0] == '\0') {
        return 2U;
    }
    for (const char *cursor = raw; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9') {
            return 2U;
        }
    }
    errno = 0;
    parsed = strtoul(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0') {
        return 2U;
    }
    if (parsed == 0UL) {
        return 1U;
    }
    if (parsed > 32UL) {
        return 32U;
    }
    return (uint32_t)parsed;
}

bool vr_config_load(vr_config *config, vr_error *error) {
    const char *bind;
    const char *cookies;

    if (config == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "config output must not be NULL");
        return false;
    }
    memset(config, 0, sizeof(*config));
    vr_error_clear(error);

    if (!load_paths(config, error)) return false;
    if (!load_database_url(config, error)) return false;
    config->storage_root = getenv("VIDEOROLL_V2_STORAGE_ROOT");
    if (config->storage_root == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "VIDEOROLL_V2_STORAGE_ROOT is required");
        return false;
    }
    config->internal_token = getenv("VIDEOROLL_V2_INTERNAL_TOKEN");
    if (config->internal_token == NULL || strlen(config->internal_token) < 32U) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "VIDEOROLL_V2_INTERNAL_TOKEN must be at least 32 bytes");
        return false;
    }

    bind = getenv("VIDEOROLL_V2_BIND");
    if(!select_http_socket(config,bind,error)||!select_sau_account_delete_proxy(config,error))return false;
    if(!config->http_socket_path){
        if (bind == NULL) {
            bind = "127.0.0.1:18080";
        }
        if (!parse_bind(bind, config->bind_host, sizeof(config->bind_host), &config->bind_port)) {
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "VIDEOROLL_V2_BIND must be an IPv4 or bracketed IPv6 socket address");
            return false;
        }
    }

    config->legacy_internal_secret = env_nonempty("INTERNAL_API_SECRET");
    config->bootstrap_secret = env_nonempty("ADMIN_BOOTSTRAP_SECRET");
    config->worker_gateway = env_nonempty_trimmed("VIDEOROLL_V2_WORKER_GATEWAY");
    config->download_binary = getenv("VIDEOROLL_V2_YT_DLP");
    if (config->download_binary == NULL) config->download_binary = "yt-dlp";
    config->youtube_proxy = getenv("YOUTUBE_PROXY");
    if (!load_youtube_cookie_file(config, error)) return false;
    config->ffmpeg_binary = getenv("VIDEOROLL_V2_FFMPEG");
    if (config->ffmpeg_binary == NULL) {
        config->ffmpeg_binary = getenv("FFMPEG_PATH");
    }
    if (config->ffmpeg_binary == NULL || config->ffmpeg_binary[0] == '\0') {
        config->ffmpeg_binary = "ffmpeg";
    }
    config->ffprobe_binary = getenv("VIDEOROLL_V2_FFPROBE");
    if (config->ffprobe_binary == NULL) config->ffprobe_binary = "ffprobe";

    config->asr_endpoint = env_nonempty("VIDEOROLL_V2_ASR_ENDPOINT");
    config->asr_api_key = env_nonempty("VIDEOROLL_V2_ASR_API_KEY");
    config->asr_model = getenv("VIDEOROLL_V2_ASR_MODEL");
    if (config->asr_model == NULL) config->asr_model = "whisper-large-v3-turbo";
    config->youdub_python = getenv("VIDEOROLL_V2_YOUDUB_PYTHON");
    config->youdub_bridge = getenv("VIDEOROLL_V2_YOUDUB_BRIDGE");
    config->youdub_runtime = getenv("VIDEOROLL_V2_YOUDUB_RUNTIME");
    config->legacy_orchestrator_url = env_nonempty("VIDEOROLL_V2_LEGACY_ORCHESTRATOR_URL");
    config->legacy_publish_allowed = env_exact_true("VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH");
    config->social_publisher_url = env_nonempty_trimmed("VIDEOROLL_V2_SOCIAL_PUBLISHER_URL");
    config->sau_delete_upstream_socket = getenv("VIDEOROLL_C_SAU_DELETE_UPSTREAM_SOCKET");
    if(config->sau_delete_upstream_socket&&!vr_config_socket_path_valid(config->sau_delete_upstream_socket)){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,
            "VIDEOROLL_C_SAU_DELETE_UPSTREAM_SOCKET requires an absolute safe filesystem .sock path");
        return false;
    }
    config->social_publish_allowed = env_exact_true("VIDEOROLL_V2_ENABLE_SAU_PUBLISH");
    config->social_storage_root = getenv("VIDEOROLL_V2_SAU_STORAGE_ROOT");
    config->native_bilibili_allowed = env_exact_true("VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI");
    config->native_bilibili_cookie = env_nonempty("VIDEOROLL_V2_BILIBILI_COOKIE");
    config->native_bilibili_csrf = env_nonempty("VIDEOROLL_V2_BILIBILI_CSRF");
    config->native_bilibili_api_base = env_nonempty("VIDEOROLL_V2_BILIBILI_API_BASE");
    config->embedding_endpoint = env_nonempty("VIDEOROLL_V2_EMBEDDING_ENDPOINT");
    config->embedding_model = env_nonempty("VIDEOROLL_V2_EMBEDDING_MODEL");
    config->embedding_api_key = env_nonempty("VIDEOROLL_V2_EMBEDDING_KEY");
    config->compat_orchestrator_url = env_nonempty("VIDEOROLL_V2_COMPAT_URL");
    config->compat_writes_allowed = env_exact_true("VIDEOROLL_V2_COMPAT_WRITE");
    config->playout_root = getenv("VIDEOROLL_V2_PLAYOUT_ROOT");
    config->trusted_proxy_cidrs = getenv("TRUSTED_PROXY_CIDRS");
    if (config->trusted_proxy_cidrs == NULL) config->trusted_proxy_cidrs = "";
    config->trusted_proxy_hosts = getenv("TRUSTED_PROXY_HOSTS");
    if (config->trusted_proxy_hosts == NULL) config->trusted_proxy_hosts = "";

    cookies = getenv("VIDEOROLL_V2_SECURE_COOKIES");
    config->secure_cookies = !(cookies != NULL &&
                               (strcmp(cookies, "false") == 0 || strcmp(cookies, "0") == 0));
    config->worker_count = worker_count();
    config->worker_poll_seconds = 3U;
    config->job_lease_seconds = 180U;
    config->cleanup_grace_seconds = cleanup_grace_seconds();
    {
        const char *subtitles = getenv("VIDEOROLL_V2_BILIBILI_SUBTITLES");
        config->native_bilibili_subtitles = !(subtitles != NULL &&
            (strcmp(subtitles, "false") == 0 || strcmp(subtitles, "0") == 0));
    }
    config->source_scanner_enabled = env_exact_true("VIDEOROLL_V2_SOURCE_SCANNER");
    config->remote_renderer_enabled = env_exact_true("VIDEOROLL_V2_REMOTE_RENDER");
    if (env_exact_true("VIDEOROLL_V2_STANDALONE")) {
        if (!env_exact_true("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY") || config->legacy_publish_allowed ||
            config->compat_writes_allowed || config->compat_orchestrator_url ||
            config->legacy_orchestrator_url || config->worker_gateway) {
            vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,
                "standalone deployment requires native-only mode without legacy API, publisher or worker gateway");
            return false;
        }
        if (config->social_publish_allowed && (!config->social_publisher_url ||
            strcmp(config->social_publisher_url,"http://127.0.0.1:18087"))) {
            vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,
                "standalone social publication requires the native loopback SAU service on port 18087");
            return false;
        }
        if (env_exact_true("VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX")) {
            vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"standalone deployment excludes legacy SAU broker");
            return false;
        }
    }
    return true;
}

bool vr_config_validate_service_bind(const vr_config *config,vr_error *error) {
    if (config->http_socket_path) return true;
    if (!getenv("VIDEOROLL_V2_BIND")) {
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"standalone service requires explicit VIDEOROLL_V2_BIND");
        return false;
    }
    struct in_addr v4;
    struct in6_addr v6;
    if ((inet_pton(AF_INET,config->bind_host,&v4)==1 && (ntohl(v4.s_addr)>>24U)==127U) ||
        (inet_pton(AF_INET6,config->bind_host,&v6)==1 && IN6_IS_ADDR_LOOPBACK(&v6)) ||
        env_exact_true("VIDEOROLL_V2_SERVICE_ALLOW_CONTAINER_BIND")) return true;
    vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"standalone service requires loopback or explicit container bind");
    return false;
}

typedef struct {
    const char *data;
    size_t length;
} string_span;

static string_span trimmed_secret(const char *secret) {
    string_span span = {secret, 0U};
    const char *end;
    size_t width;
    if (secret == NULL) {
        return span;
    }
    while ((width = unicode_space_width(span.data)) != 0U) span.data += width;
    end = span.data + strlen(span.data);
    while (end > span.data) {
        const char *last = end - 1;
        while (last > span.data && ((unsigned char)*last & 0xC0U) == 0x80U) --last;
        if (unicode_space_width(last) != (size_t)(end - last)) break;
        end = last;
    }
    span.length = (size_t)(end - span.data);
    return span;
}

static bool equal_ascii_case(string_span candidate, const char *literal) {
    size_t index;
    const size_t literal_length = strlen(literal);
    if (candidate.length != literal_length) {
        return false;
    }
    for (index = 0U; index < literal_length; ++index) {
        unsigned char byte = (unsigned char)candidate.data[index];
        if (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') {
            byte = (unsigned char)(byte + ('a' - 'A'));
        }
        if (byte != (unsigned char)literal[index]) {
            return false;
        }
    }
    return true;
}

static bool validate_secret_span(string_span secret, vr_error *error) {
    static const char *const rejected[] = {
        "change-me",
        "changeme",
        "videoroll-development-internal-secret",
        "videoroll-development-bootstrap-secret",
    };
    size_t rejected_count = sizeof(rejected) / sizeof(rejected[0]);
    size_t index;

    if (secret.data == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "INTERNAL_API_SECRET is required for internal service roles");
        return false;
    }
    if (secret.length < 16U) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "INTERNAL_API_SECRET must be at least 16 bytes after trimming");
        return false;
    }
    for (index = 0U; index < rejected_count; ++index) {
        if (equal_ascii_case(secret, rejected[index])) {
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "INTERNAL_API_SECRET must not use a development default");
            return false;
        }
    }
    vr_error_clear(error);
    return true;
}

bool vr_config_internal_service_secret(const vr_config *config, char *output,
                                      size_t output_capacity, vr_error *error) {
    const string_span secret = trimmed_secret(
        config == NULL ? NULL : config->legacy_internal_secret);
    if (!validate_secret_span(secret, error)) {
        return false;
    }
    if (output == NULL || output_capacity <= secret.length) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "internal service secret output buffer is too small");
        return false;
    }
    memcpy(output, secret.data, secret.length);
    output[secret.length] = '\0';
    return true;
}

bool vr_config_validate_internal_service(const vr_config *config, vr_error *error) {
    const string_span secret = trimmed_secret(
        config == NULL ? NULL : config->legacy_internal_secret);
    return validate_secret_span(secret, error);
}
