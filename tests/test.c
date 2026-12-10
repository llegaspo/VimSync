/*
 * test.c - the VimSync test suite.
 *
 * It tests the real programs, not just single functions:
 *   1. small unit checks (message framing, address parsing, UTF-8)
 *   2. the launcher starts Vim with our commands available
 *   3. fake clients talk to a real server (conflicts, backups, bad paths...)
 *   4. two real Vims type into each other through the server
 *   5. emptying the file in Vim, then restarting the server
 *   6. we pretend to be the server to test tricky timing in the plugin
 *      (late SAVED, slow :w, lost connection, the 10 s limit of :w)
 *
 * The editors run in pseudo-terminals (forkpty), so we can "type" into
 * them by writing keys to the terminal. To look inside an editor, we
 * make it run :call writefile(...) to write something to a "probe" file,
 * then read that file.
 *
 * Usage (the Makefile runs this for you):
 *   test-suite build/vimsync-server
 * The launcher (build/vimsync) and the plugin (build/vim/...) must be
 * built next to the server. Everything talks over TCP on 127.0.0.1.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "network.h"
#include "protocol.h"

#define TIMEOUT_MS 6000 /* how long we wait for anything before failing */

/* Test files */
static char root[] = "/tmp/vimsync-test-XXXXXX"; /* the shared folder (mkdtemp fills in XXXXXX) */
static char shared[256];                         /* "<root>/shared notes.txt" */
static char other[256];                          /* "<root>/other" */
static char port[16];                            /* the server's port */

/* Programs under test */
static char server_program[PATH_MAX];
static char launcher_program[PATH_MAX];

/* Running child processes */
static pid_t server_pid;
static pid_t editor_pids[2];
static int terminal_fd[2] = {-1, -1};      /* our side of each editor's terminal */
static char terminal_output[2][2048];      /* the last bit of each editor's screen output */

/* ------------------------------------------------------------------------
 * Basic helpers
 * ------------------------------------------------------------------------ */

/* Read whatever the editors printed, keeping only the last ~2 KB, so we
 * can show it if a test fails. This also keeps their terminals from
 * filling up and blocking. */
static void read_editor_output(void)
{
    for (int i = 0; i < 2; i++) {
        if (terminal_fd[i] < 0) {
            continue;
        }
        char chunk[sizeof(terminal_output[i]) - 1];
        ssize_t count;
        while ((count = read(terminal_fd[i], chunk, sizeof(chunk))) > 0) {
            size_t used = strlen(terminal_output[i]);
            size_t room = sizeof(chunk) - (size_t)count;
            if (used > room) {
                /* Throw away the oldest output to make room. */
                memmove(terminal_output[i], terminal_output[i] + used - room, room);
                used = room;
            }
            memcpy(terminal_output[i] + used, chunk, (size_t)count);
            terminal_output[i][used + (size_t)count] = '\0';
        }
    }
}

/* Runs at exit: kill any editors and the server we started. */
static void stop_children(void)
{
    for (int i = 0; i < 2; i++) {
        if (editor_pids[i] > 0) {
            kill(editor_pids[i], SIGKILL);
            waitpid(editor_pids[i], NULL, 0);
            editor_pids[i] = 0;
        }
    }
    if (server_pid > 0) {
        kill(server_pid, SIGCONT); /* in case a test paused it */
        kill(server_pid, SIGTERM);
        waitpid(server_pid, NULL, 0);
        server_pid = 0;
    }
}

static void fail(const char *what, int line)
{
    fprintf(stderr, "\nFAIL at test.c:%d: %s (errno %d: %s)\nFixtures: %s\n",
            line, what, errno, strerror(errno), root);
    read_editor_output();
    for (int i = 0; i < 2; i++) {
        if (terminal_fd[i] >= 0) {
            fputs(terminal_output[i], stderr);
        }
    }
    exit(1);
}

/* CHECK(x): stop the tests if x is false, and say which line failed. */
#define CHECK(expr) do { if (!(expr)) fail(#expr, __LINE__); } while (0)

static void sleep_ms(int ms)
{
    read_editor_output();
    struct timespec duration;
    duration.tv_sec = ms / 1000;
    duration.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&duration, NULL);
}

static void write_file(const char *path, const char *text)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0640);
    CHECK(fd >= 0 && write_all(fd, text, strlen(text)) == 0 && close(fd) == 0);
}

/* Returns the file's contents (malloc'd), or NULL if it doesn't exist. */
static char *read_file(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return NULL;
    }
    CHECK(fseek(file, 0, SEEK_END) == 0);
    long size = ftell(file);
    CHECK(size >= 0 && fseek(file, 0, SEEK_SET) == 0);
    char *text = calloc((size_t)size + 1, 1);
    CHECK(text != NULL && fread(text, 1, (size_t)size, file) == (size_t)size);
    fclose(file);
    return text;
}

