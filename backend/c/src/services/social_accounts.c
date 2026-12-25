#define _POSIX_C_SOURCE 200809L
#include "videoroll/social_accounts.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"

#include <curl/curl.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/utf8.h>

#define SAU_BODY_LIMIT (256U * 1024U)
#define SAU_CANONICAL_LIMIT (1024U * 1024U)

typedef struct {
    char *bytes;
    size_t length;
    const atomic_bool *cancelled;
} reply_buffer;

typedef enum {
    SAU_ACCOUNTS_GET, SAU_HEALTH_GET, SAU_SESSION_GET,
    SAU_SESSION_DELETE, SAU_ACCOUNT_DELETE
} sau_resource;

/* Fixed method/resource pairs only. No caller-supplied URL path or verb. */
static bool sau_uuid_resource(sau_resource resource) {
    return resource==SAU_SESSION_GET || resource==SAU_SESSION_DELETE || resource==SAU_ACCOUNT_DELETE;
}

static bool response_json(const char *prefix, const char *detail, size_t length,
                          char **body) {
    vr_json_document *doc = NULL;
    vr_error error;
    size_t output_length = 0U;
    const size_t prefix_length = strlen(prefix);
    char text[1100];
    if (prefix_length + length >= sizeof(text)) return false;
    memcpy(text, prefix, prefix_length);
    memcpy(text + prefix_length, detail, length);
    bool okay = vr_json_parse("{}", 2U, 2U, &doc, &error) &&
        vr_json_object_set_string(doc, "detail", text, prefix_length + length, &error) &&
        vr_json_write(doc, body, &output_length, &error);
    vr_json_document_free(doc);
    return okay;
}

static unsigned int error_response(unsigned int code, const char *prefix,
                                   const char *detail, char **body) {
    return response_json(prefix, detail, strlen(detail), body) ? code : 500U;
}

/* Rust Url::parse + trusted_sidecar: root HTTPS or loopback HTTP origin,
 * no user info/password, query (including empty), fragment or path.
 * Rust host_str on IPv6 includes brackets, so the existing `::1` match
 * does not admit an IPv6 HTTP origin; preserve this measured behavior.
 * External HTTP is rejected before adding the HMAC or making any request. */
static unsigned int sau_url(const char *base, const char *platform,
                                 const char *resource_id, sau_resource kind,
                                 CURLU **result, char **body) {
    CURLU *url = curl_url();
    if (url == NULL) return 500U;
    char *scheme = NULL, *host = NULL, *path = NULL, *user = NULL;
    char *password = NULL, *query = NULL, *fragment = NULL;
    unsigned int status = 400U;
    const CURLUcode parsed = curl_url_set(url, CURLUPART_URL, base, CURLU_NON_SUPPORT_SCHEME);
    if (parsed != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_PATH, &path, 0U) != CURLUE_OK) {
        status = error_response(400U, "invalid input: ", "invalid SAU sidecar endpoint", body);
        goto done;
    }
    (void)curl_url_get(url, CURLUPART_USER, &user, CURLU_GET_EMPTY);
    (void)curl_url_get(url, CURLUPART_PASSWORD, &password, CURLU_GET_EMPTY);
    (void)curl_url_get(url, CURLUPART_QUERY, &query, CURLU_GET_EMPTY);
    (void)curl_url_get(url, CURLUPART_FRAGMENT, &fragment, CURLU_GET_EMPTY);
    const bool trusted = strcasecmp(scheme, "https") == 0 ||
        (strcasecmp(scheme, "http") == 0 &&
         (strcasecmp(host, "localhost") == 0 || strcmp(host, "127.0.0.1") == 0));
    if (!trusted || (user != NULL && user[0] != '\0') || password != NULL ||
        query != NULL || fragment != NULL || strcmp(path, "/") != 0) {
        status = error_response(400U, "invalid input: ",
                                "SAU sidecar must be an HTTPS origin or a local HTTP origin", body);
        goto done;
    }
    char resource[64];
    (void)snprintf(resource,sizeof(resource),"%s",kind==SAU_HEALTH_GET?"/health":"/accounts");
    if (sau_uuid_resource(kind)) {
        /* Only canonical lowercase UUID is admitted, not arbitrary path text. */
        if (resource_id == NULL || strlen(resource_id) != 36U) {
            status = error_response(400U, "invalid input: ", "invalid SAU resource path", body);
            goto done;
        }
        for (size_t i = 0; i < 36U; ++i) {
            const char c = resource_id[i];
            if ((i == 8U || i == 13U || i == 18U || i == 23U) ? c != '-' :
                !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                status = error_response(400U, "invalid input: ", "invalid SAU resource path", body);
                goto done;
            }
        }
        (void)snprintf(resource, sizeof(resource), "%s/%s",
                       kind==SAU_ACCOUNT_DELETE?"/accounts":"/login-sessions", resource_id);
    }
    if (curl_url_set(url, CURLUPART_PATH, resource, 0U) != CURLUE_OK) {
        status = 500U;
        goto done;
    }
    if (platform != NULL) {
        char param[40];
        (void)snprintf(param, sizeof(param), "platform=%s", platform);
        if (curl_url_set(url, CURLUPART_QUERY, param, 0U) != CURLUE_OK) {
            status = 500U;
            goto done;
        }
    }
    *result = url;
    url = NULL;
    status = 200U;
