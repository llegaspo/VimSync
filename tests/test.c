#include "merge.h"
#include "server.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { FIXTURE_CLIENTS = 20, TIMEOUT = 6000 };
static char root[] = "/tmp/vimsync-test-XXXXXX", shared[256], other[256], port[16];
static char server_bin[PATH_MAX], launcher[PATH_MAX], test_plugin[PATH_MAX];
static const char *editor_bin;
static int tcp, next_client, pairs[FIXTURE_CLIENTS][2], terminal_fd[2] = {-1, -1};
static pid_t server_pid, editors[2];
static char terminal_tail[2][2048];

static void drain_terminals(void)
{
    for (int i = 0; i < 2; ++i) if (terminal_fd[i] >= 0) {
        char text[sizeof(terminal_tail[i]) - 1];
        ssize_t n;
        while ((n = read(terminal_fd[i], text, sizeof(text))) > 0) {
            size_t used = strlen(terminal_tail[i]), room = sizeof(text) - (size_t)n;
            if (used > room) {
                memmove(terminal_tail[i], terminal_tail[i] + used - room, room);
                used = room;
            }
            memcpy(terminal_tail[i] + used, text, (size_t)n);
            terminal_tail[i][used + (size_t)n] = 0;
        }
    }
}

static void cleanup_children(void)
{
    for (int i = 0; i < 2; ++i) if (editors[i] > 0) {
        kill(editors[i], SIGKILL);
        waitpid(editors[i], NULL, 0);
        editors[i] = 0;
    }
    if (server_pid > 0) {
        kill(server_pid, SIGCONT);
        kill(server_pid, SIGTERM);
        waitpid(server_pid, NULL, 0);
        server_pid = 0;
    }
}

static void fail(const char *what, int line)
{
    fprintf(stderr, "\nFAIL at test.c:%d: %s (errno %d: %s)\nFixtures: %s\n",
            line, what, errno, strerror(errno), root);
    drain_terminals();
    for (int i = 0; i < 2; ++i) if (terminal_fd[i] >= 0) fputs(terminal_tail[i], stderr);
    exit(1);
}
#define CHECK(expr) do { if (!(expr)) fail(#expr, __LINE__); } while (0)

static void pause_ms(int ms)
{
    drain_terminals();
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

static void put(const char *path, const char *s)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0640);
    CHECK(fd >= 0 && write_all(fd, s, strlen(s)) == 0 && close(fd) == 0);
}

static char *get(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    CHECK(fseek(f, 0, SEEK_END) == 0);
    long n = ftell(f);
    CHECK(n >= 0 && fseek(f, 0, SEEK_SET) == 0);
    char *s = calloc((size_t)n + 1, 1);
    CHECK(s && fread(s, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    return s;
}

static int contents(const char *path, const char *expected)
{
    char *s = get(path);
    int match = s && !strcmp(s, expected);
    free(s);
    return match;
}

static void await_file(const char *path, const char *expected)
{
    int64_t end = now_ms() + TIMEOUT;
    while (now_ms() < end) {
        if (contents(path, expected)) return;
        pause_ms(15);
    }
    char *s = get(path);
    fprintf(stderr, "Expected %s to contain <%s>, got <%s>\n", path, expected, s ? s : "(missing)");
    free(s);
    fail("file convergence", __LINE__);
}

static int wait_ready(int fd, short events, int timeout)
{
    struct pollfd p = {.fd = fd, .events = events};
    return poll(&p, 1, timeout);
}

static void start_server(void)
{
    next_client = 0;
    int output[2];
    CHECK(pipe(output) == 0);
    if (!tcp) for (int i = 0; i < FIXTURE_CLIENTS; ++i)
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[i]) == 0);
    server_pid = fork();
    CHECK(server_pid >= 0);
    if (!server_pid) {
        close(output[0]);
        if (tcp) {
            dup2(output[1], STDOUT_FILENO);
            close(output[1]);
            execl(server_bin, server_bin, "-p", "0", root, (char *)NULL);
            _exit(126);
        }
        close(output[1]);
        struct server server;
        int dir = open(root, O_DIRECTORY | O_RDONLY);
        if (dir < 0) _exit(2);
        server_init(&server, dir, root, -1);
        for (int i = 0; i < FIXTURE_CLIENTS; ++i) {
            close(pairs[i][1]);
            if (server_add(&server, pairs[i][0]) < 0) _exit(3);
        }
        for (;;) if (server_step(&server, -1) < 0) _exit(4);
    }
    close(output[1]);
    if (tcp) {
        CHECK(wait_ready(output[0], POLLIN, TIMEOUT) > 0);
        FILE *f = fdopen(output[0], "r");
        char line[512];
        unsigned bound;
        CHECK(f && fgets(line, sizeof(line), f));
        CHECK(sscanf(line, "VimSync listening on 127.0.0.1 port %u", &bound) == 1);
        snprintf(port, sizeof(port), "%u", bound);
        fclose(f);
    } else {
        close(output[0]);
        strcpy(port, VS_PORT);
        for (int i = 0; i < FIXTURE_CLIENTS; ++i) {
            close(pairs[i][0]);
            CHECK(fcntl(pairs[i][1], F_SETFD, FD_CLOEXEC) == 0);
        }
    }
}

