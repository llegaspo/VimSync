#ifndef VIMSYNC_SERVER_H
#define VIMSYNC_SERVER_H

#include "storage.h"

struct peer {
    int fd, closing;
    struct wire wire;
    struct document *doc;
};

struct server {
    const char *root;
    int rootfd, listener;
    struct peer peers[VS_CLIENTS];
    struct document docs[VS_CLIENTS];
};

void server_init(struct server *s, int rootfd, const char *root, int listener);
int server_add(struct server *s, int fd);
int server_step(struct server *s, int timeout);
void server_close(struct server *s);
#endif
