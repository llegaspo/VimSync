/*
 * server.c - the server's main logic.
 *
 * There are no threads. One poll() call watches the listening socket and
 * every client socket at the same time, and we handle whatever is ready.
 *
 * What a client does:
 *   1. connects and sends OPEN with the absolute path of a file
 *   2. gets back STATE: the file's text and its revision number
 *   3. sends EDIT (its whole new text) whenever the user types
 *   4. gets SAVED once the edit is on disk, while every other client
 *      that has the same file open gets a STATE with the new text
 *
 * If something goes wrong we send FAILURE and then hang up.
 */
#include "server.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

void server_init(struct server *server, int root_fd, const char *root_path, int listen_fd)
{
    memset(server, 0, sizeof(*server));
    server->root_path = root_path;
    server->root_fd = root_fd;
    server->listen_fd = listen_fd;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        server->clients[i].fd = -1;
    }
}

/* Put a newly connected socket in a free client slot.
 * Returns 0, or -1 (and closes fd) if the server is full. */
int server_add_client(struct server *server, int fd)
{
    if (set_nonblocking(fd) < 0) {
        close(fd);
        return -1;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (server->clients[i].fd == -1) {
            server->clients[i].fd = fd;
            return 0;
        }
    }
    close(fd);
    errno = ENOSPC;
    return -1;
}

/* The client stops using its document. The last one to leave closes it. */
static void leave_document(struct client *client)
{
    if (client->doc != NULL) {
        client->doc->users--;
        if (client->doc->users == 0) {
            document_close(client->doc);
        }
    }
    client->doc = NULL;
}

/* Hang up right away and free the slot. */
static void disconnect_client(struct client *client)
{
    leave_document(client);
    close(client->fd);
    connection_free(&client->conn);
    memset(client, 0, sizeof(*client));
    client->fd = -1;
}

/* Send FAILURE with a reason, then hang up once it has been sent. */
static void reject_client(struct client *client, const char *reason)
{
    leave_document(client);
    if (queue_message(&client->conn, MSG_FAILURE, 0, reason) < 0) {
        disconnect_client(client);
    } else {
        client->closing = true;
    }
}

/* Send the client the document's current text and revision. */
static void send_snapshot(struct client *client, enum message_type type)
{
    struct document *doc = client->doc;
    if (queue_message(&client->conn, type, doc->revision, doc->text) < 0) {
        disconnect_client(client);
    }
}

/* If someone already has `path` open, share that document. Otherwise load
 * it into a free slot. Returns NULL (and fills error) on failure. */
static struct document *find_or_open_document(struct server *server, const char *path, char *error)
{
    struct document *free_slot = NULL;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct document *doc = &server->documents[i];
        if (doc->users > 0 && strcmp(doc->path, path) == 0) {
            return doc;
        }
        if (doc->users == 0) {
            free_slot = doc;
        }
    }

    if (free_slot == NULL) {
        strcpy(error, "Server is full");
        return NULL;
    }
    if (document_open(free_slot, server->root_fd, server->root_path, path, error) < 0) {
        return NULL;
    }
    return free_slot;
}