static void stop_server(void)
{
    CHECK(kill(server_pid, SIGTERM) == 0 && waitpid(server_pid, NULL, 0) == server_pid);
    server_pid = 0;
    if (!tcp) for (int i = next_client; i < FIXTURE_CLIENTS; ++i) close(pairs[i][1]);
}

static int client(void)
{
    int fd;
    if (tcp) fd = tcp_connect("127.0.0.1", port);
    else {
        CHECK(next_client < FIXTURE_CLIENTS);
        fd = pairs[next_client++][1];
    }
    CHECK(fd >= 0 && nonblocking(fd) == 0);
    return fd;
}

struct client { int fd; struct wire wire; };

static void send_message(struct client *c, enum message type, uint32_t rev, const char *body)
{
    CHECK(wire_queue(&c->wire, type, rev, body) == 0);
    while (bytes_size(&c->wire.output)) {
        CHECK(wait_ready(c->fd, POLLOUT, TIMEOUT) > 0);
        CHECK(wire_write(&c->wire, c->fd) == 0);
    }
}

static void expect(struct client *c, enum message type, uint32_t rev, const char *body)
{
    struct frame frame;
    int next;
    int64_t end = now_ms() + TIMEOUT;
    while ((next = wire_next(&c->wire, &frame)) == 0) {
        CHECK(now_ms() < end && wait_ready(c->fd, POLLIN, TIMEOUT) > 0);
        CHECK(wire_read(&c->wire, c->fd) == 0);
    }
    CHECK(next == 1);
    if (frame.type != type || frame.revision != rev || (body && strcmp(body, frame.body))) {
        fprintf(stderr, "Received type %d, revision %u, text %.120s\n", frame.type, frame.revision, frame.body);
        fail("unexpected frame", __LINE__);
    }
    free(frame.body);
}

static struct client join(const char *path, uint32_t revision, const char *initial)
{
    struct client c = {.fd = client()};
    send_message(&c, OPEN, 0, path);
    expect(&c, STATE, revision, initial);
    return c;
}

static void leave_client(struct client *c)
{
    close(c->fd);
    wire_free(&c->wire);
}

static void check_rejected(const char *path)
{
    struct client c = {.fd = client()};
    send_message(&c, OPEN, 0, path);
    expect(&c, FAILURE, 0, NULL);
    leave_client(&c);
}

static void merge_case(int line, const char *base, const char *ours, const char *theirs,
                       int rc, const char *want)
{
    char *out = NULL;
    int got = merge3(base, ours, theirs, &out);
    if (got != rc || (want && (!out || strcmp(out, want)))) {
        fprintf(stderr, "merge3 returned %d <%s>, expected %d <%s>\n", got, out ? out : "", rc, want ? want : "");
        fail("line merge", line);
    }
    free(out);
}