static int file_equals(const char *path, const char *expected)
{
    char *text = read_file(path);
    int same = text != NULL && strcmp(text, expected) == 0;
    free(text);
    return same;
}

/* Wait until the file holds exactly `expected`. */
static void wait_for_file(const char *path, const char *expected)
{
    int64_t give_up_at = current_time_ms() + TIMEOUT_MS;
    while (current_time_ms() < give_up_at) {
        if (file_equals(path, expected)) {
            return;
        }
        sleep_ms(15);
    }
    char *text = read_file(path);
    fprintf(stderr, "Expected %s to contain <%s>, got <%s>\n",
            path, expected, text != NULL ? text : "(missing)");
    free(text);
    fail("file convergence", __LINE__);
}

/* poll() one file descriptor. Returns >0 if ready, 0 on timeout. */
static int wait_for_fd(int fd, short events, int timeout_ms)
{
    struct pollfd pfd = {.fd = fd, .events = events};
    return poll(&pfd, 1, timeout_ms);
}

/* ------------------------------------------------------------------------
 * The server
 * ------------------------------------------------------------------------ */

static void start_server(void)
{
    int output[2];
    CHECK(pipe(output) == 0);

    server_pid = fork();
    CHECK(server_pid >= 0);
    if (server_pid == 0) {
        /* Child process: run the real server on a free port ("-p 0"). Its
         * first line of output tells us which port it got. */
        close(output[0]);
        dup2(output[1], STDOUT_FILENO);
        close(output[1]);
        execl(server_program, server_program, "-p", "0", root, (char *)NULL);
        _exit(126);
    }

    /* Parent process: read the port. */
    close(output[1]);
    CHECK(wait_for_fd(output[0], POLLIN, TIMEOUT_MS) > 0);
    FILE *server_output = fdopen(output[0], "r");
    char line[512];
    unsigned bound_port;
    CHECK(server_output != NULL && fgets(line, sizeof(line), server_output) != NULL);
    CHECK(sscanf(line, "VimSync listening on 127.0.0.1 port %u", &bound_port) == 1);
    snprintf(port, sizeof(port), "%u", bound_port);
    fclose(server_output);
}

static void stop_server(void)
{
    CHECK(kill(server_pid, SIGTERM) == 0 && waitpid(server_pid, NULL, 0) == server_pid);
    server_pid = 0;
}

/* A new TCP connection to the server. */
static int new_client_socket(void)
{
    int fd = connect_to_server("127.0.0.1", port);
    CHECK(fd >= 0 && set_nonblocking(fd) == 0);
    return fd;
}

/* ------------------------------------------------------------------------
 * Fake clients that speak the protocol directly
 * ------------------------------------------------------------------------ */

struct test_client {
    int fd;
    struct connection conn;
};

/* Send one message and wait until all of it has been sent. */
static void send_now(struct test_client *client, enum message_type type, uint32_t revision, const char *text)
{
    CHECK(queue_message(&client->conn, type, revision, text) == 0);
    while (client->conn.outgoing.length > 0) {
        CHECK(wait_for_fd(client->fd, POLLOUT, TIMEOUT_MS) > 0);
        CHECK(send_bytes(&client->conn, client->fd) == 0);
    }
}

/* Wait for the next message and check it. text == NULL means "any text". */
static void expect_message(struct test_client *client, enum message_type type, uint32_t revision, const char *text)
{
    struct message msg;
    int result;
    int64_t give_up_at = current_time_ms() + TIMEOUT_MS;
    while ((result = next_message(&client->conn, &msg)) == 0) {
        CHECK(current_time_ms() < give_up_at && wait_for_fd(client->fd, POLLIN, TIMEOUT_MS) > 0);
        CHECK(receive_bytes(&client->conn, client->fd) == 0);
    }
    CHECK(result == 1);

    bool wrong = msg.type != type ||
                 msg.revision != revision ||
                 (text != NULL && strcmp(text, msg.text) != 0);
    if (wrong) {
        fprintf(stderr, "Received type %d, revision %u, text %.120s\n", msg.type, msg.revision, msg.text);
        fail("unexpected frame", __LINE__);
    }
    free(msg.text);
}

/* Connect, OPEN `path`, and expect its text at the given revision. */
static struct test_client join_document(const char *path, uint32_t revision, const char *initial_text)
{
    struct test_client client = {.fd = new_client_socket()};
    send_now(&client, MSG_OPEN, 0, path);
    expect_message(&client, MSG_STATE, revision, initial_text);
    return client;
}