done:
    curl_free(scheme); curl_free(host); curl_free(path); curl_free(user);
    curl_free(password); curl_free(query); curl_free(fragment);
    if (url != NULL) curl_url_cleanup(url);
    return status;
}

/* Match social_accounts.rs: HMAC directly over the non-empty configured
 * secret of >=16 bytes, rather than the stricter internal service startup
 * parser (which trims and rejects defaults). Secret is never a DTO field. */
static bool sau_header(const char *secret, char header[96]) {
    static const char prefix[] = "x-videoroll-internal-token: v1.";
    static const unsigned char label[] = "videoroll-internal-service:v1";
    static const char hex[] = "0123456789abcdef";
    if (secret == NULL || strlen(secret) < 16U) return false;
    unsigned char digest[32];
    if (!vr_crypto_hmac_sha256((const unsigned char *)secret, strlen(secret),
                              label, sizeof(label) - 1U, digest)) return false;
    memcpy(header, prefix, sizeof(prefix) - 1U);
    const size_t offset = sizeof(prefix) - 1U;
    for (size_t i = 0; i < sizeof(digest); ++i) {
        header[offset + 2U * i] = hex[digest[i] >> 4U];
        header[offset + 2U * i + 1U] = hex[digest[i] & 15U];
    }
    header[offset + sizeof(digest) * 2U] = '\0';
    vr_crypto_clear(digest, sizeof(digest));
    return true;
}

static size_t collect(char *data, size_t size, size_t count, void *argument) {
    reply_buffer *reply = argument;
    if ((reply->cancelled != NULL && atomic_load(reply->cancelled)) ||
        (size != 0U && count > SIZE_MAX / size)) return 0U;
    const size_t length = size * count;
    if (length > SAU_BODY_LIMIT - reply->length) return 0U;
    memcpy(reply->bytes + reply->length, data, length);
    reply->length += length;
    reply->bytes[reply->length] = '\0';
    return length;
}

static int progress(void *argument, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a; (void)b; (void)c; (void)d;
    const atomic_bool *cancelled = argument;
    return cancelled != NULL && atomic_load(cancelled) ? 1 : 0;
}

static size_t detail_prefix_bytes(const char *text, size_t length) {
    int32_t index = 0;
    const int32_t maximum = (int32_t)length;
    for (size_t count = 0U; count < 256U && index < maximum; ++count) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)text, index, maximum, cp);
        (void)cp;
    }
    return (size_t)index;
}

static unsigned int parsed_response(long status, vr_json_document *doc,
                                    char **body) {
    vr_error error;
    char *canonical = NULL;
    size_t length = 0U;
    /* Match serde_json duplicate-last object semantics, including error.detail. */
    if (!vr_json_write_canonical(doc, SAU_CANONICAL_LIMIT, &canonical, &length, &error))
        return error_response(502U, "", "upstream temporarily unavailable", body);
    if (status >= 200L && status < 300L) {
        *body = canonical;
        return 200U;
    }
    if (status == 401L || status == 403L) {
        free(canonical);
        return error_response(401U, "", "not authorized", body);
    }
    unsigned int mapped = 502U;
    const char *prefix = "";
    switch (status) {
        case 400L: case 422L: mapped = 400U; prefix = "invalid input: "; break;
        case 404L: mapped = 404U; prefix = "resource not found: "; break;
        case 409L: mapped = 409U; prefix = "conflict: "; break;
        default: break;
    }
    if (mapped == 502U) {
        free(canonical);
        return error_response(502U, "", "upstream temporarily unavailable", body);
    }
    vr_json_document *normalized = NULL;
    const char *detail = "SAU rejected the request";
    size_t detail_length = strlen(detail);
    if (!vr_json_parse(canonical, length, SAU_CANONICAL_LIMIT, &normalized, &error)) {
        free(canonical);
        return error_response(502U, "", "upstream temporarily unavailable", body);
    }
    if (vr_json_root_is_object(normalized)) {
        const char *value;
        size_t count;
        if (vr_json_object_string(normalized, "detail", &value, &count)) {
            detail = value;
            detail_length = count;
        }
    }
    const bool okay = response_json(prefix, detail,
                                    detail_prefix_bytes(detail, detail_length), body);
    vr_json_document_free(normalized);
    free(canonical);
    return okay ? mapped : 500U;
}

