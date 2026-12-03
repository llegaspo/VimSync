#include "server.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;
static void stop(int sig) { (void)sig; stopping = 1; }

static void usage(FILE *out)
{
    fprintf(out, "Usage: vimsync-server [-b IP] [-p PORT] DIRECTORY\n"
                 "Defaults: 127.0.0.1, TCP port %s. Port 0 selects a free port.\n", VS_PORT);
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1", *port = VS_PORT;
    int opt;
    while ((opt = getopt(argc, argv, "b:p:h")) != -1) {
        switch (opt) {
        case 'b': host = optarg; break;
        case 'p': port = optarg; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (argc - optind != 1 || !*port || strlen(port) > 5 ||
        strspn(port, "0123456789") != strlen(port) || atoi(port) > 65535) {
        usage(stderr); return 2;
    }
    char root[PATH_MAX];
    if (!realpath(argv[optind], root)) { perror("Shared directory"); return 1; }
    int dir = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0 || flock(dir, LOCK_EX | LOCK_NB) < 0) { perror("Lock shared directory"); return 1; }
    unsigned bound;
    int listener = tcp_listen(host, port, &bound);
    if (listener < 0) { perror("TCP listener"); close(dir); return 1; }
    struct sigaction act = {.sa_handler = stop};
    sigemptyset(&act.sa_mask);
    sigaction(SIGTERM, &act, NULL);
    sigaction(SIGINT, &act, NULL);
    struct server s;
    server_init(&s, dir, root, listener);
    printf("VimSync listening on %s port %u, serving %s\n", host, bound, root);
    fflush(stdout);
    int rc = 0;
    while (!stopping) {
        if (server_step(&s, 250) < 0) { perror("Server"); rc = 1; break; }
    }
    server_close(&s);
    close(listener);
    close(dir);
    return rc;
}
