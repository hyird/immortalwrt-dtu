#include "edge_syslog.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef EDGE_SYSLOG_PATH
#define EDGE_SYSLOG_PATH "/dev/log"
#endif

void edge_syslog(int priority, const char *format, ...) {
    const int saved = errno;
    /* A per-message fd also works after a fork closes inherited descriptors,
     * or logd replaces its socket. Never reconnect or retry under pressure. */
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd >= 0) {
        static const struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = EDGE_SYSLOG_PATH};
        char message[1024], stamp[32] = "Jan  1 00:00:00";
        const time_t now = time(NULL);
        struct tm utc;
        if (gmtime_r(&now, &utc))
            strftime(stamp, sizeof(stamp), "%b %e %T", &utc);
        const int prefix = snprintf(message, sizeof(message), "<%d>%s edgenode[%ld]: ",
                                    LOG_DAEMON | priority, stamp, (long)getpid());
        if (prefix > 0 && (size_t)prefix < sizeof(message)) {
            va_list args;
            va_start(args, format);
            errno = saved; /* %m refers to the caller's failure. */
            const int n = vsnprintf(message + prefix, sizeof(message) - prefix, format, args);
            va_end(args);
            if (n >= 0) {
                const size_t size = (size_t)prefix + (size_t)n;
                (void)sendto(fd, message, size < sizeof(message) ? size : sizeof(message) - 1,
                             MSG_DONTWAIT | MSG_NOSIGNAL, (const struct sockaddr *)&address, sizeof(address));
            }
        }
        close(fd);
    }
    errno = saved;
}