static void merge_checks(void)
{
    /* Typing on neighbouring lines, as two people do in a live session. */
    merge_case(__LINE__, "line one\nline two\n", "line oneaa\nline two\n", "line one\nline twobb\n",
               0, "line oneaa\nline twobb\n");
    merge_case(__LINE__, "top\nmiddle\n", "top\nmiddleXYZ\n", "NEW\ntop\nmiddle\n", 0, "NEW\ntop\nmiddleXYZ\n");
    merge_case(__LINE__, "a\nb\nc\nd\n", "b\nc\nd\n", "a\nb\nc\n", 0, "b\nc\n");
    merge_case(__LINE__, "a\nb\nc\n", "A\nb\nc!\n", "A\nb\nc\n", 0, "A\nb\nc!\n");
    merge_case(__LINE__, "a\r\nb\r\n", "a!\r\nb\r\n", "a\r\nb?\r\n", 0, "a!\r\nb?\r\n");
    merge_case(__LINE__, "a\nb", "a!\nb", "a\nb?", 0, "a!\nb?");
    merge_case(__LINE__, "", "x\n", "", 0, "x\n");
    /* Changes with no single right answer. */
    merge_case(__LINE__, "x\n", "xa\n", "xb\n", 1, NULL);
    merge_case(__LINE__, "a\n", "a\nb\n", "a\nc\n", 1, NULL);
    merge_case(__LINE__, "a\nb\nc\n", "a\nc\n", "a\nB\nc\n", 1, NULL);
    merge_case(__LINE__, "", "x\n", "y\n", 1, NULL);
    merge_case(__LINE__, "a\nb", "a\r\nb", "a\nb\nc", 1, NULL);
    puts("PASS line-based three-way merge");
}

static void unit_checks(void)
{
    struct target t;
    CHECK(!target_parse("[::1]:2345:/two words", &t) && !strcmp(t.host, "::1") &&
          !strcmp(t.port, "2345") && !strcmp(t.path, "/two words"));
    CHECK(!target_parse("127.0.0.1:/x", &t) && !strcmp(t.port, VS_PORT));
    CHECK(target_parse("127.0.0.1:99999:/x", &t) < 0 && target_parse("host:relative", &t) < 0);
    CHECK(text_valid("é\r\n", 4) && text_valid("", 0) && !text_valid("\xc0\x80", 2) &&
          !text_valid("\xed\xa0\x80", 3) && !text_valid("x\0y", 3) && !text_valid("a\nb\r\n", 5));
    struct wire w = {0};
    const unsigned char raw[] = {'V','S',VS_PROTOCOL,EDIT,0,0,0,3,0,0,0,7,'a','b','c'};
    struct frame f;
    for (size_t i = 0; i < sizeof(raw); ++i) {
        CHECK(bytes_add(&w.input, raw + i, 1) == 0);
        CHECK(wire_next(&w, &f) == (i == sizeof(raw) - 1));
    }
    CHECK(f.type == EDIT && f.revision == 7 && !strcmp(f.body, "abc"));
    free(f.body);
    CHECK(bytes_add(&w.input, raw, sizeof(raw)) == 0 && bytes_add(&w.input, raw, sizeof(raw)) == 0);
    CHECK(wire_next(&w, &f) == 1); free(f.body);
    CHECK(wire_next(&w, &f) == 1); free(f.body);
    unsigned char large[] = {'V','S',VS_PROTOCOL,EDIT,0xff,0xff,0xff,0xff,0,0,0,0};
    CHECK(bytes_add(&w.input, large, sizeof(large)) == 0 && wire_next(&w, &f) < 0);
    wire_free(&w);
    const unsigned char old[] = {'V','S',1,EDIT,0,0,0,0,0,0,0,1};
    CHECK(bytes_add(&w.input, old, sizeof(old)) == 0 && wire_next(&w, &f) < 0 && errno == EPROTONOSUPPORT);
    wire_free(&w);
    puts("PASS protocol framing, size limits, endpoint parsing and UTF-8");
}

/* Counts conflict copies, and how many of them hold the given text. */
static int conflict_copies(const char *history, const char *text, int *matching)
{
    DIR *dir = opendir(history);
    CHECK(dir);
    int count = 0;
    *matching = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) if (!strncmp(entry->d_name, "conflict-", 9)) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", history, entry->d_name);
        ++count;
        *matching += contents(path, text);
    }
    closedir(dir);
    return count;
}