static void close_client(struct test_client *client)
{
    close(client->fd);
    connection_free(&client->conn);
}

/* The server must refuse to open `path`. */
static void expect_open_rejected(const char *path)
{
    struct test_client client = {.fd = new_client_socket()};
    send_now(&client, MSG_OPEN, 0, path);
    expect_message(&client, MSG_FAILURE, 0, NULL);
    close_client(&client);
}

/* ------------------------------------------------------------------------
 * Test 1: small unit checks
 * ------------------------------------------------------------------------ */

static void test_protocol_and_parsing(void)
{
    /* Address parsing */
    struct address address;
    CHECK(parse_address("[::1]:2345:/two words", &address) == 0);
    CHECK(strcmp(address.host, "::1") == 0);
    CHECK(strcmp(address.port, "2345") == 0);
    CHECK(strcmp(address.path, "/two words") == 0);
    CHECK(parse_address("127.0.0.1:/x", &address) == 0 && strcmp(address.port, DEFAULT_PORT) == 0);
    CHECK(parse_address("127.0.0.1:99999:/x", &address) < 0); /* port too big */
    CHECK(parse_address("host:relative", &address) < 0);      /* no absolute path */

    /* Text checks */
    CHECK(is_valid_text("é\r\n", 4));
    CHECK(is_valid_text("", 0));
    CHECK(!is_valid_text("\xc0\x80", 2));     /* overlong encoding */
    CHECK(!is_valid_text("\xed\xa0\x80", 3)); /* UTF-16 surrogate */
    CHECK(!is_valid_text("x\0y", 3));         /* NUL byte */
    CHECK(!is_valid_text("a\nb\r\n", 5));     /* mixed line endings */

    /* A message that arrives one byte at a time is only complete at the end. */
    struct connection conn = {0};
    const unsigned char raw[] = {'V', 'S', 1, MSG_EDIT, 0, 0, 0, 3, 0, 0, 0, 7, 'a', 'b', 'c'};
    struct message msg;
    for (size_t i = 0; i < sizeof(raw); i++) {
        CHECK(queue_append(&conn.incoming, raw + i, 1) == 0);
        int complete = (i == sizeof(raw) - 1);
        CHECK(next_message(&conn, &msg) == complete);
    }
    CHECK(msg.type == MSG_EDIT && msg.revision == 7 && strcmp(msg.text, "abc") == 0);
    free(msg.text);

    /* Two messages that arrive glued together come out as two. */
    CHECK(queue_append(&conn.incoming, raw, sizeof(raw)) == 0);
    CHECK(queue_append(&conn.incoming, raw, sizeof(raw)) == 0);
    CHECK(next_message(&conn, &msg) == 1);
    free(msg.text);
    CHECK(next_message(&conn, &msg) == 1);
    free(msg.text);

    /* A header that claims a 4 GB text is rejected straight away. */
    unsigned char huge[] = {'V', 'S', 1, MSG_EDIT, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0};
    CHECK(queue_append(&conn.incoming, huge, sizeof(huge)) == 0);
    CHECK(next_message(&conn, &msg) < 0);
    connection_free(&conn);

    puts("PASS protocol framing, size limits, endpoint parsing and UTF-8");
}

/* ------------------------------------------------------------------------
 * Test 3: the server, with fake clients
 * ------------------------------------------------------------------------ */

