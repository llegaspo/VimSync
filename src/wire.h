#ifndef VIMSYNC_WIRE_H
#define VIMSYNC_WIRE_H

#include <stddef.h>
#include <stdint.h>

#define VS_TEXT_MAX (256u * 1024u)
#define VS_PATH_MAX 4095
#define VS_PORT "4545"
#define VS_CLIENTS 32
#define VS_ERROR 256
/* Version 2: an acknowledgement may carry a merged text instead of the text that was sent. */
#define VS_PROTOCOL 2

enum message { OPEN = 1, EDIT, STATE, SAVED, FAILURE };

struct bytes {
    unsigned char *data;
    size_t start, end, capacity;
};

struct wire {
    struct bytes input, output;
};

struct frame {
    enum message type;
    uint32_t revision;
    char *body;
    size_t length;
};

size_t bytes_size(const struct bytes *b);
int bytes_add(struct bytes *b, const void *data, size_t size);
void wire_free(struct wire *w);
int wire_queue(struct wire *w, enum message type, uint32_t rev, const char *body);
int wire_read(struct wire *w, int fd);
int wire_write(struct wire *w, int fd);
/* 1 = complete frame (caller frees body), 0 = incomplete, -1 = invalid. */
int wire_next(struct wire *w, struct frame *frame);
int text_valid(const char *text, size_t length);
int nonblocking(int fd);
int64_t now_ms(void);
int write_all(int fd, const void *data, size_t len);

struct target {
    char host[64], port[6], path[VS_PATH_MAX + 1];
};
int target_parse(const char *spec, struct target *target);
int tcp_connect(const char *host, const char *port);
int tcp_finish_connect(int fd);
int tcp_listen(const char *host, const char *port, unsigned *bound_port);

#endif