static void server_checks(void)
{
    struct client a = join(shared, 1, "start\n"), b = join(shared, 1, "start\n");
    struct client isolated = join(other, 1, "another file\n");
    send_message(&a, EDIT, 1, "first writer\n");
    expect(&a, SAVED, 2, "first writer\n"); expect(&b, STATE, 2, "first writer\n");
    send_message(&b, EDIT, 1, "second writer\n");
    expect(&a, STATE, 3, "second writer\n"); expect(&b, SAVED, 3, "second writer\n");
    CHECK(contents(shared, "second writer\n") && contents(other, "another file\n"));
    CHECK(wait_ready(isolated.fd, POLLIN, 100) == 0);
    char history[512], path[1024];
    snprintf(history, sizeof(history), "%s/.vimsync-history/shared notes.txt", root);
    snprintf(path, sizeof(path), "%s/previous", history);
    CHECK(contents(path, "first writer\n"));
    int matching;
    CHECK(conflict_copies(history, "first writer\n", &matching) == 1 && matching == 1);
    struct client late = join(shared, 3, "second writer\n");
    send_message(&late, EDIT, 3, "second writer\n");
    expect(&late, SAVED, 3, "second writer\n");
    CHECK(wait_ready(a.fd, POLLIN, 80) == 0);
    char *big = malloc(VS_TEXT_MAX + 1);
    CHECK(big);
    memset(big, 'z', VS_TEXT_MAX); big[VS_TEXT_MAX] = 0;
    send_message(&a, EDIT, 3, big);
    expect(&a, SAVED, 4, big); expect(&b, STATE, 4, big); expect(&late, STATE, 4, big);
    free(big);
    send_message(&b, EDIT, 4, "mañana\r\nlast");
    expect(&a, STATE, 5, "mañana\r\nlast"); expect(&b, SAVED, 5, "mañana\r\nlast");
    expect(&late, STATE, 5, "mañana\r\nlast");
    struct stat st;
    CHECK(stat(shared, &st) == 0 && (st.st_mode & 0777) == 0640);
    send_message(&late, EDIT, 6, "future"); expect(&late, FAILURE, 0, NULL);
    leave_client(&late);
    /* Edits from the same base to different lines merge with no conflict copy. */
    send_message(&a, EDIT, 5, "mañana!\r\nlast");
    expect(&a, SAVED, 6, "mañana!\r\nlast"); expect(&b, STATE, 6, "mañana!\r\nlast");
    send_message(&b, EDIT, 5, "mañana\r\nlast?");
    expect(&a, STATE, 7, "mañana!\r\nlast?"); expect(&b, SAVED, 7, "mañana!\r\nlast?");
    CHECK(contents(shared, "mañana!\r\nlast?"));
    CHECK(conflict_copies(history, "", &matching) == 1);
    /* Edits from the same base to the same line: the later one wins and a copy keeps the other. */
    send_message(&a, EDIT, 6, "mañana!\r\nLAST");
    expect(&a, SAVED, 8, "mañana!\r\nLAST"); expect(&b, STATE, 8, "mañana!\r\nLAST");
    CHECK(conflict_copies(history, "mañana!\r\nlast?", &matching) == 2 && matching == 1);
    /* An edit whose base already contains every change is acknowledged without a new revision. */
    send_message(&b, EDIT, 7, "mañana!\r\nlast?");
    expect(&b, SAVED, 8, "mañana!\r\nLAST");
    CHECK(wait_ready(a.fd, POLLIN, 80) == 0);
    put(shared, "external\n");
    send_message(&a, EDIT, 8, "accidental overwrite");
    expect(&a, FAILURE, 0, NULL); expect(&b, FAILURE, 0, NULL);
    CHECK(contents(shared, "external\n"));
    leave_client(&a); leave_client(&b); leave_client(&isolated);
    struct client reopened = join(shared, 1, "external\n");
    leave_client(&reopened);
    check_rejected("/outside/file");
    snprintf(path, sizeof(path), "%s/../shared notes.txt", root); check_rejected(path);
    snprintf(path, sizeof(path), "%s/link", root); CHECK(symlink(shared, path) == 0); check_rejected(path);
    snprintf(path, sizeof(path), "%s/alias", root); CHECK(symlink(root, path) == 0);
    snprintf(path, sizeof(path), "%s/alias/shared notes.txt", root); check_rejected(path);
    snprintf(path, sizeof(path), "%s/previous", history); check_rejected(path);
    snprintf(path, sizeof(path), "%s/binary", root);
    int fd = open(path, O_WRONLY | O_CREAT, 0600);
    CHECK(fd >= 0 && write_all(fd, "x\0y", 3) == 0 && close(fd) == 0); check_rejected(path);
    snprintf(path, sizeof(path), "%s/sub", root);
    CHECK(mkdir(path, 0700) == 0);
    snprintf(path, sizeof(path), "%s/sub/empty.txt", root);
    put(path, "");
    struct client empty = join(path, 1, "");
    char blocked[512];
    snprintf(blocked, sizeof(blocked), "%s/sub/.vimsync-history", root);
    put(blocked, "occupied");
    send_message(&empty, EDIT, 1, "unsaved");
    expect(&empty, FAILURE, 0, NULL);
    CHECK(contents(path, "") && contents(blocked, "occupied"));
    leave_client(&empty);
    puts("PASS concurrent writers, line merges, backups, late join, isolation, persistence and rejected files");
}