static void test_server(void)
{
    struct test_client a = join_document(shared, 1, "start\n");
    struct test_client b = join_document(shared, 1, "start\n");
    struct test_client isolated = join_document(other, 1, "another file\n");

    /* a saves first. b's edit is still based on revision 1, but it wins
     * anyway (last writer wins) and a gets b's text. */
    send_now(&a, MSG_EDIT, 1, "first writer\n");
    expect_message(&a, MSG_SAVED, 2, "first writer\n");
    expect_message(&b, MSG_STATE, 2, "first writer\n");
    send_now(&b, MSG_EDIT, 1, "second writer\n");
    expect_message(&a, MSG_STATE, 3, "second writer\n");
    expect_message(&b, MSG_SAVED, 3, "second writer\n");
    CHECK(file_equals(shared, "second writer\n"));
    CHECK(file_equals(other, "another file\n"));
    CHECK(wait_for_fd(isolated.fd, POLLIN, 100) == 0); /* other documents aren't disturbed */

    /* The replaced text was kept as "previous" and as one conflict copy. */
    char history[512];
    char path[1024];
    snprintf(history, sizeof(history), "%s/.vimsync-history/shared notes.txt", root);
    snprintf(path, sizeof(path), "%s/previous", history);
    CHECK(file_equals(path, "first writer\n"));
    DIR *dir = opendir(history);
    CHECK(dir != NULL);
    int conflicts = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "conflict-", 9) == 0) {
            snprintf(path, sizeof(path), "%s/%s", history, entry->d_name);
            CHECK(file_equals(path, "first writer\n"));
            conflicts++;
        }
    }
    closedir(dir);
    CHECK(conflicts == 1);

    /* Someone joining later gets the current revision. Sending the same
     * text again gets a SAVED, and nobody else hears about it. */
    struct test_client late = join_document(shared, 3, "second writer\n");
    send_now(&late, MSG_EDIT, 3, "second writer\n");
    expect_message(&late, MSG_SAVED, 3, "second writer\n");
    CHECK(wait_for_fd(a.fd, POLLIN, 80) == 0);

    /* The biggest allowed text works. */
    char *big = malloc(MAX_TEXT_SIZE + 1);
    CHECK(big != NULL);
    memset(big, 'z', MAX_TEXT_SIZE);
    big[MAX_TEXT_SIZE] = '\0';
    send_now(&a, MSG_EDIT, 3, big);
    expect_message(&a, MSG_SAVED, 4, big);
    expect_message(&b, MSG_STATE, 4, big);
    expect_message(&late, MSG_STATE, 4, big);
    free(big);

    /* UTF-8, CRLF line endings and no final newline all work. */
    send_now(&b, MSG_EDIT, 4, "mañana\r\nlast");
    expect_message(&a, MSG_STATE, 5, "mañana\r\nlast");
    expect_message(&b, MSG_SAVED, 5, "mañana\r\nlast");
    expect_message(&late, MSG_STATE, 5, "mañana\r\nlast");

    /* Saving kept the file's permissions. */
    struct stat info;
    CHECK(stat(shared, &info) == 0 && (info.st_mode & 0777) == 0640);

    /* An edit based on a revision that doesn't exist yet is refused. */
    send_now(&late, MSG_EDIT, 6, "future");
    expect_message(&late, MSG_FAILURE, 0, NULL);
    close_client(&late);

    /* Another program changed the file: the server must not overwrite it,
     * and everyone on that file gets disconnected. */
    write_file(shared, "external\n");
    send_now(&a, MSG_EDIT, 5, "accidental overwrite");
    expect_message(&a, MSG_FAILURE, 0, NULL);
    expect_message(&b, MSG_FAILURE, 0, NULL);
    CHECK(file_equals(shared, "external\n"));
    close_client(&a);
    close_client(&b);
    close_client(&isolated);

    /* Rejoining loads the new disk version as a fresh revision 1. */
    struct test_client reopened = join_document(shared, 1, "external\n");
    close_client(&reopened);

    /* Paths the server must refuse. */
    expect_open_rejected("/outside/file");
    snprintf(path, sizeof(path), "%s/../shared notes.txt", root);
    expect_open_rejected(path);
    snprintf(path, sizeof(path), "%s/link", root);
    CHECK(symlink(shared, path) == 0);
    expect_open_rejected(path); /* symlink to a file */
    snprintf(path, sizeof(path), "%s/alias", root);
    CHECK(symlink(root, path) == 0);
    snprintf(path, sizeof(path), "%s/alias/shared notes.txt", root);
    expect_open_rejected(path); /* path through a symlinked folder */
    snprintf(path, sizeof(path), "%s/previous", history);
    expect_open_rejected(path); /* our own history files */
    snprintf(path, sizeof(path), "%s/binary", root);
    int fd = open(path, O_WRONLY | O_CREAT, 0600);
    CHECK(fd >= 0 && write_all(fd, "x\0y", 3) == 0 && close(fd) == 0);
    expect_open_rejected(path); /* not text */

    /* If the history folder can't be made, the edit fails and nothing is
     * overwritten. */
    snprintf(path, sizeof(path), "%s/sub", root);
    CHECK(mkdir(path, 0700) == 0);
    snprintf(path, sizeof(path), "%s/sub/empty.txt", root);
    write_file(path, "");
    struct test_client empty = join_document(path, 1, "");
    char blocked[512];
    snprintf(blocked, sizeof(blocked), "%s/sub/.vimsync-history", root);
    write_file(blocked, "occupied"); /* a file where the folder should go */
    send_now(&empty, MSG_EDIT, 1, "unsaved");
    expect_message(&empty, MSG_FAILURE, 0, NULL);
    CHECK(file_equals(path, ""));
    CHECK(file_equals(blocked, "occupied"));
    close_client(&empty);

    puts("PASS concurrent writers, backups, late join, isolation, persistence and rejected files");
}

/* ------------------------------------------------------------------------
 * Real editors
 * ------------------------------------------------------------------------ */

