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
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define SAU_BODY_LIMIT (256U * 1024U)
#define SAU_CANONICAL_LIMIT (1024U * 1024U)

typedef struct {
    char *bytes;
    size_t length;
    const atomic_bool *cancelled;
} reply_buffer;

typedef enum {
    SAU_ACCOUNTS_GET, SAU_HEALTH_GET, SAU_SESSION_GET,
    SAU_SESSION_DELETE, SAU_ACCOUNT_DELETE, SAU_ACCOUNT_IMPORT, SAU_ACCOUNT_CHECK, SAU_LOGIN_START,
    SAU_PUBLISH
} sau_resource;

/* Fixed method/resource pairs only. No caller-supplied URL path or verb. */
static bool sau_uuid_resource(sau_resource resource) {
    return resource==SAU_SESSION_GET || resource==SAU_SESSION_DELETE || resource==SAU_ACCOUNT_DELETE || resource==SAU_ACCOUNT_CHECK;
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
                       (kind==SAU_ACCOUNT_DELETE||kind==SAU_ACCOUNT_CHECK)?"/accounts":"/login-sessions", resource_id);
        if(kind==SAU_ACCOUNT_CHECK)strcat(resource,"/check");
    }
    if(kind==SAU_ACCOUNT_IMPORT)(void)snprintf(resource,sizeof(resource),"/accounts/%s",platform);
    if(kind==SAU_LOGIN_START)(void)snprintf(resource,sizeof(resource),"/login-sessions/%s",platform);
    if(kind==SAU_PUBLISH)(void)snprintf(resource,sizeof(resource),"/sau/%s/publish",platform);
    if (curl_url_set(url, CURLUPART_PATH, resource, 0U) != CURLUE_OK) {
        status = 500U;
        goto done;
    }
    if (platform != NULL && kind==SAU_ACCOUNTS_GET) {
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

typedef struct {
    const char *name;
    const unsigned char *state;
    size_t length,offset;
    char *raw_reply;
    size_t reply_capacity,reply_length;
} import_payload;
static size_t import_read(char *data,size_t size,size_t count,void *opaque){
    import_payload *p=opaque;
    if(size&&count>SIZE_MAX/size)return CURL_READFUNC_ABORT;
    size_t n=size*count;
    if(n>p->length-p->offset)n=p->length-p->offset;
    memcpy(data,p->state+p->offset,n);p->offset+=n;return n;
}
static unsigned int social_request(const vr_config *config, const char *platform,
                                   const char *resource_id, sau_resource kind,import_payload *upload,
                                   const atomic_bool *cancelled, char **body) {
    CURLU *url = NULL;
    CURL *client = NULL;
    curl_mime *mime=NULL;
    struct curl_slist *headers = NULL, *resolved = NULL;
    uint16_t local_port=0U;
    vr_json_document *doc = NULL;
    char header[96] = {0};
    reply_buffer reply = {.cancelled = cancelled};
    vr_error error;
    *body = NULL;
#ifndef VR_SAU_ACCOUNT_WRITE_DRAFT
#ifndef VR_WITH_SAU_CHECK_PROXY
    if(kind==SAU_ACCOUNT_CHECK)
        return error_response(409U,"conflict: ","SAU account write transport not qualified",body);
#endif
#endif
#if !defined(VR_SAU_LOGIN_DRAFT) && !defined(VR_WITH_SAU_LOGIN_PROXY)
    if(kind==SAU_LOGIN_START)
        return error_response(409U,"conflict: ","SAU login start transport not qualified",body);
#endif
    const bool json_post=kind==SAU_LOGIN_START||kind==SAU_PUBLISH;
    if ((platform && kind!=SAU_ACCOUNTS_GET && kind!=SAU_ACCOUNT_IMPORT && !json_post) || (resource_id && !sau_uuid_resource(kind)) ||
        (sau_uuid_resource(kind) && !resource_id) ||
        ((kind==SAU_ACCOUNT_IMPORT||json_post) && (!platform||!upload)) ||
        (kind!=SAU_ACCOUNT_IMPORT&&!json_post&&upload))
        return error_response(400U, "invalid input: ", "invalid SAU resource path", body);
    if (platform != NULL && strcmp(platform, "douyin") && strcmp(platform, "xiaohongshu") &&
        strcmp(platform, "kuaishou"))
        return error_response(400U, "invalid input: ", "unsupported SAU platform", body);
    const char *unix_socket=kind==SAU_ACCOUNT_DELETE?config->sau_delete_upstream_socket:NULL;
    if ((config->social_publisher_url == NULL&&!unix_socket) || !vr_curl_runtime_init(&error))
        return error_response(502U, "", "upstream temporarily unavailable", body);
    if(unix_socket&&!vr_config_socket_path_valid(unix_socket))
        return error_response(502U,"","upstream temporarily unavailable",body);
    unsigned int result = sau_url(unix_socket?"http://localhost":config->social_publisher_url,
                                  platform, resource_id, kind, &url, body);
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
    /* The API already qualified the raw DELETE at its trusted Unix ingress.
     * Attest the newly constructed canonical next-hop request, never forward
     * client-provided proof headers. The SAU listener separately verifies our
     * kernel peer UID. A failed Unix connection must not fall back to TCP. */
    if(unix_socket){
        char proof[128];
        int n=snprintf(proof,sizeof(proof),"x-videoroll-original-target: /accounts/%s",resource_id);
        if(n<0||(size_t)n>=sizeof(proof)||
           curl_easy_setopt(client,CURLOPT_UNIX_SOCKET_PATH,unix_socket)!=CURLE_OK)goto done;
        struct curl_slist *next=curl_slist_append(headers,"x-videoroll-original-method: DELETE");
        if(!next)goto done;
        headers=next;next=curl_slist_append(headers,proof);
        if(!next)goto done;
        headers=next;
        if(curl_easy_setopt(client,CURLOPT_HTTPHEADER,headers)!=CURLE_OK||
           curl_easy_setopt(client,CURLOPT_HTTP_VERSION,(long)CURL_HTTP_VERSION_1_1)!=CURLE_OK)goto done;
    }
    /* For the account-write resources only, pin localhost to loopback
     * and verify the actual dial address/port before creating a socket. */
    if (!unix_socket&&(kind==SAU_ACCOUNT_DELETE||kind==SAU_ACCOUNT_IMPORT||kind==SAU_ACCOUNT_CHECK||json_post)) {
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
    /* Only dedicated DELETE resource wrappers select DELETE.
     * No query, redirect, fallback or application-level retry for writes. */
    if ((kind==SAU_SESSION_DELETE || kind==SAU_ACCOUNT_DELETE) &&
        curl_easy_setopt(client,CURLOPT_CUSTOMREQUEST,"DELETE")!=CURLE_OK)goto done;
    if(kind==SAU_ACCOUNT_CHECK&&
       (curl_easy_setopt(client,CURLOPT_POST,1L)!=CURLE_OK||
        curl_easy_setopt(client,CURLOPT_POSTFIELDS,"")!=CURLE_OK||
        curl_easy_setopt(client,CURLOPT_POSTFIELDSIZE,0L)!=CURLE_OK))goto done;
    if(json_post){
        struct curl_slist *next=curl_slist_append(headers,"Content-Type: application/json");
        if(!next)goto done;headers=next;
        if(curl_easy_setopt(client,CURLOPT_HTTPHEADER,headers)!=CURLE_OK||
           curl_easy_setopt(client,CURLOPT_POST,1L)!=CURLE_OK||
           curl_easy_setopt(client,CURLOPT_POSTFIELDS,(const char*)upload->state)!=CURLE_OK||
           curl_easy_setopt(client,CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)upload->length)!=CURLE_OK)goto done;
    }
    if(kind==SAU_PUBLISH &&
        (curl_easy_setopt(client,CURLOPT_HTTP_VERSION,(long)CURL_HTTP_VERSION_1_1)!=CURLE_OK ||
         curl_easy_setopt(client,CURLOPT_FRESH_CONNECT,1L)!=CURLE_OK))goto done;
    if(kind==SAU_ACCOUNT_IMPORT){
        /* Borrow the bounded storage_state bytes for this single transfer;
         * no filesystem materialization, no retry or rewind callback. */
        mime=curl_mime_init(client);curl_mimepart *name=mime?curl_mime_addpart(mime):NULL;
        curl_mimepart *file=name?curl_mime_addpart(mime):NULL;
        if(!file||curl_mime_name(name,"account_name")!=CURLE_OK||
           curl_mime_data(name,upload->name,CURL_ZERO_TERMINATED)!=CURLE_OK||
           curl_mime_name(file,"file")!=CURLE_OK||
           curl_mime_filename(file,"storage_state.json")!=CURLE_OK||
           curl_mime_type(file,"application/json")!=CURLE_OK||
           curl_mime_data_cb(file,(curl_off_t)upload->length,import_read,NULL,NULL,upload)!=CURLE_OK||
           curl_easy_setopt(client,CURLOPT_MIMEPOST,mime)!=CURLE_OK)goto done;
    }
    if (cancelled != NULL && atomic_load(cancelled)) goto done;
    long status = 0;
    if (curl_easy_perform(client) != CURLE_OK ||
        curl_easy_getinfo(client, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK) goto done;
    if(kind==SAU_PUBLISH){
        if(status>=200L&&status<300L&&reply.length<=upload->reply_capacity){
            memcpy(upload->raw_reply,reply.bytes,reply.length);
            upload->reply_length=reply.length;
            result=(unsigned)status;
        }
        goto done;
    }
    /* Native Rust login starts with Json<Value> status 200 only. Another
     * success-class response might have admitted work but cannot prove the
     * expected receipt. Never forward it as a known admission or replay. */
    if(kind==SAU_LOGIN_START&&status>=200L&&status<300L&&status!=200L)goto done;
    if(!vr_json_parse(reply.bytes, reply.length, SAU_BODY_LIMIT, &doc, &error))goto done;
    result = parsed_response(status, doc, body);
done:
    vr_json_document_free(doc);
    if (reply.bytes) vr_crypto_clear(reply.bytes, reply.length);
    free(reply.bytes);
    if (client) curl_easy_cleanup(client);
    curl_mime_free(mime);
    if (headers && headers->data) vr_crypto_clear(headers->data, strlen(headers->data));
    curl_slist_free_all(headers);
    curl_slist_free_all(resolved);
    vr_crypto_clear(header, sizeof(header));
    curl_url_cleanup(url);
    if (result == 502U && *body == NULL)
        result = error_response(502U, "", "upstream temporarily unavailable", body);
    return result;
}

unsigned vr_social_publish_post_once(void *context,const char *path,const char *body,
    size_t length,char *reply,size_t capacity,size_t *written) {
    const vr_config *cfg=context;
    if(!written)return 0;
    *written=0;
    if(!cfg||!cfg->social_publisher_url||strcmp(cfg->social_publisher_url,"http://127.0.0.1:18087")||
       !path||!body||!length||length>128U*1024U||!reply||!capacity)return 0;
    const char *platform=!strcmp(path,"/sau/douyin/publish")?"douyin":
        !strcmp(path,"/sau/kuaishou/publish")?"kuaishou":
        !strcmp(path,"/sau/xiaohongshu/publish")?"xiaohongshu":NULL;
    if(!platform)return 0;
    import_payload payload={.state=(const unsigned char *)body,.length=length,
        .raw_reply=reply,.reply_capacity=capacity};
    char *ignored=NULL;
    unsigned status=social_request(cfg,platform,NULL,SAU_PUBLISH,&payload,NULL,&ignored);
    free(ignored);
    *written=payload.reply_length;
    return status>=200U&&status<300U?status:0;
}

unsigned int vr_social_accounts_get(const vr_config *config, const char *platform,
                                    const atomic_bool *cancelled, char **body) {
    return social_request(config, platform, NULL, SAU_ACCOUNTS_GET, NULL,cancelled, body);
}

/* Login is intentionally narrower than the read/check proxy: one literal
 * IPv4 loopback origin, with explicit compile and runtime operator opt-in.
 * No retry or fallback, and the actual sidecar owns its durable admission. */
unsigned int vr_social_login_session_start(const vr_config *config,const char *platform,
        const char *name,size_t length,const atomic_bool *cancelled,char **body){
    if(!body)return 500U;
    *body=NULL;
    if(!config||!config->social_publisher_url)
        return error_response(502U,"","upstream temporarily unavailable",body);
#ifndef VR_WITH_SAU_LOGIN_PROXY
    (void)platform;(void)name;(void)length;(void)cancelled;
    return error_response(501U,"","C SAU login proxy not enabled",body);
#else
    const char *enabled=getenv("VIDEOROLL_C_SAU_LOGIN_PROXY");
    if(!enabled||strcmp(enabled,"true"))
        return error_response(501U,"","C SAU login proxy not enabled",body);
    static const char prefix[]="http://127.0.0.1:";
    const char *url=config->social_publisher_url;
    if(strncmp(url,prefix,sizeof(prefix)-1U))
        return error_response(501U,"","SAU login sidecar must be a qualified literal loopback origin",body);
    const char *p=url+sizeof(prefix)-1U;
    unsigned int port=0U;
    if(*p<'1'||*p>'9')return error_response(400U,"invalid input: ","invalid SAU sidecar endpoint",body);
    while(*p>='0'&&*p<='9'){
        unsigned int digit=(unsigned int)(*p-'0');
        if(port>(65535U-digit)/10U)return error_response(400U,"invalid input: ","invalid SAU sidecar endpoint",body);
        port=port*10U+digit;++p;
    }
    if(*p&&strcmp(p,"/"))return error_response(400U,"invalid input: ","SAU sidecar must be an HTTPS origin or a local HTTP origin",body);
    if(!platform||!name||!length||length>400U||memchr(name,0,length))
        return error_response(400U,"invalid input: ","invalid SAU account name",body);
    if(cancelled&&atomic_load(cancelled))return error_response(503U,"","service temporarily unavailable",body);
    vr_json_document *d=NULL;vr_error e={0};char *encoded=NULL;size_t bytes=0;
    bool ok=vr_json_parse("{}",2U,2U,&d,&e)&&vr_json_object_set_string(d,"account_name",name,length,&e)&&
       vr_json_write(d,&encoded,&bytes,&e)&&encoded&&bytes<=4096U;
    vr_json_document_free(d);
    unsigned result=500U;
    if(ok){
        import_payload payload={.state=(const unsigned char*)encoded,.length=bytes};
        result=social_request(config,platform,NULL,SAU_LOGIN_START,&payload,cancelled,body);
    }else result=error_response(500U,"","internal server error",body);
    if(encoded){vr_crypto_clear(encoded,bytes);free(encoded);}
    return result;
#endif
}

unsigned int vr_social_login_session_get(const vr_config *config, const char *session_id,
                                         const atomic_bool *cancelled, char **body) {
    if (session_id == NULL)
        return error_response(400U, "invalid input: ", "invalid SAU resource path", body);
    return social_request(config, NULL, session_id, SAU_SESSION_GET, NULL,cancelled, body);
}

unsigned int vr_social_login_session_cancel(const vr_config *config, const char *session_id,
                                            const atomic_bool *cancelled, char **body) {
    if (session_id == NULL)
        return error_response(400U, "invalid input: ", "invalid SAU resource path", body);
    return social_request(config, NULL, session_id, SAU_SESSION_DELETE, NULL,cancelled, body);
}

static bool proxy_name(const char *raw,size_t n,char out[401]){
    if(!raw||!n||n>(size_t)INT32_MAX||memchr(raw,0,n))return false;
    int32_t i=0,left=-1,right=0;size_t count=0,trim_count=0;
    while(i<(int32_t)n){
        int32_t begin=i;UChar32 cp;U8_NEXT((const uint8_t*)raw,i,(int32_t)n,cp);
        if(cp<0)return false;
        if(!u_isUWhiteSpace(cp)){
            if(left<0)left=begin;
            right=i;trim_count=count+1U;
        }
        if(left>=0){++count;if(u_charType(cp)==U_CONTROL_CHAR&&!u_isUWhiteSpace(cp))return false;}
    }
    if(left<0||right<=left||trim_count>100U||(size_t)(right-left)>400U)return false;
    /* Only interior controls matter after Rust trim. */
    for(i=left;i<right;){UChar32 cp;U8_NEXT((const uint8_t*)raw,i,right,cp);if(u_charType(cp)==U_CONTROL_CHAR)return false;}
    memcpy(out,raw+left,(size_t)(right-left));out[right-left]=0;return true;
}
/* Match serde_json's default nesting bound before allocating the parser pool. */
static bool state_depth_valid(const unsigned char *raw,size_t length){
    unsigned depth=0;
    bool quoted=false,escaped=false;
    for(size_t i=0;i<length;++i){
        const unsigned char ch=raw[i];
        if(quoted){
            if(escaped)escaped=false;
            else if(ch=='\\')escaped=true;
            else if(ch=='"')quoted=false;
        }else if(ch=='"')quoted=true;
        else if(ch=='{'||ch=='['){if(++depth>=128U)return false;}
        else if(ch=='}'||ch==']'){if(!depth)return false;--depth;}
    }
    return !quoted&&!depth;
}

unsigned int vr_social_account_import(const vr_config *c,const char *platform,
    const char *name,size_t name_len,const unsigned char *raw,size_t length,const atomic_bool *cancel,char **body){
    if(!body)return 500U;
    *body=NULL;
    if(!c)return error_response(500U,"","internal server error",body);
    char trimmed[401]={0};
    if(!platform||(strcmp(platform,"douyin")&&strcmp(platform,"xiaohongshu")&&strcmp(platform,"kuaishou")))
        return error_response(400U,"invalid input: ","unsupported SAU platform",body);
    const char *detail=NULL;
    unsigned int status=400U;
    if(!proxy_name(name,name_len,trimmed))detail="invalid SAU account name";
    else if(length>1024U*1024U)detail="SAU storage_state exceeds 1 MiB";
    else if(!raw||!length||!state_depth_valid(raw,length))detail="SAU storage_state is not JSON";
    else{
        const size_t memory=yyjson_read_max_memory_usage(length,YYJSON_READ_NOFLAG);
        void *arena=memory&&memory<=16U*1024U*1024U?malloc(memory):NULL;
        yyjson_alc allocator;
        if(!arena||!yyjson_alc_pool_init(&allocator,arena,memory)){
            status=500U;
            detail="internal server error";
        }else{
            yyjson_doc *doc=yyjson_read_opts((char *)(void *)raw,length,YYJSON_READ_NOFLAG,&allocator,NULL);
            if(!doc)detail="SAU storage_state is not JSON";
            else if(!yyjson_is_obj(yyjson_doc_get_root(doc)))detail="SAU storage_state must be JSON object";
            yyjson_doc_free(doc);
        }
        if(arena){vr_crypto_clear(arena,memory);free(arena);}
    }
    if(detail)status=error_response(status,status==400U?"invalid input: ":"",detail,body);
    else{
        import_payload payload={.name=trimmed,.state=raw,.length=length};
        status=social_request(c,platform,NULL,SAU_ACCOUNT_IMPORT,&payload,cancel,body);
    }
    vr_crypto_clear(trimmed,sizeof(trimmed));
    return status;
}

unsigned int vr_social_account_check(const vr_config *config, const char *account_id,
                                     const atomic_bool *cancelled, char **body) {
    return social_request(config, NULL, account_id, SAU_ACCOUNT_CHECK, NULL, cancelled, body);
}

unsigned int vr_social_account_delete(const vr_config *config,const char *account_id,
                                      const atomic_bool *cancelled,char **body) {
    if(!account_id)return error_response(400U,"invalid input: ","invalid SAU resource path",body);
    return social_request(config,NULL,account_id,SAU_ACCOUNT_DELETE,NULL,cancelled,body);
}

unsigned int vr_social_health_get(const vr_config *config,const atomic_bool *cancelled,char **body) {
    return social_request(config,NULL,NULL,SAU_HEALTH_GET,NULL,cancelled,body);
}

#ifdef VR_SAU_ACCOUNT_WRITE_DRAFT
#include "videoroll/sau_account_write_draft.h"
#include <unistd.h>
/* Source-only guard: exactly owned test service profile. Real configured
 * sidecar credentials never become reachable through the draft. */
static bool draft_namespace(const char *self,const char *init){
    char a[128],b[128];ssize_t an=readlink(self,a,sizeof(a)),bn=readlink(init,b,sizeof(b));
    return an>0&&bn>0&&an<(ssize_t)sizeof(a)&&bn<(ssize_t)sizeof(b)&&(an!=bn||memcmp(a,b,(size_t)an));
}
static bool draft_transport(const vr_config *c,bool owned){
    if(!owned||!c||!c->social_publisher_url||!c->legacy_internal_secret||
       strcmp(c->legacy_internal_secret,"b99-fixture-secret-never-production"))return false;
    const char *p=c->social_publisher_url;
    return !strncmp(p,"http://127.0.0.1:",17U)&&
        draft_namespace("/proc/self/ns/net","/proc/1/ns/net")&&draft_namespace("/proc/self/ns/mnt","/proc/1/ns/mnt");
}
unsigned int vr_sau_proxy_check_draft(const vr_config *c,bool owned,const char *id,
    const atomic_bool *cancel,char **body){
    if(!draft_transport(c,owned))return error_response(409U,"conflict: ","SAU account write transport not qualified",body);
    return social_request(c,NULL,id,SAU_ACCOUNT_CHECK,NULL,cancel,body);
}
unsigned int vr_sau_proxy_import_draft(const vr_config *c,bool owned,const char *platform,
    const char *name,size_t name_len,const unsigned char *raw,size_t length,const atomic_bool *cancel,char **body){
    if(!draft_transport(c,owned))return error_response(409U,"conflict: ","SAU account write transport not qualified",body);
    return vr_social_account_import(c,platform,name,name_len,raw,length,cancel,body);
}
#ifdef VR_SAU_LOGIN_DRAFT
#include "videoroll/sau_login_draft.h"
unsigned int vr_sau_proxy_login_draft(const vr_config *c,bool owned,const char *platform,
    const char *json,size_t length,const atomic_bool *cancel,char **body){
    if(!draft_transport(c,owned))return error_response(409U,"conflict: ","SAU login start transport not qualified",body);
    char name[401],trimmed[401];size_t n=0;
    if(!vr_sau_login_parse_draft(json,length,name,sizeof(name),&n))
        return error_response(400U,"invalid input: ","invalid SAU login request",body);
    if(!platform||(strcmp(platform,"douyin")&&strcmp(platform,"xiaohongshu")&&strcmp(platform,"kuaishou")))
        return error_response(400U,"invalid input: ","unsupported SAU platform",body);
    if(!proxy_name(name,n,trimmed))return error_response(400U,"invalid input: ","invalid SAU account name",body);
    vr_json_document *d=NULL;vr_error e={0};char *encoded=NULL;size_t bytes=0;
    bool ok=vr_json_parse("{}",2U,2U,&d,&e)&&vr_json_object_set_string(d,"account_name",trimmed,strlen(trimmed),&e)&&
       vr_json_write(d,&encoded,&bytes,&e)&&encoded&&bytes<=4096U;
    vr_json_document_free(d);
    unsigned result=500U;
    if(ok){
        import_payload payload={.state=(const unsigned char*)encoded,.length=bytes};
        result=social_request(c,platform,NULL,SAU_LOGIN_START,&payload,cancel,body);
    }else result=error_response(500U,"","internal server error",body);
    if(encoded){vr_crypto_clear(encoded,bytes);free(encoded);}
    vr_crypto_clear(name,sizeof(name));vr_crypto_clear(trimmed,sizeof(trimmed));return result;
}
#endif

#endif