static void start_editor(int index, int transport, int launcher_only)
{
    char address[400], probe[512];
    snprintf(address, sizeof(address), "127.0.0.1:%s:%s", port, shared);
    snprintf(probe, sizeof(probe), "%s/editor-%d", root, index);
    struct winsize size = {.ws_row = 24, .ws_col = 120};
    pid_t pid = forkpty(&terminal_fd[index], NULL, NULL, &size);
    CHECK(pid >= 0);
    if (!pid) {
        if (transport >= 0) {
            char number[24];
            snprintf(number, sizeof(number), "%d", transport);
            fcntl(transport, F_SETFD, 0);
            setenv("VIMSYNC_TEST_FD", number, 1);
        }
        setenv("TERM", "xterm", 1);
        /* Keep the developer's own editor configuration and state out of the test. */
        setenv("XDG_CONFIG_HOME", root, 1);
        setenv("XDG_STATE_HOME", root, 1);
        setenv("XDG_DATA_HOME", root, 1);
        setenv("XDG_CACHE_HOME", root, 1);
        setenv("VIMINIT", "set nomore shortmess+=I noshowmode noruler laststatus=0 viminfofile=NONE", 1);
        setenv("TMPDIR", root, 1);
        setenv("VS_TEST_PROBE", probe, 1);
        if (launcher_only || tcp) {
            execl(launcher, launcher, !strcmp(editor_bin, "nvim") ? "--nvim" : "--vim",
                  launcher_only ? NULL : address, (char *)NULL);
            _exit(126);
        }
        setenv("VS_TEST_MODULE", test_plugin, 1);
        setenv("VS_TEST_ADDR", address, 1);
        execlp(editor_bin, editor_bin, "-u", "NONE", "-i", "NONE", "-n",
               "--cmd", "set shortmess+=I noshowmode noruler laststatus=0 nomore background=dark",
               "-c", "lua assert(package.loadlib(os.getenv('VS_TEST_MODULE'),'luaopen_vimsync'))()",
               "-c", "execute 'VimSync ' . $VS_TEST_ADDR", (char *)NULL);
        _exit(126);
    }
    editors[index] = pid;
    terminal_tail[index][0] = 0;
    if (transport >= 0) close(transport);
    CHECK(nonblocking(terminal_fd[index]) == 0 && fcntl(terminal_fd[index], F_SETFD, FD_CLOEXEC) == 0);
}

static void keys(int index, const char *s)
{
    CHECK(write_all(terminal_fd[index], s, strlen(s)) == 0);
}

static void probe(int index, const char *command, const char *expected)
{
    char path[400];
    snprintf(path, sizeof(path), "%s/editor-%d", root, index);
    unlink(path);
    int64_t end = now_ms() + TIMEOUT;
    do {
        keys(index, command);
        for (int i = 0; i < 10; ++i) {
            pause_ms(15);
            if (contents(path, expected)) return;
        }
    } while (now_ms() < end);
    char *s = get(path);
    fprintf(stderr, "Editor %d: expected <%s>, got <%s>\n", index, expected, s ? s : "(missing)");
    free(s);
    fail("editor probe", __LINE__);
}

static void expect_buffer(int index, const char *lines)
{
    probe(index, ":call writefile(getline(1,'$'), $VS_TEST_PROBE, 'b')\r", lines);
}

static void wait_editor(int index)
{
    int64_t end = now_ms() + TIMEOUT;
    int status;
    pid_t pid;
    do {
        pid = waitpid(editors[index], &status, WNOHANG);
        if (pid) break;
        pause_ms(10);
    } while (now_ms() < end);
    if (pid != editors[index] || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "Editor %d waitpid=%ld, status=%d\n", index, (long)pid, pid > 0 ? status : -1);
        fail("editor exit", __LINE__);
    }
    editors[index] = 0;
    close(terminal_fd[index]);
    terminal_fd[index] = -1;
}

