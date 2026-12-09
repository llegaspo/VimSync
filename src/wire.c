#include "wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { HEADER = 12, CHUNK = 16384 };

size_t bytes_size(const struct bytes *b) { return b->end - b->start; }

int bytes_add(struct bytes *b, const void *data, size_t size)
{
    size_t used = bytes_size(b);
    if (b->start && b->capacity - b->end < size) {
        memmove(b->data, b->data + b->start, used);
        b->start = 0;
        b->end = used;
    }
    if (b->capacity - b->end < size) {
        size_t cap = (b->end + size) * 2;
        unsigned char *p = realloc(b->data, cap);
        if (!p) return -1;
        b->data = p;
        b->capacity = cap;
    }
    if (size) memcpy(b->data + b->end, data, size);
    b->end += size;
    return 0;
}

static void consume(struct bytes *b, size_t n)
{
    b->start += n;
    if (b->start == b->end) b->start = b->end = 0;
}

void wire_free(struct wire *w)
{
    free(w->input.data);
    free(w->output.data);
    *w = (struct wire){0};
}

int wire_queue(struct wire *w, enum message type, uint32_t rev, const char *body)
{
    size_t n = strlen(body);
    unsigned char header[HEADER] = {'V', 'S', VS_PROTOCOL, (unsigned char)type};
    uint32_t len_net = htonl((uint32_t)n), rev_net = htonl(rev);
    if (n > VS_TEXT_MAX || bytes_size(&w->output) + n + HEADER > 4 * (VS_TEXT_MAX + HEADER)) {
        errno = ENOBUFS;
        return -1;
    }
    memcpy(header + 4, &len_net, 4);
    memcpy(header + 8, &rev_net, 4);
    if (bytes_add(&w->output, header, HEADER) < 0) return -1;
    return bytes_add(&w->output, body, n);
}

int wire_read(struct wire *w, int fd)
{
    unsigned char block[CHUNK];
    ssize_t n = read(fd, block, sizeof(block));
    if (n > 0) return bytes_add(&w->input, block, (size_t)n);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    if (n == 0) errno = ECONNRESET;
    return -1;
}