/*
 * Start Vim number `index` (0 or 1) in a pseudo-terminal, through the
 * launcher (build/vimsync), the same way a user would.
 *   connect - 1: give the launcher the shared file's address
 *             0: just start Vim with the plugin loaded
 */
static void start_editor(int index, int connect)
{
    char address[400];
    char probe_path[512];
    snprintf(address, sizeof(address), "127.0.0.1:%s:%s", port, shared);
    snprintf(probe_path, sizeof(probe_path), "%s/editor-%d", root, index);

    struct winsize size = {.ws_row = 24, .ws_col = 120};
    pid_t pid = forkpty(&terminal_fd[index], NULL, NULL, &size);
    CHECK(pid >= 0);

    if (pid == 0) {
        /* Child process: set up the environment and become Vim. */
        setenv("TERM", "xterm", 1);
        /* VIMINIT replaces the user's vimrc, so their settings can't
         * change what we test. */
        setenv("VIMINIT", "set nomore shortmess+=I noshowmode noruler laststatus=0 viminfofile=NONE", 1);
        /* Keep drafts (TMPDIR) and Vim's own files (HOME, so ~/.vim isn't
         * the user's) inside the test folder. */
        setenv("TMPDIR", root, 1);
        setenv("HOME", root, 1);
        setenv("VS_TEST_PROBE", probe_path, 1);

        execl(launcher_program, launcher_program, connect ? address : NULL, (char *)NULL);
        _exit(126);
    }

    editor_pids[index] = pid;
    terminal_output[index][0] = '\0';
    CHECK(set_nonblocking(terminal_fd[index]) == 0);
    CHECK(fcntl(terminal_fd[index], F_SETFD, FD_CLOEXEC) == 0);
}

/* "Type" keys into editor `index`. "\033" is Escape and "\r" is Enter. */
static void type_keys(int index, const char *keys)
{
    CHECK(write_all(terminal_fd[index], keys, strlen(keys)) == 0);
}

/* Keep typing `command` (which should write the editor's probe file)
 * until the probe file holds `expected`. */
static void wait_for_probe(int index, const char *command, const char *expected)
{
    char path[400];
    snprintf(path, sizeof(path), "%s/editor-%d", root, index);
    unlink(path);

    int64_t give_up_at = current_time_ms() + TIMEOUT_MS;
    do {
        type_keys(index, command);
        for (int i = 0; i < 10; i++) {
            sleep_ms(15);
            if (file_equals(path, expected)) {
                return;
            }
        }
    } while (current_time_ms() < give_up_at);

    char *text = read_file(path);
    fprintf(stderr, "Editor %d: expected <%s>, got <%s>\n",
            index, expected, text != NULL ? text : "(missing)");
    free(text);
    fail("editor probe", __LINE__);
}

/* Wait until the editor's current buffer holds `lines` (joined with \n). */
static void expect_buffer(int index, const char *lines)
{
    wait_for_probe(index, ":call writefile(getline(1,'$'), $VS_TEST_PROBE, 'b')\r", lines);
}

/* The editor must exit by itself with status 0. */
static void wait_for_editor_exit(int index)
{
    int64_t give_up_at = current_time_ms() + TIMEOUT_MS;
    int status;
    pid_t pid;
    do {
        pid = waitpid(editor_pids[index], &status, WNOHANG);
        if (pid != 0) {
            break;
        }
        sleep_ms(10);
    } while (current_time_ms() < give_up_at);

    if (pid != editor_pids[index] || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "Editor %d waitpid=%ld, status=%d\n", index, (long)pid, pid > 0 ? status : -1);
        fail("editor exit", __LINE__);
    }
    editor_pids[index] = 0;
    close(terminal_fd[index]);
    terminal_fd[index] = -1;
}

/* ------------------------------------------------------------------------
 * Test 4: two editors editing the same file
 * ------------------------------------------------------------------------ */