static void editor_checks(void)
{
    put(shared, "seed\r\nlast");
    start_editor(0, tcp ? -1 : client(), 0); start_editor(1, tcp ? -1 : client(), 0);
    expect_buffer(0, "seed\nlast");
    expect_buffer(1, "seed\nlast");
    keys(1, ":let g:probe_timer = timer_start(50, {-> writefile([mode()] + getline(1,'$'), "
            "$VS_TEST_PROBE, 'b')}, {'repeat': -1})\ri");
    keys(0, "gg0iLIVE ");
    await_file(shared, "LIVE seed\r\nlast");
    char insert_probe[400];
    snprintf(insert_probe, sizeof(insert_probe), "%s/editor-1", root);
    await_file(insert_probe, "i\nLIVE seed\nlast");
    keys(0, "\033");
    keys(1, "\033:call timer_stop(g:probe_timer)\rGdd");
    await_file(shared, "LIVE seed");
    expect_buffer(0, "LIVE seed");
    keys(0, ":tabprevious\riunrelated\033");
    keys(1, "ggA!\033");
    await_file(shared, "LIVE seed!");
    expect_buffer(0, "unrelated");
    keys(0, ":tabnext\r");
    expect_buffer(0, "LIVE seed!");

    /* Queue two real editor changes against the same base before the server can accept either. */
    struct client observer = join(shared, 4, "LIVE seed!");
    CHECK(kill(server_pid, SIGSTOP) == 0);
    int status;
    CHECK(waitpid(server_pid, &status, WUNTRACED) == server_pid && WIFSTOPPED(status));
    keys(0, "gg0CAlice\033"); keys(1, "gg0CBen\033");
    const char *saving = ":call writefile([luaeval('VimSync.status()')[-6:]], $VS_TEST_PROBE, 'b')\r";
    probe(0, saving, "saving"); probe(1, saving, "saving");
    CHECK(kill(server_pid, SIGCONT) == 0);
    expect(&observer, STATE, 5, NULL); expect(&observer, STATE, 6, NULL);
    const char *winner = contents(shared, "Alice") ? "Alice" : "Ben";
    CHECK(contents(shared, winner));
    expect_buffer(0, winner); expect_buffer(1, winner);
    leave_client(&observer);

    /* Queue edits to different lines against the same base: the server merges them. */
    char disk[64], lines[64];
    keys(1, "obottom\033");
    snprintf(disk, sizeof(disk), "%s\r\nbottom", winner);
    snprintf(lines, sizeof(lines), "%s\nbottom", winner);
    await_file(shared, disk);
    expect_buffer(0, lines);
    CHECK(kill(server_pid, SIGSTOP) == 0);
    CHECK(waitpid(server_pid, &status, WUNTRACED) == server_pid && WIFSTOPPED(status));
    keys(0, "ggA top\033"); keys(1, "GA end\033");
    probe(0, saving, "saving"); probe(1, saving, "saving");
    CHECK(kill(server_pid, SIGCONT) == 0);
    snprintf(disk, sizeof(disk), "%s top\r\nbottom end", winner);
    snprintf(lines, sizeof(lines), "%s top\nbottom end", winner);
    await_file(shared, disk);
    expect_buffer(0, lines); expect_buffer(1, lines);

    char saved[96], final[96], quit[128], save_probe[400];
    snprintf(saved, sizeof(saved), "%s top saved\r\nbottom end", winner);
    snprintf(save_probe, sizeof(save_probe), "%s/editor-0", root);
    keys(0, "A saved\033:write | call writefile([string(&modified)], $VS_TEST_PROBE, 'b')\r");
    await_file(save_probe, "0");
    await_file(shared, saved);
    snprintf(lines, sizeof(lines), "%s top saved\nbottom end", winner);
    expect_buffer(1, lines);

    snprintf(final, sizeof(final), "%s top saved final\r\nbottom end", winner);
    snprintf(quit, sizeof(quit), "%s on exit", final);
    keys(0, "A final\033:wq\r");
    /* :wq closes the shared tab and leaves the unrelated tab open. */
    await_file(shared, final);
    snprintf(lines, sizeof(lines), "%s top saved final\nbottom end", winner);
    expect_buffer(1, lines);
    keys(0, ":qa!\r"); wait_editor(0);
    keys(1, "A on exit\033:qa!\r"); wait_editor(1);
    CHECK(contents(shared, quit));
    puts("PASS two editor processes: live Insert mode, Normal mode, same-line conflict, different-line merge, background buffer and immediate quit");
}