/* Handle one complete message from a client. */
static void handle_message(struct server *server, struct client *client, struct message *msg)
{
    char error[ERROR_SIZE];

    /* The first message must be OPEN. */
    if (client->doc == NULL) {
        if (msg->type != MSG_OPEN || msg->revision != 0) {
            reject_client(client, "Expected OPEN");
            return;
        }
        client->doc = find_or_open_document(server, msg->text, error);
        if (client->doc == NULL) {
            reject_client(client, error);
            return;
        }
        client->doc->users++;
        send_snapshot(client, MSG_STATE);
        return;
    }

    /* After that, only EDITs are allowed. The base revision has to be one
     * the server has actually handed out (1 up to the current one). */
    struct document *doc = client->doc;
    bool valid = msg->type == MSG_EDIT &&
                 msg->revision != 0 &&
                 msg->revision <= doc->revision &&
                 is_valid_text(msg->text, msg->length);
    if (!valid) {
        reject_client(client, "Invalid update, base revision, or text encoding");
        return;
    }

    int result = document_apply_edit(doc, msg->text, msg->revision, error);

    /* Tell everyone who has this document open what happened. */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *other = &server->clients[i];
        if (other->doc != doc) {
            continue;
        }
        if (result < 0) {
            /* Saving failed, so nobody's copy can be trusted. Disconnect
             * everyone on this file; their editors save local drafts. */
            reject_client(other, error);
        } else if (other == client) {
            /* The author always gets an answer, even if nothing changed. */
            send_snapshot(other, MSG_SAVED);
        } else if (result > 0) {
            /* Everyone else only hears about real changes. */
            send_snapshot(other, MSG_STATE);
        }
    }
}

/* The client's socket is readable: read it and handle every complete
 * message (one read can contain several). */
static void read_from_client(struct server *server, struct client *client)
{
    if (receive_bytes(&client->conn, client->fd) < 0) {
        disconnect_client(client);
        return;
    }

    while (client->fd >= 0 && !client->closing) {
        struct message msg;
        int result = next_message(&client->conn, &msg);
        if (result == 0) {
            return; /* no complete message left */
        }
        if (result < 0) {
            reject_client(client, "Invalid protocol frame");
            return;
        }
        handle_message(server, client, &msg);
        free(msg.text);
    }
}

/*
 * Wait up to timeout_ms (-1 = forever) for something to happen, then
 * handle it. Call this in a loop.
 * Returns 0 normally, or -1 on a serious error.
 */
int server_poll_once(struct server *server, int timeout_ms)
{
    /* fds[0] is the listening socket, fds[1..MAX_CLIENTS] the clients.
     * poll() skips entries whose fd is -1, so empty slots are fine. */
    struct pollfd fds[1 + MAX_CLIENTS];
    fds[0].fd = server->listen_fd;
    fds[0].events = POLLIN;
    fds[0].revents = 0;

    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *client = &server->clients[i];
        short events = 0;
        if (!client->closing) {
            events |= POLLIN; /* stop reading from clients we are kicking out */
        }
        if (client->conn.outgoing.length > 0) {
            events |= POLLOUT; /* we have something to send */
        }
        fds[i + 1].fd = client->fd;
        fds[i + 1].events = events;
        fds[i + 1].revents = 0;
    }

    int ready = poll(fds, 1 + MAX_CLIENTS, timeout_ms);
    if (ready < 0 && errno == EINTR) {
        return 0; /* interrupted by a signal, e.g. Ctrl-C */
    }
    if (ready <= 0) {
        return ready; /* 0 = timed out, -1 = error */
    }

    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *client = &server->clients[i];
        short revents = fds[i + 1].revents;
        if (revents == 0 || client->fd < 0) {
            continue;
        }

        if (revents & (POLLIN | POLLHUP)) {
            read_from_client(server, client);
            if (client->fd < 0) {
                continue; /* it was disconnected */
            }
        }

        bool broken = (revents & (POLLERR | POLLNVAL)) != 0;
        if (!broken && (revents & POLLOUT)) {
            broken = send_bytes(&client->conn, client->fd) < 0;
        }
        bool done_closing = client->closing && client->conn.outgoing.length == 0;
        if (broken || done_closing) {
            disconnect_client(client);
        }
    }

    /* Someone new is connecting. */
    if (fds[0].revents & POLLIN) {
        int fd = accept(server->listen_fd, NULL, NULL);
        if (fd >= 0) {
            server_add_client(server, fd); /* closes fd if the server is full */
        } else if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) {
            return -1;
        }
    }
    return 0;
}

void server_shutdown(struct server *server)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (server->clients[i].fd >= 0) {
            disconnect_client(&server->clients[i]);
        }
    }
}
