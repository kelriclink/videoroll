#ifndef VIDEOROLL_CONSUMER_READY_H
#define VIDEOROLL_CONSUMER_READY_H

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

/* Local systemd deployment only. role is a fixed command such as subtitle-worker. */
static inline bool vr_consumer_ready(const char *root, const char *role) {
    if (!root || *root != '/' || !role || !*role) return false;
    char path[4096], buf[4096];
    int n = snprintf(path, sizeof path, "%s/videoroll-c-%s/pid", root, role);
    if (n < 0 || (size_t)n >= sizeof path) return false;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t len = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (len <= 0 || len > 11) return false;
    buf[len] = 0;
    char *end;
    long pid = strtol(buf, &end, 10);
    if (pid < 1 || (*end && strcmp(end, "\n"))) return false;
    /* A stale pid file or a zombie must not count as a consumer. */
    snprintf(path, sizeof path, "/proc/%ld/cmdline", pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    len = read(fd, buf, sizeof buf);
    close(fd);
    if (len <= 0) return false;
    const char *arg = memchr(buf, 0, (size_t)len);
    return arg && (size_t)(buf + len - arg) > strlen(role) + 1 &&
           !memcmp(arg + 1, role, strlen(role) + 1);
}

#endif
