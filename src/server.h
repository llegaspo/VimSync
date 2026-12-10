/*
 * server.h - the VimSync server: keeps track of connected editors and the
 * documents they have open, and forwards every saved edit to the others.
 */
#ifndef VIMSYNC_SERVER_H
#define VIMSYNC_SERVER_H

#include <stdbool.h>

#include "document.h"
#include "network.h"
#include "protocol.h"

/* One connected editor. */
struct client {
    int fd;                 /* socket; -1 means this slot is empty */
    bool closing;           /* we queued a FAILURE; hang up once it is sent */
    struct connection conn; /* bytes waiting to be read or sent */
    struct document *doc;   /* the document this client opened, or NULL */
};

struct server {
    const char *root_path; /* the shared folder, e.g. "/home/me/share" */
    int root_fd;           /* that folder, opened */
    int listen_fd;         /* the listening TCP socket (-1 in some tests) */
    struct client clients[MAX_CLIENTS];
    struct document documents[MAX_CLIENTS]; /* at most one per client */
};

void server_init(struct server *server, int root_fd, const char *root_path, int listen_fd);
int server_add_client(struct server *server, int fd);
int server_poll_once(struct server *server, int timeout_ms);
void server_shutdown(struct server *server);

#endif
