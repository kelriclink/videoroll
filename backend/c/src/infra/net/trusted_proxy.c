#define _POSIX_C_SOURCE 200809L

#include "videoroll/trusted_proxy.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VR_PROXY_NETWORK_LIMIT 32U
#define VR_PROXY_HOST_LIMIT 32U
#define VR_PROXY_ADDRESS_LIMIT (VR_PROXY_HOST_LIMIT * 64U)
#define VR_PROXY_HOP_LIMIT 64U
#define VR_PROXY_HOST_TEXT_CAPACITY 254U
#define VR_PROXY_FORWARDED_CAPACITY 4097U

typedef struct {
    int family;
    unsigned char address[16];
    unsigned int prefix;
} vr_proxy_network;

typedef struct {
    int family;
    unsigned char address[16];
} vr_proxy_address;

static pthread_mutex_t resolved_hosts_mutex = PTHREAD_MUTEX_INITIALIZER;
static vr_proxy_address resolved_hosts[VR_PROXY_ADDRESS_LIMIT];
static size_t resolved_host_count;
static time_t resolved_at;
static bool resolved_once;

static size_t address_size(int family) {
    if (family == AF_INET) return 4U;
    if (family == AF_INET6) return 16U;
    return 0U;
}

static void trim_span(const char **start, const char **end) {
    while (*start < *end && (**start == ' ' || **start == '\t')) ++*start;
    while (*end > *start && ((*end)[-1] == ' ' || (*end)[-1] == '\t')) --*end;
}

static bool parse_ip_span(const char *start, size_t length, vr_proxy_address *address) {
    char text[INET6_ADDRSTRLEN + 1U];
    if (length == 0U || length >= sizeof(text)) return false;
    memset(address, 0, sizeof(*address));
    memcpy(text, start, length);
    text[length] = '\0';
    if (inet_pton(AF_INET, text, address->address) == 1) {
        address->family = AF_INET;
        return true;
    }
    if (inet_pton(AF_INET6, text, address->address) == 1) {
        address->family = AF_INET6;
        return true;
    }
    return false;
}

static bool parse_network_span(const char *start, size_t length,
                               vr_proxy_network *network) {
    const char *slash = memchr(start, '/', length);
    size_t ip_length = slash == NULL ? length : (size_t)(slash - start);
    vr_proxy_address parsed;
    unsigned long prefix;
    char prefix_text[8];
    char *end = NULL;
    if (!parse_ip_span(start, ip_length, &parsed)) return false;
    network->family = parsed.family;
    memcpy(network->address, parsed.address, sizeof(network->address));
    if (slash == NULL) {
        network->prefix = (unsigned int)(address_size(parsed.family) * 8U);
        return true;
    }
    {
        const size_t prefix_length = length - ip_length - 1U;
        const unsigned long max_prefix = (unsigned long)(address_size(parsed.family) * 8U);
        if (prefix_length == 0U || prefix_length >= sizeof(prefix_text)) return false;
        memcpy(prefix_text, slash + 1, prefix_length);
        prefix_text[prefix_length] = '\0';
        for (size_t index = 0U; index < prefix_length; ++index) {
            if (prefix_text[index] < '0' || prefix_text[index] > '9') return false;
        }
        prefix = strtoul(prefix_text, &end, 10);
        if (end == prefix_text || *end != '\0' || prefix > max_prefix) return false;
        network->prefix = (unsigned int)prefix;
    }
    return true;
}

static size_t parse_networks(const char *text, vr_proxy_network output[VR_PROXY_NETWORK_LIMIT]) {
    const char *cursor = text;
    size_t count = 0U;
    if (text == NULL) return 0U;
    while (*cursor != '\0' && count < VR_PROXY_NETWORK_LIMIT) {
        const char *start = cursor;
        const char *end;
        while (*cursor != '\0' && *cursor != ',') ++cursor;
        end = cursor;
        trim_span(&start, &end);
        if (start < end && parse_network_span(start, (size_t)(end - start), &output[count])) {
            ++count;
        }
        if (*cursor == ',') ++cursor;
    }
    return count;
}