static void test_two_editors(void)
{
    write_file(shared, "seed\r\nlast");
    start_editor(0, 1);
    start_editor(1, 1);
    expect_buffer(0, "seed\nlast");
    expect_buffer(1, "seed\nlast");

    /* Typing in Insert mode shows up on disk and in the other editor
     * while we are still in Insert mode. */
    type_keys(0, "gg0iLIVE ");
    wait_for_file(shared, "LIVE seed\r\nlast");
    expect_buffer(1, "LIVE seed\nlast");
    type_keys(0, "\033");

    /* A Normal-mode command (delete a line) works too. */
    type_keys(1, "Gdd");
    wait_for_file(shared, "LIVE seed");
    expect_buffer(0, "LIVE seed");

    /* Editor 0 switches to its other tab; the shared buffer still gets
     * updates in the background. */
    type_keys(0, ":tabprevious\riunrelated\033");
    type_keys(1, "ggA!\033");
    wait_for_file(shared, "LIVE seed!");
    expect_buffer(0, "unrelated");
    type_keys(0, ":tabnext\r");
    expect_buffer(0, "LIVE seed!");

    /* Pause the server, so both editors send an edit based on the same
     * revision before it can accept either. */
    struct test_client observer = join_document(shared, 4, "LIVE seed!");
    CHECK(kill(server_pid, SIGSTOP) == 0);
    int status;
    CHECK(waitpid(server_pid, &status, WUNTRACED) == server_pid && WIFSTOPPED(status));
    type_keys(0, "gg0CAlice\033");
    type_keys(1, "gg0CBen\033");
    const char *status_probe = ":call writefile([luaeval('VimSync.status()')[-6:]], $VS_TEST_PROBE, 'b')\r";
    wait_for_probe(0, status_probe, "saving");
    wait_for_probe(1, status_probe, "saving");
    CHECK(kill(server_pid, SIGCONT) == 0);

    /* Both edits are saved one after the other. Whichever came last wins,
     * and both editors end up showing it. */
    expect_message(&observer, MSG_STATE, 5, NULL);
    expect_message(&observer, MSG_STATE, 6, NULL);
    const char *winner = file_equals(shared, "Alice") ? "Alice" : "Ben";
    CHECK(file_equals(shared, winner));
    expect_buffer(0, winner);
    expect_buffer(1, winner);
    /* Careful: the winner's own editor shows the winning text right away,
     * because it typed it, even before it has read the server's replies.
     * If we typed more now, those late replies would (correctly) replace
     * the new typing. So wait until both editors have caught up. (The
     * status may now end with " | recovery <draft file>", so look for
     * "synced" anywhere in it instead of at the end.) */
    const char *synced_probe =
        ":call writefile([matchstr(luaeval('VimSync.status()'), 'synced')], $VS_TEST_PROBE, 'b')\r";
    wait_for_probe(0, synced_probe, "synced");
    wait_for_probe(1, synced_probe, "synced");
    close_client(&observer);

    /* ":wq" saves before closing the shared tab (the unrelated tab stays). */
    char final_text[64];
    char quit_text[80];
    snprintf(final_text, sizeof(final_text), "%s final", winner);
    snprintf(quit_text, sizeof(quit_text), "%s on exit", final_text);
    type_keys(0, "A final\033:wq\r");
    wait_for_file(shared, final_text);
    expect_buffer(1, final_text);
    type_keys(0, ":qa!\r");
    wait_for_editor_exit(0);

    /* Quitting right after typing still sends the edit first. */
    type_keys(1, "A on exit\033:qa!\r");
    wait_for_editor_exit(1);
    CHECK(file_equals(shared, quit_text));

    puts("PASS two editor processes: live Insert mode, Normal mode, concurrent replacements, background buffer and immediate quit");
}

/* ------------------------------------------------------------------------
 * Test 5: emptying the file
 * ------------------------------------------------------------------------ */

/* Deleting every line (ggdG) must leave an EMPTY file, like Vim's own :w
 * after deleting every line, and it must still be empty after the server
 * restarts. Needs a running server; leaves a (restarted) one running. */
static void test_empty_file(void)
{
    const char *synced_probe =
        ":call writefile([matchstr(luaeval('VimSync.status()'), 'synced')], $VS_TEST_PROBE, 'b')\r";

    /* Editor 0 deletes every line; editor 1 sees an empty buffer. */
    write_file(shared, "delete me\n");
    start_editor(0, 1);
    start_editor(1, 1);
    expect_buffer(0, "delete me");
    expect_buffer(1, "delete me");
    type_keys(0, "ggdG");
    wait_for_file(shared, "");
    expect_buffer(1, "");

    /* Whoever types next still gets the line break at the end of the
     * line, like in any other Vim file. */
    type_keys(1, "iworld\033");
    wait_for_file(shared, "world\n");
    expect_buffer(0, "world");

    /* ":wq" right after deleting everything saves an empty file. */
    type_keys(0, "ggdG:wq\r");
    wait_for_file(shared, "");
    expect_buffer(1, "");
    type_keys(0, ":qa!\r");
    type_keys(1, ":qa!\r");
    wait_for_editor_exit(0);
    wait_for_editor_exit(1);

    /* The empty file is still empty after a server restart. */
    stop_server();
    start_server();
    struct test_client rejoined = join_document(shared, 1, "");
    close_client(&rejoined);

    /* Two cases that look like "deleted everything" but aren't. First: a
     * file without a final line break ("x"). "S" empties the line, then
     * "o" makes two empty lines. That is a file holding one line break,
     * and it must be sent. */
    write_file(shared, "x");
    start_editor(0, 1);
    expect_buffer(0, "x");
    type_keys(0, "S\033");
    wait_for_file(shared, "");
    type_keys(0, "o\033");
    wait_for_file(shared, "\n");

    /* Second: just opening a file that holds one line break must not
     * change it (nobody hears about an edit). */
    struct test_client observer = join_document(shared, 3, "\n");
    start_editor(1, 1);
    wait_for_probe(1, synced_probe, "synced");
    CHECK(wait_for_fd(observer.fd, POLLIN, 300) == 0);
    CHECK(file_equals(shared, "\n"));
    close_client(&observer);
    type_keys(0, ":qa!\r");
    type_keys(1, ":qa!\r");
    wait_for_editor_exit(0);
    wait_for_editor_exit(1);

    puts("PASS emptying the file in Vim, typing after it, rejoining after a server restart, and one-line-break files");
}

