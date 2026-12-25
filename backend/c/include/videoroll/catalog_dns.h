#ifndef VIDEOROLL_CATALOG_DNS_H
#define VIDEOROLL_CATALOG_DNS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sys/socket.h>

#define VR_CATALOG_DNS_MAX 16U
typedef struct {
    uint8_t family; /* 4 or 6, independent of OS AF values */
    unsigned char bytes[16];
} vr_catalog_address;
typedef struct {
    uint32_t result;
    uint32_t count;
    vr_catalog_address addresses[VR_CATALOG_DNS_MAX];
} vr_catalog_addresses;
enum {
    VR_CATALOG_DNS_OK=0U, VR_CATALOG_DNS_FAILED=1U, VR_CATALOG_DNS_RESTRICTED=2U,
    VR_CATALOG_DNS_EXCESS=3U, VR_CATALOG_DNS_EMPTY=4U
};
bool vr_catalog_public(const vr_catalog_address *);
bool vr_catalog_numeric(const char *,vr_catalog_address *);
bool vr_catalog_address_equal(const vr_catalog_address *,const vr_catalog_address *);
bool vr_catalog_dns_resolve(const char *host,uint16_t port,const atomic_bool *cancel,
                            vr_catalog_addresses *out);
/* Internal self-exec command: only validated DNS name and numeric port,
 * expected parent PID, fixed binary stdout; never handles credentials. */
int vr_catalog_dns_child(const char *host,const char *port,const char *parent);
#endif