/* A local HTTP account write must not leak its HMAC to a non-loopback
 * destination if NSS maps localhost unexpectedly. HTTPS retains configured
 * trusted-origin semantics and normal TLS peer/host verification. */
static curl_socket_t account_loopback_socket(void *opaque,curlsocktype purpose,
                                              struct curl_sockaddr *address) {
    const uint16_t expected=*(const uint16_t *)opaque;
    bool local=false;
    if (purpose!=CURLSOCKTYPE_IPCXN || address->socktype!=SOCK_STREAM) return CURL_SOCKET_BAD;
    if(address->family==AF_INET && address->addrlen==sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *a=(const struct sockaddr_in *)&address->addr;
        local=ntohl(a->sin_addr.s_addr)==INADDR_LOOPBACK && ntohs(a->sin_port)==expected;
    } else if(address->family==AF_INET6 && address->addrlen==sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *a=(const struct sockaddr_in6 *)&address->addr;
        local=IN6_IS_ADDR_LOOPBACK(&a->sin6_addr) && !a->sin6_scope_id && ntohs(a->sin6_port)==expected;
    }
    if (!local) return CURL_SOCKET_BAD;
    return socket(address->family,address->socktype|SOCK_CLOEXEC,address->protocol);
}

static unsigned int social_request(const vr_config *config, const char *platform,
                                   const char *resource_id, sau_resource kind,
                                   const atomic_bool *cancelled, char **body) {
    CURLU *url = NULL;
    CURL *client = NULL;
    struct curl_slist *headers = NULL, *resolved = NULL;
    uint16_t local_port=0U;
    vr_json_document *doc = NULL;
    char header[96] = {0};
    reply_buffer reply = {.cancelled = cancelled};
    vr_error error;
    *body = NULL;
    if ((platform && kind!=SAU_ACCOUNTS_GET) || (resource_id && !sau_uuid_resource(kind)) ||
        (sau_uuid_resource(kind) && !resource_id))
        return error_response(400U, "invalid input: ", "invalid SAU resource path", body);
    if (platform != NULL && strcmp(platform, "douyin") && strcmp(platform, "xiaohongshu") &&
        strcmp(platform, "kuaishou"))
        return error_response(400U, "invalid input: ", "unsupported SAU platform", body);
    if (config->social_publisher_url == NULL || !vr_curl_runtime_init(&error))
        return error_response(502U, "", "upstream temporarily unavailable", body);
    unsigned int result = sau_url(config->social_publisher_url, platform, resource_id, kind, &url, body);
    if (result != 200U) return result;
    result = 502U;
    if (!sau_header(config->legacy_internal_secret, header)) goto done;
    if ((reply.bytes = malloc(SAU_BODY_LIMIT + 1U)) == NULL ||
        (client = curl_easy_init()) == NULL ||
        (headers = curl_slist_append(NULL, header)) == NULL) goto done;
    if (curl_easy_setopt(client, CURLOPT_CURLU, url) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_HTTPHEADER, headers) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_PROTOCOLS_STR, "http,https") != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_TIMEOUT, 30L) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_CONNECTTIMEOUT, 30L) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_WRITEFUNCTION, collect) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_WRITEDATA, &reply) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_NOPROGRESS, 0L) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_XFERINFOFUNCTION, progress) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_XFERINFODATA, cancelled) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
        curl_easy_setopt(client, CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
        /* Service origin directly, never send the HMAC to a proxy. */
        curl_easy_setopt(client, CURLOPT_PROXY, "") != CURLE_OK) goto done;
    /* For the new account-write resource only, pin localhost to loopback
     * and verify the actual dial address/port before creating a socket. */
    if (kind==SAU_ACCOUNT_DELETE) {
        char *scheme=NULL,*host=NULL,*port=NULL;
        bool safe=curl_url_get(url,CURLUPART_SCHEME,&scheme,0U)==CURLUE_OK;
        if(safe && !strcasecmp(scheme,"http")) {
            safe=curl_url_get(url,CURLUPART_HOST,&host,0U)==CURLUE_OK &&
                curl_url_get(url,CURLUPART_PORT,&port,CURLU_DEFAULT_PORT)==CURLUE_OK;
            unsigned int n=0U;
            for(const char *p=safe?port:"";*p && safe;++p) {
                if(*p<'0'||*p>'9'||n>(65535U-(unsigned int)(*p-'0'))/10U) safe=false;
                else n=n*10U+(unsigned int)(*p-'0');
            }
            safe=safe && n>0U;
            if(safe) local_port=(uint16_t)n;
            if(safe && !strcasecmp(host,"localhost")) {
                char entry[96];
                int count=snprintf(entry,sizeof(entry),"%s:%u:127.0.0.1,[::1]",host,n);
                safe=count>0 && (size_t)count<sizeof(entry) && (resolved=curl_slist_append(NULL,entry))!=NULL &&
                    curl_easy_setopt(client,CURLOPT_RESOLVE,resolved)==CURLE_OK;
            } else if(safe) safe=!strcmp(host,"127.0.0.1");
            if(safe) safe=curl_easy_setopt(client,CURLOPT_OPENSOCKETFUNCTION,account_loopback_socket)==CURLE_OK &&
                curl_easy_setopt(client,CURLOPT_OPENSOCKETDATA,&local_port)==CURLE_OK;
        }
        curl_free(scheme);curl_free(host);curl_free(port);
        if(!safe)goto done;
    }
    /* Only dedicated DELETE resource wrappers select this fixed method.
     * No upload body, query, redirect, fallback or application-level retry. */
    if ((kind==SAU_SESSION_DELETE || kind==SAU_ACCOUNT_DELETE) &&
        curl_easy_setopt(client,CURLOPT_CUSTOMREQUEST,"DELETE")!=CURLE_OK)goto done;
    if (cancelled != NULL && atomic_load(cancelled)) goto done;
    long status = 0;
    if (curl_easy_perform(client) != CURLE_OK ||
        curl_easy_getinfo(client, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK ||
        !vr_json_parse(reply.bytes, reply.length, SAU_BODY_LIMIT, &doc, &error)) goto done;
    result = parsed_response(status, doc, body);
done:
    vr_json_document_free(doc);
    if (reply.bytes) vr_crypto_clear(reply.bytes, reply.length);
    free(reply.bytes);
    if (client) curl_easy_cleanup(client);
    if (headers && headers->data) vr_crypto_clear(headers->data, strlen(headers->data));
    curl_slist_free_all(headers);
    curl_slist_free_all(resolved);
    vr_crypto_clear(header, sizeof(header));
    curl_url_cleanup(url);
    if (result == 502U && *body == NULL)
        result = error_response(502U, "", "upstream temporarily unavailable", body);
    return result;
}