/* ------------------------------------------------------------------------
 * Test 6: we play the server, to control exactly when messages arrive
 * ------------------------------------------------------------------------ */

/* Is there a vimsync-draft-* file in the test folder holding `text`? */
static int draft_exists(const char *text)
{
    DIR *dir = opendir(root);
    CHECK(dir != NULL);
    struct dirent *entry;
    int found = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "vimsync-draft-", 14) != 0) {
            continue;
        }
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", root, entry->d_name);
        if (file_equals(path, text)) {
            found = 1;
        }
    }
    closedir(dir);
    return found;
}

/* Start editor 0 with US as its "server", and send it `text` as the
 * file (revision 1). Returns our end of the connection. */
static struct test_client start_editor_with_fake_server(const char *text, const char *lines)
{
    unsigned bound_port;
    int listen_fd = listen_for_clients("127.0.0.1", "0", &bound_port);
    CHECK(listen_fd >= 0);
    snprintf(port, sizeof(port), "%u", bound_port);
    start_editor(0, 1);
    CHECK(wait_for_fd(listen_fd, POLLIN, TIMEOUT_MS) > 0);
    int fd = accept(listen_fd, NULL, NULL);
    close(listen_fd);
    CHECK(fd >= 0 && set_nonblocking(fd) == 0);
    struct test_client server = {.fd = fd};

    expect_message(&server, MSG_OPEN, 0, shared);
    send_now(&server, MSG_STATE, 1, text);
    expect_buffer(0, lines);
    return server;
}

static void test_delayed_acknowledgement(void)
{
    struct test_client server = start_editor_with_fake_server("base\n", "base");

    /* The user keeps typing while the first edit waits for SAVED. The
     * SAVED for the older text must not erase " two"; it gets sent next. */
    type_keys(0, "A one");
    expect_message(&server, MSG_EDIT, 1, "base one\n");
    type_keys(0, " two\033");
    expect_buffer(0, "base one two");
    send_now(&server, MSG_SAVED, 2, "base one\n");
    expect_message(&server, MSG_EDIT, 2, "base one two\n");

    /* Someone else's text replaces typing we haven't sent: it must be
     * saved to a draft file first. */
    type_keys(0, "A mine\033");
    expect_buffer(0, "base one two mine");
    send_now(&server, MSG_STATE, 3, "from peer\n");
    expect_buffer(0, "from peer");
    CHECK(draft_exists("base one two mine\n"));

    /* Now the server saves our waiting edit after the peer's, so ours wins
     * and is shown again. There is nothing new to send. */
    send_now(&server, MSG_SAVED, 4, "base one two\n");
    expect_buffer(0, "base one two");
    CHECK(wait_for_fd(server.fd, POLLIN, 200) == 0);

    /* ":w" waits until the server has saved our edit, even when the
     * server takes a few seconds to answer. We stay connected, and the
     * buffer is no longer marked as modified. */
    type_keys(0, "A slow\033:w\r");
    expect_message(&server, MSG_EDIT, 4, "base one two slow\n");
    sleep_ms(3000);
    send_now(&server, MSG_SAVED, 5, "base one two slow\n");
    wait_for_probe(0, ":call writefile([string(&modified) . ' ' . matchstr(luaeval('VimSync.status()'), 'synced\\|saving\\|Disconnected')], $VS_TEST_PROBE, 'b')\r",
                   "0 synced");

    /* The connection dies with an edit pending: the editor keeps the text,
     * saves a draft, and marks the buffer as modified. */
    type_keys(0, "A offline\033");
    expect_message(&server, MSG_EDIT, 5, "base one two slow offline\n");
    close_client(&server);
    wait_for_probe(0, ":call writefile([string(&modified) . ' ' . luaeval('VimSync.status()')[0:11]], $VS_TEST_PROBE, 'b')\r",
                   "1 Disconnected");
    expect_buffer(0, "base one two slow offline");
    CHECK(draft_exists("base one two slow offline\n"));

    /* ":write! somewhere" still works after disconnecting. */
    char path[512];
    char command[600];
    snprintf(path, sizeof(path), "%s/offline-copy", root);
    snprintf(command, sizeof(command), ":write! %s\r", path);
    type_keys(0, command);
    wait_for_file(path, "base one two slow offline\n");
    type_keys(0, ":qa!\r");
    wait_for_editor_exit(0);

    puts("PASS delayed acknowledgement, slow :w, displaced unsent draft, connection loss and offline recovery");
}