/* What each person sees while the other edits: cursor position and undo history. */
static void editor_view_checks(void)
{
    put(shared, "top\nmiddle\n");
    start_editor(0, tcp ? -1 : client(), 0); start_editor(1, tcp ? -1 : client(), 0);
    expect_buffer(0, "top\nmiddle"); expect_buffer(1, "top\nmiddle");
    /* Editor 0 types at the end of "middle" while editor 1 adds a line above it. A timer
     * reports editor 0's buffer without leaving Insert mode. */
    char probe0[400];
    snprintf(probe0, sizeof(probe0), "%s/editor-0", root);
    unlink(probe0);
    keys(0, ":let g:probe_timer = timer_start(50, {-> writefile(getline(1,'$'), $VS_TEST_PROBE, 'b')}, "
            "{'repeat': -1})\r2GA");
    keys(1, "ggONEW\033");
    await_file(shared, "NEW\ntop\nmiddle\n");
    await_file(probe0, "NEW\ntop\nmiddle");
    keys(0, "XYZ\033:call timer_stop(g:probe_timer)\r");
    await_file(shared, "NEW\ntop\nmiddleXYZ\n");
    expect_buffer(1, "NEW\ntop\nmiddleXYZ");
    /* Undo in editor 1 cannot remove editor 0's text, but still undoes editor 1's own edits. */
    keys(0, "ggA world\033");
    await_file(shared, "NEW world\ntop\nmiddleXYZ\n");
    expect_buffer(1, "NEW world\ntop\nmiddleXYZ");
    keys(1, "u");
    expect_buffer(1, "NEW world\ntop\nmiddleXYZ");
    CHECK(contents(shared, "NEW world\ntop\nmiddleXYZ\n"));
    keys(1, "GA!\033");
    await_file(shared, "NEW world\ntop\nmiddleXYZ!\n");
    keys(1, "u");
    await_file(shared, "NEW world\ntop\nmiddleXYZ\n");
    expect_buffer(0, "NEW world\ntop\nmiddleXYZ");
    keys(0, ":qa!\r"); wait_editor(0);
    keys(1, ":qa!\r"); wait_editor(1);
    puts("PASS cursor stays on its line when a peer adds lines; undo never removes a peer's edit");
}

static int has_draft(const char *text)
{
    DIR *d = opendir(root);
    CHECK(d);
    struct dirent *entry;
    int found = 0;
    while ((entry = readdir(d))) {
        if (strncmp(entry->d_name, "vimsync-draft-", 14)) continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", root, entry->d_name);
        if (contents(path, text)) found = 1;
    }
    closedir(d);
    return found;
}