unsigned int vr_social_accounts_get(const vr_config *config, const char *platform,
                                    const atomic_bool *cancelled, char **body) {
    return social_request(config, platform, NULL, SAU_ACCOUNTS_GET, cancelled, body);
}

unsigned int vr_social_login_session_get(const vr_config *config, const char *session_id,
                                         const atomic_bool *cancelled, char **body) {
    if (session_id == NULL)
        return error_response(400U, "invalid input: ", "invalid SAU resource path", body);
    return social_request(config, NULL, session_id, SAU_SESSION_GET, cancelled, body);
}

unsigned int vr_social_login_session_cancel(const vr_config *config, const char *session_id,
                                            const atomic_bool *cancelled, char **body) {
    if (session_id == NULL)
        return error_response(400U, "invalid input: ", "invalid SAU resource path", body);
    return social_request(config, NULL, session_id, SAU_SESSION_DELETE, cancelled, body);
}

unsigned int vr_social_account_delete(const vr_config *config,const char *account_id,
                                      const atomic_bool *cancelled,char **body) {
    if(!account_id)return error_response(400U,"invalid input: ","invalid SAU resource path",body);
    return social_request(config,NULL,account_id,SAU_ACCOUNT_DELETE,cancelled,body);
}

unsigned int vr_social_health_get(const vr_config *config,const atomic_bool *cancelled,char **body) {
    return social_request(config,NULL,NULL,SAU_HEALTH_GET,cancelled,body);
}
