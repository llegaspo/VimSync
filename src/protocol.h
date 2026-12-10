/*
 * protocol.h - the message format shared by the server and the editor plugin.
 *
 * Every message we send over the network looks like this:
 *
 *   byte 0-1    'V' 'S'          two "magic" letters so we can spot garbage
 *   byte 2      1                protocol version
 *   byte 3      message type     see enum message_type below
 *   byte 4-7    text length      32-bit unsigned number, big-endian
 *   byte 8-11   revision         32-bit unsigned number, big-endian
 *   byte 12...  the text         (no '\0' at the end on the wire)
 *
 * TCP gives us a stream of bytes, not separate messages. One read() can
 * return half a message, or two messages stuck together. So we put every
 * byte we receive into a queue, and only take a message out once all of
 * it has arrived (see next_message()).
 */
#ifndef VIMSYNC_PROTOCOL_H
#define VIMSYNC_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_TEXT_SIZE (256 * 1024) /* biggest file we sync: 256 KiB */
#define MAX_PATH_LENGTH 4095       /* longest path allowed in an OPEN message */
#define DEFAULT_PORT "4545"
#define MAX_CLIENTS 32             /* how many editors one server accepts */
#define ERROR_SIZE 256             /* size of our error message buffers */
#define HEADER_SIZE 12
#define PROTOCOL_VERSION 1

enum message_type {
    MSG_OPEN = 1,    /* client -> server: "send me this file" (text = path)     */
    MSG_EDIT = 2,    /* client -> server: "here is my whole new text"          */
    MSG_STATE = 3,   /* server -> client: "this is the current text"           */
    MSG_SAVED = 4,   /* server -> author: "got your edit, it is on disk"       */
    MSG_FAILURE = 5  /* server -> client: "something went wrong" (then closes) */
};

/* A growable array of bytes. We add at the back and remove from the front. */
struct byte_queue {
    unsigned char *data;
    size_t length;   /* bytes stored right now */
    size_t capacity; /* bytes that fit before we have to realloc() */
};

/* Everything we need to talk over one socket. */
struct connection {
    struct byte_queue incoming; /* received bytes that are not a full message yet */
    struct byte_queue outgoing; /* bytes waiting to be sent */
};

/* One complete message, after we cut it out of the byte stream. */
struct message {
    enum message_type type;
    uint32_t revision;
    char *text;    /* malloc'd and '\0'-terminated. Whoever gets it must free() it. */
    size_t length; /* number of bytes in text, not counting the '\0' */
};

/* Byte queue */
int queue_append(struct byte_queue *queue, const void *data, size_t size);

/* Sending and receiving messages */
void connection_free(struct connection *conn);
int queue_message(struct connection *conn, enum message_type type, uint32_t revision, const char *text);
int send_bytes(struct connection *conn, int fd);
int receive_bytes(struct connection *conn, int fd);
int next_message(struct connection *conn, struct message *msg);

/* Is this text something we are willing to sync? */
bool is_valid_text(const char *text, size_t length);

#endif