/* Control message timing to put newer local typing between an EDIT and its acknowledgement. */
static void delayed_ack_checks(void)
{
    int fd;
    if (tcp) {
        unsigned bound;
        int listener = tcp_listen("127.0.0.1", "0", &bound);
        CHECK(listener >= 0);
        snprintf(port, sizeof(port), "%u", bound);
        start_editor(0, -1, 0);
        CHECK(wait_ready(listener, POLLIN, TIMEOUT) > 0);
        fd = accept(listener, NULL, NULL);
        close(listener);
    } else {
        int sockets[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
        CHECK(fcntl(sockets[0], F_SETFD, FD_CLOEXEC) == 0);
        start_editor(0, sockets[1], 0);
        fd = sockets[0];
    }
    CHECK(fd >= 0 && nonblocking(fd) == 0);
    struct client server = {.fd = fd};
    expect(&server, OPEN, 0, shared);
    send_message(&server, STATE, 1, "base\n");
    expect_buffer(0, "base");
    keys(0, "A one");
    expect(&server, EDIT, 1, "base one\n");
    keys(0, " two\033");
    expect_buffer(0, "base one two");
    /* Acknowledging an older snapshot keeps the newer typing and sends it next. */
    send_message(&server, SAVED, 2, "base one\n");
    expect(&server, EDIT, 2, "base one two\n");
    /* A peer snapshot during an edit in flight waits for that edit's acknowledgement,
     * which carries the server's merge of both. */
    keys(0, "omine\033");
    expect_buffer(0, "base one two\nmine");
    send_message(&server, STATE, 3, "peer\nbase one\n");
    send_message(&server, SAVED, 4, "peer\nbase one two\n");
    expect_buffer(0, "peer\nbase one two\nmine");
    expect(&server, EDIT, 4, "peer\nbase one two\nmine\n");
    send_message(&server, SAVED, 5, "peer\nbase one two\nmine\n");
    /* A peer change on another line appears without anything to send back. */
    send_message(&server, STATE, 6, "peer\nbase one two\nmine\nend\n");
    expect_buffer(0, "peer\nbase one two\nmine\nend");
    CHECK(wait_ready(server.fd, POLLIN, 200) == 0);
    CHECK(!has_draft("peer\nbase one two\nmine\n"));
    /* When both sides change the same line, the server's text wins and ours goes to a draft. */
    keys(0, "ggA!\033");
    expect(&server, EDIT, 6, "peer!\nbase one two\nmine\nend\n");
    keys(0, "GA?\033");
    expect_buffer(0, "peer!\nbase one two\nmine\nend?");
    send_message(&server, SAVED, 7, "peer!\nbase one two\nmine\nEND\n");
    expect_buffer(0, "peer!\nbase one two\nmine\nEND");
    CHECK(has_draft("peer!\nbase one two\nmine\nend?\n"));
    CHECK(wait_ready(server.fd, POLLIN, 200) == 0);
    /* :write gives up waiting after 2.5 s but stays connected for the late acknowledgement. */
    const char *state = ":call writefile([matchstr(luaeval('VimSync.status()'), 'saving\\|synced\\|Disconnected')], "
                        "$VS_TEST_PROBE, 'b')\r";
    keys(0, "A.\033:write\r");
    expect(&server, EDIT, 7, "peer!\nbase one two\nmine\nEND.\n");
    pause_ms(3000);
    probe(0, state, "saving");
    send_message(&server, SAVED, 8, "peer!\nbase one two\nmine\nEND.\n");
    probe(0, state, "synced");
    keys(0, "A offline\033");
    expect(&server, EDIT, 8, "peer!\nbase one two\nmine\nEND. offline\n");
    leave_client(&server);
    probe(0, ":call writefile([string(&modified) . ' ' . luaeval('VimSync.status()')[0:11]], $VS_TEST_PROBE, 'b')\r",
          "1 Disconnected");
    expect_buffer(0, "peer!\nbase one two\nmine\nEND. offline");
    CHECK(has_draft("peer!\nbase one two\nmine\nEND. offline\n"));
    char path[512], cmd[600];
    snprintf(path, sizeof(path), "%s/offline-copy", root);
    snprintf(cmd, sizeof(cmd), ":write! %s\r", path);
    keys(0, cmd);
    await_file(path, "peer!\nbase one two\nmine\nEND. offline\n");
    keys(0, ":qa!\r"); wait_editor(0);
    puts("PASS delayed acknowledgement, merged peer updates, same-line conflict draft, slow save, connection loss and offline recovery");
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
    (void)st; (void)type; (void)ftw;
    return remove(path);
}

int main(int argc, char **argv)
{
    CHECK(argc == 5 && realpath(argv[1], server_bin) && realpath(argv[2], test_plugin));
    editor_bin = argv[3];
    strcpy(launcher, server_bin);
    strcpy(strrchr(launcher, '/') + 1, "vimsync");
    unsigned bound;
    int listener = tcp_listen("127.0.0.1", "0", &bound);
    if (listener >= 0) { tcp = 1; close(listener); }
    else {
        if ((errno != EPERM && errno != EACCES) || !strcmp(argv[4], "tcp")) {
            perror("Cannot run loopback TCP tests");
            return 1;
        }
        puts("Loopback networking denied. Using connected Unix stream pairs for integration tests.");
    }
    CHECK(mkdtemp(root));
    atexit(cleanup_children);
    snprintf(shared, sizeof(shared), "%s/shared notes.txt", root);
    snprintf(other, sizeof(other), "%s/other", root);
    put(shared, "start\n"); put(other, "another file\n");
    CHECK(chmod(shared, 0640) == 0);
    unit_checks();
    merge_checks();
    start_editor(0, -1, 1);
    probe(0, ":call writefile([string(exists(':VimSync')),luaeval('VimSync.status()')], $VS_TEST_PROBE, 'b')\r",
          "2\nDisconnected");
    keys(0, ":qa!\r"); wait_editor(0);
    puts("PASS production launcher and native editor command registration");
    start_server(); server_checks(); stop_server();
    start_server();
    struct client restarted = join(shared, 1, "external\n"); leave_client(&restarted);
    editor_checks(); editor_view_checks(); stop_server();
    delayed_ack_checks();
    CHECK(nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0);
    printf("All tests passed (%s, %s).\n", editor_bin, tcp ? "IPv4 TCP" : "connected Unix streams");
    return 0;
}
