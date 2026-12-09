#include "server.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

void server_init(struct server *s, int rootfd, const char *root, int listener)
{
    *s = (struct server){.root = root, .rootfd = rootfd, .listener = listener};
    for (size_t i = 0; i < VS_CLIENTS; ++i) s->peers[i].fd = -1;
}

int server_add(struct server *s, int fd)
{
    if (nonblocking(fd) < 0) { close(fd); return -1; }
    for (size_t i = 0; i < VS_CLIENTS; ++i) {
        if (s->peers[i].fd == -1) { s->peers[i].fd = fd; return 0; }
    }
    close(fd);
    errno = ENOSPC;
    return -1;
}

static void leave(struct peer *p)
{
    if (p->doc && --p->doc->users == 0) document_close(p->doc);
    p->doc = NULL;
}

static void drop(struct peer *p)
{
    leave(p);
    close(p->fd);
    wire_free(&p->wire);
    *p = (struct peer){.fd = -1};
}

static void reject(struct peer *p, const char *reason)
{
    leave(p);
    if (wire_queue(&p->wire, FAILURE, 0, reason) < 0) drop(p);
    else p->closing = 1;
}

static struct document *open_doc(struct server *s, const char *path, char *error)
{
    struct document *slot = NULL;
    for (size_t i = 0; i < VS_CLIENTS; ++i) {
        struct document *doc = &s->docs[i];
        if (doc->users && !strcmp(doc->path, path)) return doc;
        if (!doc->users) slot = doc;
    }
    if (!slot) { strcpy(error, "Server is full"); return NULL; }
    return document_open(slot, s->rootfd, s->root, path, error) < 0 ? NULL : slot;
}

static void snapshot(struct peer *p, enum message type)
{
    if (wire_queue(&p->wire, type, p->doc->revision, p->doc->text) < 0) drop(p);
}

static void handle(struct server *s, struct peer *p, struct frame *f)
{
    char error[VS_ERROR];
    if (!p->doc) {
        if (f->type != OPEN || f->revision) { reject(p, "Expected OPEN"); return; }
        p->doc = open_doc(s, f->body, error);
        if (!p->doc) { reject(p, error); return; }
        ++p->doc->users;
        snapshot(p, STATE);
        return;
    }
    struct document *doc = p->doc;
    if (f->type != EDIT || !f->revision || f->revision > doc->revision ||
        !text_valid(f->body, f->length)) {
        reject(p, "Invalid update, base revision, or text encoding");
        return;
    }
    int change = document_commit(doc, &f->body, f->revision, error);
    for (size_t i = 0; i < VS_CLIENTS; ++i) {
        struct peer *other = &s->peers[i];
        if (other->doc != doc) continue;
        if (change < 0) reject(other, error);
        else if (p == other) snapshot(other, SAVED);
        else if (change > 0) snapshot(other, STATE);
    }
}

static void read_peer(struct server *s, struct peer *p)
{
    if (wire_read(&p->wire, p->fd) < 0) { drop(p); return; }
    while (p->fd >= 0 && !p->closing) {
        struct frame f;
        int result = wire_next(&p->wire, &f);
        if (result == 0) return;
        if (result < 0) {
            reject(p, errno == EPROTONOSUPPORT ? "VimSync client and server versions differ; build both from the same commit"
                                               : "Invalid protocol frame");
            return;
        }
        handle(s, p, &f);
        free(f.body);
    }
}

int server_step(struct server *s, int timeout)
{
    struct pollfd fds[1 + VS_CLIENTS];
    fds[0] = (struct pollfd){.fd = s->listener, .events = POLLIN};
    for (size_t i = 0; i < VS_CLIENTS; ++i) {
        struct peer *p = &s->peers[i];
        short events = p->closing ? 0 : POLLIN;
        if (bytes_size(&p->wire.output)) events |= POLLOUT;
        fds[i + 1] = (struct pollfd){.fd = p->fd, .events = events};
    }
    int ready = poll(fds, 1 + VS_CLIENTS, timeout);
    if (ready < 0 && errno == EINTR) return 0;
    if (ready <= 0) return ready;
    for (size_t i = 0; i < VS_CLIENTS; ++i) {
        struct peer *p = &s->peers[i];
        short events = fds[i + 1].revents;
        if (!events || p->fd < 0) continue;
        if (events & (POLLIN | POLLHUP)) read_peer(s, p);
        if (p->fd < 0) continue;
        if ((events & (POLLERR | POLLNVAL)) ||
            ((events & POLLOUT) && wire_write(&p->wire, p->fd) < 0) ||
            (p->closing && !bytes_size(&p->wire.output))) drop(p);
    }
    if (fds[0].revents & POLLIN) {
        int fd = accept(s->listener, NULL, NULL);
        if (fd >= 0) server_add(s, fd);
        else if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) return -1;
    }
    return 0;
}

void server_close(struct server *s)
{
    for (size_t i = 0; i < VS_CLIENTS; ++i)
        if (s->peers[i].fd >= 0) drop(&s->peers[i]);
}
