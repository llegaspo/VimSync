/*
 * connected.c - a fake "connect" for the test version of the plugin.
 *
 * Some machines (like sandboxes) don't allow TCP, not even to 127.0.0.1.
 * There the test suite makes a Unix socket pair instead, and hands one
 * end to the editor in the VIMSYNC_TEST_FD environment variable.
 *
 * The Makefile links the test plugin with
 *     -Wl,--wrap=connect_to_server,--wrap=finish_connecting
 * which makes every call to connect_to_server() in plugin.c call
 * __wrap_connect_to_server() below instead. The real plugin never
 * includes this file.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include "network.h"

int __wrap_connect_to_server(const char *host, const char *port)
{
    (void)host;
    (void)port;

    const char *value = getenv("VIMSYNC_TEST_FD");
    if (value == NULL) {
        errno = EBADF;
        return -1;
    }
    int fd = atoi(value);
    if (set_nonblocking(fd) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        return -1;
    }
    unsetenv("VIMSYNC_TEST_FD"); /* use it only once */
    return fd;
}

int __wrap_finish_connecting(int fd)
{
    (void)fd;
    return 0; /* a socket pair is connected the moment it is created */
}