/* ":w" gives up 10 s after it started, even when it had to send a
 * second edit on the way (it doesn't get another 10 s for that one).
 * Then it disconnects and keeps the text in a draft. */
static void test_save_time_limit(void)
{
    struct test_client server = start_editor_with_fake_server("base\n", "base");

    /* One edit waits for SAVED; the user types more and presses :w. */
    type_keys(0, "A one\033");
    expect_message(&server, MSG_EDIT, 1, "base one\n");
    type_keys(0, "A two\033:w\r");
    int64_t save_started = current_time_ms();

    /* The first SAVED comes late, so :w sends the newer text, which never
     * gets an answer. */
    sleep_ms(4000);
    send_now(&server, MSG_SAVED, 2, "base one\n");
    expect_message(&server, MSG_EDIT, 2, "base one two\n");

    /* The editor must close the connection about 10 s after :w started
     * (we allow 1.5 s extra), not 10 s after the second edit. */
    int time_left = (int)(save_started + 11500 - current_time_ms());
    CHECK(wait_for_fd(server.fd, POLLIN, time_left) > 0);
    char byte;
    CHECK(read(server.fd, &byte, 1) == 0); /* 0 = the editor hung up */
    CHECK(current_time_ms() - save_started >= 9000);
    CHECK(draft_exists("base one two\n"));
    close_client(&server);

    type_keys(0, ":qa!\r");
    wait_for_editor_exit(0);
    puts("PASS :w gives up 10 s after it started and keeps a draft");
}

/* ------------------------------------------------------------------------
 * main
 * ------------------------------------------------------------------------ */

static int remove_entry(const char *path, const struct stat *info, int type, struct FTW *ftw)
{
    (void)info;
    (void)type;
    (void)ftw;
    return remove(path);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    CHECK(realpath(argv[1], server_program) != NULL);

    /* The launcher sits next to the server in the build folder. */
    strcpy(launcher_program, server_program);
    strcpy(strrchr(launcher_program, '/') + 1, "vimsync");

    /* The tests need TCP on 127.0.0.1. Some sandboxes block it. */
    unsigned bound_port;
    int listen_fd = listen_for_clients("127.0.0.1", "0", &bound_port);
    if (listen_fd < 0) {
        perror("Cannot listen on 127.0.0.1 (the tests need loopback TCP)");
        return 1;
    }
    close(listen_fd);

    CHECK(mkdtemp(root) != NULL);
    atexit(stop_children);
    snprintf(shared, sizeof(shared), "%s/shared notes.txt", root);
    snprintf(other, sizeof(other), "%s/other", root);
    write_file(shared, "start\n");
    write_file(other, "another file\n");
    CHECK(chmod(shared, 0640) == 0);

    /* Test 1 */
    test_protocol_and_parsing();

    /* Test 2: the launcher loads the plugin, and the commands exist. */
    start_editor(0, 0);
    wait_for_probe(0, ":call writefile([string(exists(':VimSync')),luaeval('VimSync.status()')], $VS_TEST_PROBE, 'b')\r",
                   "2\nDisconnected");
    type_keys(0, ":qa!\r");
    wait_for_editor_exit(0);
    puts("PASS production launcher and native editor command registration");

    /* Test 3 */
    start_server();
    test_server();
    stop_server();

    /* Test 4, on a restarted server: the file from test 3 is still there. */
    start_server();
    struct test_client restarted = join_document(shared, 1, "external\n");
    close_client(&restarted);
    test_two_editors();

    /* Test 5 */
    test_empty_file();
    stop_server();

    /* Test 6 */
    test_delayed_acknowledgement();
    test_save_time_limit();

    /* Clean up the test folder (only when everything passed). */
    CHECK(nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0);
    puts("All tests passed (Vim, IPv4 TCP).");
    return 0;
}