int wire_write(struct wire *w, int fd)
{
    size_t size = bytes_size(&w->output);
    if (!size) return 0;
    /* A library loaded into an editor must leave its process-wide SIGPIPE handler alone. */
    sigset_t blocked, old, pending;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    int mask_error = pthread_sigmask(SIG_BLOCK, &blocked, &old);
    if (mask_error) { errno = mask_error; return -1; }
    sigpending(&pending);
    ssize_t n = write(fd, w->output.data + w->output.start, size);
    int err = errno;
    if (n < 0 && err == EPIPE && !sigismember(&pending, SIGPIPE)) {
        struct timespec zero = {0};
        while (sigtimedwait(&blocked, NULL, &zero) < 0 && errno == EINTR) {}
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = err;
    if (n > 0) { consume(&w->output, (size_t)n); return 0; }
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    return -1;
}

int wire_next(struct wire *w, struct frame *frame)
{
    struct bytes *b = &w->input;
    if (bytes_size(b) < HEADER) return 0;
    const unsigned char *p = b->data + b->start;
    uint32_t n, rev;
    memcpy(&n, p + 4, 4);
    memcpy(&rev, p + 8, 4);
    n = ntohl(n);
    if (p[0] == 'V' && p[1] == 'S' && p[2] != VS_PROTOCOL) { errno = EPROTONOSUPPORT; return -1; }
    if (p[0] != 'V' || p[1] != 'S' || p[3] < OPEN || p[3] > FAILURE || n > VS_TEXT_MAX ||
        (p[3] == OPEN && n > VS_PATH_MAX)) {
        errno = EPROTO;
        return -1;
    }
    if (bytes_size(b) < HEADER + n) return 0;
    if (memchr(p + HEADER, 0, n)) { errno = EPROTO; return -1; }
    char *body = malloc((size_t)n + 1);
    if (!body) return -1;
    memcpy(body, p + HEADER, n);
    body[n] = 0;
    *frame = (struct frame){(enum message)p[3], ntohl(rev), body, n};
    consume(b, HEADER + n);
    return 1;
}

/* UTF-8 scalar values, with one consistent LF or CRLF convention. */
int text_valid(const char *text, size_t length)
{
    const unsigned char *s = (const unsigned char *)text;
    int ending = 0;
    if (length > VS_TEXT_MAX) return 0;
    for (size_t i = 0; i < length;) {
        unsigned c = s[i++];
        if (!c) return 0;
        if (c == '\r' && (i == length || s[i] != '\n')) return 0;
        if (c == '\n') {
            int style = i >= 2 && s[i - 2] == '\r' ? 2 : 1;
            if (ending && style != ending) return 0;
            ending = style;
        }
        if (c < 0x80) continue;
        unsigned extra, min, value;
        if (c >= 0xc2 && c <= 0xdf) { extra = 1; min = 0x80; value = c & 31; }
        else if (c >= 0xe0 && c <= 0xef) { extra = 2; min = 0x800; value = c & 15; }
        else if (c >= 0xf0 && c <= 0xf4) { extra = 3; min = 0x10000; value = c & 7; }
        else return 0;
        if (length - i < extra) return 0;
        for (unsigned j = 0; j < extra; ++j) {
            unsigned next = s[i++];
            if ((next & 0xc0) != 0x80) return 0;
            value = (value << 6) | (next & 63);
        }
        if (value < min || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return 0;
    }
    return 1;
}

int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags == -1 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int write_all(int fd, const void *data, size_t len)
{
    const unsigned char *p = data;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int target_parse(const char *spec, struct target *t)
{
    const char *sep = strstr(spec, ":/"), *host = spec, *end, *port = NULL;
    if (!sep || strlen(sep + 1) > VS_PATH_MAX || strpbrk(spec, "\r\n\t")) return -1;
    if (*host == '[') {
        end = strchr(++host, ']');
        if (!end || end >= sep || (end + 1 != sep && end[1] != ':')) return -1;
        if (end + 1 < sep) port = end + 2;
    } else {
        end = memchr(host, ':', (size_t)(sep - host));
        if (end) port = end + 1; else end = sep;
    }
    size_t h = (size_t)(end - host);
    if (!h || h >= sizeof(t->host)) return -1;
    memcpy(t->host, host, h);
    t->host[h] = 0;
    size_t n = port ? (size_t)(sep - port) : strlen(VS_PORT);
    if (!n || n >= sizeof(t->port)) return -1;
    memcpy(t->port, port ? port : VS_PORT, n);
    t->port[n] = 0;
    if (strspn(t->port, "0123456789") != n || atoi(t->port) < 1 || atoi(t->port) > 65535)
        return -1;
    strcpy(t->path, sep + 1);
    return 0;
}

static int socket_for(const char *host, const char *port, int listener, unsigned *bound)
{
    struct addrinfo hints = {0}, *addresses;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    if (getaddrinfo(host, port, &hints, &addresses)) { errno = EINVAL; return -1; }
    int fd = socket(addresses->ai_family, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
    if (fd < 0 || nonblocking(fd) < 0) goto fail;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (listener) {
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, addresses->ai_addr, addresses->ai_addrlen) < 0 || listen(fd, VS_CLIENTS) < 0)
            goto fail;
        struct sockaddr_storage ss;
        socklen_t size = sizeof(ss);
        char service[16];
        if (getsockname(fd, (struct sockaddr *)&ss, &size) < 0 ||
            getnameinfo((struct sockaddr *)&ss, size, NULL, 0, service, sizeof(service), NI_NUMERICSERV))
            goto fail;
        *bound = (unsigned)atoi(service);
    } else if (connect(fd, addresses->ai_addr, addresses->ai_addrlen) < 0 && errno != EINPROGRESS) {
        goto fail;
    }
    freeaddrinfo(addresses);
    return fd;
fail: {
        int err = errno;
        if (fd >= 0) close(fd);
        freeaddrinfo(addresses);
        errno = err;
        return -1;
    }
}

int tcp_connect(const char *host, const char *port) { return socket_for(host, port, 0, NULL); }
int tcp_finish_connect(int fd)
{
    int err = 0;
    socklen_t n = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &n) < 0) return -1;
    if (err) { errno = err; return -1; }
    return 0;
}

int tcp_listen(const char *host, const char *port, unsigned *bound)
{
    return socket_for(host, port, 1, bound);
}
