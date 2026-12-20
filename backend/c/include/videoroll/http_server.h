#ifndef VIDEOROLL_HTTP_SERVER_H
#define VIDEOROLL_HTTP_SERVER_H

#include "videoroll/config.h"
#include "videoroll/db.h"

int vr_http_server_run(const vr_config *config, vr_db_pool *database,
                       const char *service_role, vr_error *error);

#endif
