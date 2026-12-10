/*
 * network.h - TCP sockets, "IP:/path" addresses, and a few small I/O helpers.
 */
#ifndef VIMSYNC_NETWORK_H
#define VIMSYNC_NETWORK_H

#include <stddef.h>
#include <stdint.h>

#include "protocol.h"

/* An address typed by the user, split into pieces.
 * Example: "192.168.1.5:5050:/home/me/notes.txt" */
struct address {
    char host[64];                  /* "192.168.1.5" (IPv6 without the brackets) */
    char port[6];                   /* "5050", or DEFAULT_PORT if none was given */
    char path[MAX_PATH_LENGTH + 1]; /* "/home/me/notes.txt" on the server */
};

int parse_address(const char *text, struct address *result);
int port_number(const char *text);

int connect_to_server(const char *host, const char *port);
int finish_connecting(int fd);
int listen_for_clients(const char *host, const char *port, unsigned *bound_port);

int set_nonblocking(int fd);
int write_all(int fd, const void *data, size_t length);
int64_t current_time_ms(void);

#endif
