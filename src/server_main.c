/*
 * server_main.c - the vimsync-server program.
 *
 *   vimsync-server [-b IP] [-p PORT] DIRECTORY
 *
 * Shares the files in DIRECTORY with every editor that connects.
 */
#include <fcntl.h>
#include <limits.h> /* PATH_MAX */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h> /* flock() */
#include <unistd.h>

#include "server.h"

/* Set by the signal handler when the user presses Ctrl-C (or the system
 * sends SIGTERM). A signal handler should only touch a variable like this. */
static volatile sig_atomic_t stop_requested = 0;

static void on_stop_signal(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static void print_usage(FILE *out)
{
    fprintf(out,
            "Usage: vimsync-server [-b IP] [-p PORT] DIRECTORY\n"
            "Defaults: 127.0.0.1, TCP port %s. Port 0 selects a free port.\n",
            DEFAULT_PORT);
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    const char *port = DEFAULT_PORT;

    /* Read the -b, -p and -h options. */
    int option;
    while ((option = getopt(argc, argv, "b:p:h")) != -1) {
        if (option == 'b') {
            host = optarg;
        } else if (option == 'p') {
            port = optarg;
        } else if (option == 'h') {
            print_usage(stdout);
            return 0;
        } else {
            print_usage(stderr);
            return 2;
        }
    }

    /* We need exactly one folder, and a port from 0 to 65535. */
    bool one_folder = (argc - optind == 1);
    int port_value = port_number(port);
    if (!one_folder || port_value < 0 || port_value > 65535) {
        print_usage(stderr);
        return 2;
    }

    /* Turn the folder into an absolute path with no symlinks in it, since
     * clients have to send absolute paths that start with it. */
    char root_path[PATH_MAX];
    if (realpath(argv[optind], root_path) == NULL) {
        perror("Shared directory");
        return 1;
    }

    /* Lock the folder so a second server can't share it at the same time.
     * Two servers writing the same files would overwrite each other. */
    int root_fd = open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0 || flock(root_fd, LOCK_EX | LOCK_NB) < 0) {
        perror("Lock shared directory");
        return 1;
    }

    unsigned bound_port;
    int listen_fd = listen_for_clients(host, port, &bound_port);
    if (listen_fd < 0) {
        perror("TCP listener");
        close(root_fd);
        return 1;
    }

    /* Ctrl-C and SIGTERM ask the main loop to stop cleanly. */
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_stop_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    struct server server;
    server_init(&server, root_fd, root_path, listen_fd);

    /* The test suite reads this exact line to learn the port. */
    printf("VimSync listening on %s port %u, serving %s\n", host, bound_port, root_path);
    fflush(stdout);

    /* Wake up at least every 250 ms to check stop_requested. */
    int exit_code = 0;
    while (!stop_requested) {
        if (server_poll_once(&server, 250) < 0) {
            perror("Server");
            exit_code = 1;
            break;
        }
    }

    server_shutdown(&server);
    close(listen_fd);
    close(root_fd);
    return exit_code;
}
