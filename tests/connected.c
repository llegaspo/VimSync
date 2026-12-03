/* Linked only into the test module used when loopback listen is unavailable. */
#include "wire.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

int __wrap_tcp_connect(const char *host, const char *port)
{
    (void)host;
    (void)port;
    const char *value = getenv("VIMSYNC_TEST_FD");
    if (!value) { errno = EBADF; return -1; }
    int fd = atoi(value);
    if (nonblocking(fd) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return -1;
    unsetenv("VIMSYNC_TEST_FD");
    return fd;
}

int __wrap_tcp_finish_connect(int fd)
{
    (void)fd;
    return 0; /* socketpair endpoints are connected at creation. */
}
