#ifndef VIDEOROLL_TRUSTED_PROXY_H
#define VIDEOROLL_TRUSTED_PROXY_H

#include "videoroll/config.h"

#include <stdbool.h>
#include <stddef.h>

bool vr_trusted_proxy_source_ip(const vr_config *config, const char *peer_ip,
                                const char *forwarded_for, bool ambiguous_header,
                                char *output, size_t output_capacity);

#endif