static bool valid_host_span(const char *start, size_t length) {
    if (length == 0U || length > 253U) return false;
    for (size_t index = 0U; index < length; ++index) {
        const unsigned char byte = (unsigned char)start[index];
        if (!((byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
              (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
              (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
              byte == (unsigned char)'-' || byte == (unsigned char)'_' ||
              byte == (unsigned char)'.')) return false;
    }
    return true;
}

static bool unusable_address(const vr_proxy_address *address) {
    if (address->family == AF_INET) {
        const unsigned char *a = address->address;
        return (a[0] == 0U && a[1] == 0U && a[2] == 0U && a[3] == 0U) || a[0] >= 224U;
    }
    if (address->family == AF_INET6) {
        static const unsigned char zero[16] = {0U};
        return memcmp(address->address, zero, sizeof(zero)) == 0 ||
               address->address[0] == 0xffU;
    }
    return true;
}

static void resolve_proxy_hosts(const char *text) {
    const time_t now = time(NULL);
    const char *cursor = text;
    size_t host_count = 0U;
    if (pthread_mutex_lock(&resolved_hosts_mutex) != 0) return;
    if (resolved_once && now != (time_t)-1 && now >= resolved_at && now - resolved_at < 60) {
        (void)pthread_mutex_unlock(&resolved_hosts_mutex);
        return;
    }
    resolved_host_count = 0U;
    resolved_at = now;
    resolved_once = true;
    while (text != NULL && *cursor != '\0' && host_count < VR_PROXY_HOST_LIMIT &&
           resolved_host_count < VR_PROXY_ADDRESS_LIMIT) {
        char host[VR_PROXY_HOST_TEXT_CAPACITY];
        const char *start = cursor;
        const char *end;
        struct addrinfo hints;
        struct addrinfo *items = NULL;
        struct addrinfo *item;
        unsigned int added = 0U;
        while (*cursor != '\0' && *cursor != ',') ++cursor;
        ++host_count;
        end = cursor;
        trim_span(&start, &end);
        while (end > start && end[-1] == '.') --end;
        if (valid_host_span(start, (size_t)(end - start))) {
            const size_t length = (size_t)(end - start);
            memcpy(host, start, length);
            host[length] = '\0';
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            if (getaddrinfo(host, NULL, &hints, &items) == 0) {
                for (item = items; item != NULL && added < 64U &&
                     resolved_host_count < VR_PROXY_ADDRESS_LIMIT; item = item->ai_next) {
                    vr_proxy_address address;
                    memset(&address, 0, sizeof(address));
                    if (item->ai_family == AF_INET) {
                        address.family = AF_INET;
                        memcpy(address.address,
                               &((const struct sockaddr_in *)item->ai_addr)->sin_addr, 4U);
                    } else if (item->ai_family == AF_INET6) {
                        address.family = AF_INET6;
                        memcpy(address.address,
                               &((const struct sockaddr_in6 *)item->ai_addr)->sin6_addr, 16U);
                    } else {
                        continue;
                    }
                    if (unusable_address(&address)) continue;
                    resolved_hosts[resolved_host_count++] = address;
                    ++added;
                }
                freeaddrinfo(items);
            }
        }
        if (*cursor == ',') ++cursor;
    }
    (void)pthread_mutex_unlock(&resolved_hosts_mutex);
}

static bool network_contains(const vr_proxy_network *network,
                             const vr_proxy_address *address) {
    const size_t length = address_size(address->family);
    const unsigned int bytes = network->prefix / 8U;
    const unsigned int bits = network->prefix % 8U;
    if (network->family != address->family || length == 0U || bytes > length) return false;
    if (bytes != 0U && memcmp(network->address, address->address, bytes) != 0) return false;
    if (bits != 0U) {
        const unsigned char mask = (unsigned char)(0xffU << (8U - bits));
        if ((network->address[bytes] & mask) != (address->address[bytes] & mask)) return false;
    }
    return true;
}

static bool address_is_trusted(const vr_proxy_network *networks, size_t network_count,
                               const vr_proxy_address *address) {
    bool trusted = false;
    for (size_t index = 0U; index < network_count; ++index) {
        if (network_contains(&networks[index], address)) return true;
    }
    if (pthread_mutex_lock(&resolved_hosts_mutex) != 0) return false;
    for (size_t index = 0U; index < resolved_host_count; ++index) {
        if (resolved_hosts[index].family == address->family &&
            memcmp(resolved_hosts[index].address, address->address,
                   address_size(address->family)) == 0) {
            trusted = true;
            break;
        }
    }
    (void)pthread_mutex_unlock(&resolved_hosts_mutex);
    return trusted;
}

static bool parse_forwarded_chain(const char *text, vr_proxy_address hops[VR_PROXY_HOP_LIMIT],
                                  size_t *hop_count) {
    const char *cursor = text;
    size_t count = 0U;
    if (text == NULL || text[0] == '\0' || strlen(text) > VR_PROXY_FORWARDED_CAPACITY - 1U) {
        return false;
    }
    while (true) {
        const char *start = cursor;
        const char *delimiter = strchr(cursor, ',');
        const char *end = delimiter == NULL ? cursor + strlen(cursor) : delimiter;
        trim_span(&start, &end);
        if (count >= VR_PROXY_HOP_LIMIT || !parse_ip_span(start, (size_t)(end - start), &hops[count])) {
            return false;
        }
        ++count;
        if (delimiter == NULL) break;
        cursor = delimiter + 1;
    }
    if (count == 0U) return false;
    *hop_count = count;
    return true;
}

static bool format_ip(const vr_proxy_address *address, char *output,
                      size_t output_capacity) {
    if (address->family == AF_INET) {
        return inet_ntop(AF_INET, address->address, output, (socklen_t)output_capacity) != NULL;
    }
    if (address->family == AF_INET6) {
        return inet_ntop(AF_INET6, address->address, output, (socklen_t)output_capacity) != NULL;
    }
    return false;
}

bool vr_trusted_proxy_source_ip(const vr_config *config, const char *peer_ip,
                                const char *forwarded_for, bool ambiguous_header,
                                char *output, size_t output_capacity) {
    vr_proxy_network networks[VR_PROXY_NETWORK_LIMIT];
    vr_proxy_address peer;
    vr_proxy_address hops[VR_PROXY_HOP_LIMIT];
    size_t network_count;
    size_t hop_count = 0U;
    if (output == NULL || output_capacity == 0U) return false;
    output[0] = '\0';
    if (config == NULL || peer_ip == NULL ||
        !parse_ip_span(peer_ip, strlen(peer_ip), &peer)) {
        (void)snprintf(output, output_capacity, "unknown");
        return true;
    }
    network_count = parse_networks(config->trusted_proxy_cidrs, networks);
    resolve_proxy_hosts(config->trusted_proxy_hosts);
    if (!address_is_trusted(networks, network_count, &peer) || ambiguous_header ||
        !parse_forwarded_chain(forwarded_for, hops, &hop_count)) {
        return format_ip(&peer, output, output_capacity);
    }
    while (hop_count > 0U && address_is_trusted(networks, network_count, &peer)) {
        peer = hops[--hop_count];
    }
    return format_ip(&peer, output, output_capacity);
}
