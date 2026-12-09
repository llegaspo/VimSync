#include "editor.h"
#include "merge.h"

#include <errno.h>
#include <lauxlib.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* A single session per editor. Editor callbacks and nonblocking socket I/O
 * share the editor main thread, so applying a snapshot cannot interleave with typing. */
static struct {
    int fd, timer, connecting, buf, dirty, busy;
    int64_t deadline;
    uint32_t revision;
    struct wire wire;
    struct frame incoming; /* Owned here across editor calls that can raise an error. */
    struct stamp stamp;
    char *address, *local, *canonical, *sent;
} session = {.fd = -1, .timer = -1};
static char status_note[VS_ERROR] = "Disconnected", recovery[PATH_MAX];

static char *copy(lua_State *L, const char *s)
{
    char *p = strdup(s);
    if (!p) luaL_error(L, "Out of memory");
    return p;
}

static int rescue(lua_State *L, const char *text)
{
    const char *dir = getenv("TMPDIR");
    if (!dir || *dir != '/') dir = "/tmp";
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/vimsync-draft-XXXXXX", dir);
    if (n < 0 || (size_t)n >= sizeof(path)) { errno = ENAMETOOLONG; return -1; }
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    int err = write_all(fd, text, strlen(text)) < 0 || fsync(fd) < 0 ? errno : 0;
    if (close(fd) < 0 && !err) err = errno;
    if (err) { unlink(path); errno = err; return -1; }
    strcpy(recovery, path);
    lua_pushfstring(L, "Local recovery copy: %s", path);
    editor_message(L, lua_tostring(L, -1));
    lua_pop(L, 1);
    return 0;
}

static void release(lua_State *L)
{
    if (session.fd >= 0) close(session.fd);
    session.fd = -1;
    if (session.timer >= 0) editor_stop_timer(L, session.timer);
    session.timer = -1;
    if (session.buf && editor_loaded(L, session.buf)) editor_detach(L, session.buf);
    wire_free(&session.wire);
    free(session.incoming.body);
    session.incoming.body = NULL;
    free(session.local); free(session.canonical); free(session.sent); free(session.address);
    session.local = session.canonical = session.sent = session.address = NULL;
    session.buf = session.dirty = session.connecting = 0;
    session.revision = 0;
}

static void failed(lua_State *L, const char *reason)
{
    snprintf(status_note, sizeof(status_note), "Disconnected: %.230s", reason);
    if (session.buf && (session.dirty || session.sent)) {
        if (session.local && rescue(L, session.local) < 0)
            editor_message(L, "Could not save local recovery copy; use :write! /path/to/draft");
        if (editor_loaded(L, session.buf)) editor_modified(L, session.buf, 1);
    }
    release(L);
    editor_message(L, status_note);
}

static int sample(lua_State *L, char *error)
{
    if (!session.buf) return 0;
    if (!editor_loaded(L, session.buf)) { strcpy(error, "Shared buffer was unloaded"); return -1; }
    struct stamp current = editor_stamp(L, session.buf);
    if (current.tick == session.stamp.tick && current.eol == session.stamp.eol &&
        current.dos == session.stamp.dos) return 0;
    char *text = editor_read(L, session.buf, current, error);
    if (!text) return -1;
    session.stamp = current;
    if (strcmp(text, session.local)) {
        free(session.local);
        session.local = text;
        session.dirty = 1;
    } else free(text);
    return 0;
}

static int submit(lua_State *L)
{
    if (!session.dirty || session.sent) return 0;
    if (strcmp(session.local, session.canonical)) {
        if (wire_queue(&session.wire, EDIT, session.revision, session.local) < 0) return -1;
        session.sent = copy(L, session.local);
        session.deadline = now_ms() + 10000;
    } else editor_modified(L, session.buf, 0);
    session.dirty = 0;
    return 0;
}

static int receive_state(lua_State *L, struct frame *f, char *error)
{
    if (f->type == FAILURE) { snprintf(error, VS_ERROR, "%s", f->body); return -1; }
    int ack = f->type == SAVED;
    if ((!ack && f->type != STATE) || !f->revision || f->revision < session.revision ||
        (ack && !session.sent) || !text_valid(f->body, f->length)) {
        strcpy(error, "Invalid server snapshot"); return -1;
    }
    int initial = !session.buf;
    if (initial) {
        session.buf = editor_new(L, session.address);
        session.local = copy(L, f->body);
        session.canonical = copy(L, "");
        editor_replace(L, session.buf, session.local);
    } else {
        /* The acknowledgement of an edit in flight carries everything the server committed
         * before it, merged with that edit, so a peer snapshot in between is skipped. */
        if (!ack && session.sent) return 0;
        /* Merge the server's text into the buffer, keeping typing the server hasn't seen.
         * An acknowledgement is compared with the text that was sent, a peer snapshot with
         * the last server text this buffer was built on. */
        char *merged;
        int rc = merge3(ack ? session.sent : session.canonical, session.local, f->body, &merged);
        if (rc < 0) { strcpy(error, "Out of memory while merging"); return -1; }
        if (rc > 0) {
            /* Both sides changed the same lines: show the server's text, as everyone else
             * sees it, and keep this editor's version in a draft. */
            if (rescue(L, session.local) < 0) {
                strcpy(error, "Could not preserve local edits before a remote replacement");
                return -1;
            }
            merged = copy(L, f->body);
        }
        int changed = strcmp(merged, session.local) != 0;
        free(session.local);
        session.local = merged;
        if (changed) editor_replace(L, session.buf, session.local);
    }
    session.stamp = editor_stamp(L, session.buf);
    session.dirty = strcmp(session.local, f->body) != 0;
    editor_modified(L, session.buf, session.dirty);
    free(session.canonical);
    session.canonical = f->body;
    f->body = NULL;
    session.revision = f->revision;
    if (ack) { free(session.sent); session.sent = NULL; }
    if (initial) editor_message(L, "Connected. Changes sync automatically.");
    return 0;
}

/* One pass may block only for the explicit save/close path. Timer calls use zero. */
static int pump(lua_State *L, int timeout, char *error)
{
    if (sample(L, error) < 0) return -1;
    for (int pass = 0; pass < 64; ++pass) {
        if (submit(L) < 0) goto io_error;
        if ((!session.buf || session.sent) && now_ms() >= session.deadline) {
            strcpy(error, "Timed out waiting for the server"); return -1;
        }
        struct pollfd p = {.fd = session.fd, .events = POLLIN};
        if (session.connecting || bytes_size(&session.wire.output)) p.events |= POLLOUT;
        int ready = poll(&p, 1, pass ? 0 : timeout);
        if (ready < 0 && errno == EINTR) return 0;
        if (ready < 0) goto io_error;
        if (!ready) return 0;
        if (session.connecting) {
            if (tcp_finish_connect(session.fd) < 0) goto io_error;
            session.connecting = 0;
        }
        if ((p.revents & POLLOUT) && wire_write(&session.wire, session.fd) < 0) goto io_error;
        if (p.revents & (POLLIN | POLLHUP)) {
            if (wire_read(&session.wire, session.fd) < 0) goto io_error;
            int next;
            while ((next = wire_next(&session.wire, &session.incoming)) > 0) {
                int result = receive_state(L, &session.incoming, error);
                free(session.incoming.body);
                session.incoming.body = NULL;
                if (result < 0) return -1;
            }
            if (next < 0) goto io_error;
        }
        if (p.revents & (POLLERR | POLLNVAL)) { errno = ECONNRESET; goto io_error; }
    }
    return 0;
io_error:
    snprintf(error, VS_ERROR, "Connection: %s", strerror(errno));
    return -1;
}

/* Protect the C state as well if an editor API reports an error via Lua. */
static int run_pump(lua_State *L)
{
    char error[VS_ERROR];
    if (pump(L, (int)lua_tointeger(L, 1), error) < 0) return luaL_error(L, "%s", error);
    return 0;
}

static int drive(lua_State *L, int timeout)
{
    lua_pushcfunction(L, run_pump);
    lua_pushinteger(L, timeout);
    session.busy = 1;
    int rc = lua_pcall(L, 1, 0, 0);
    session.busy = 0;
    if (rc) {
        failed(L, lua_tostring(L, -1));
        lua_pop(L, 1);
        return -1;
    }
    return 0;
}

static int tick(lua_State *L)
{
    if (session.fd >= 0 && !session.busy) drive(L, 0);
    return 0;
}

static int connect_editor(lua_State *L)
{
    const char *address = luaL_checkstring(L, 1);
    if (session.fd >= 0) return luaL_error(L, "Use :VimSyncDisconnect before joining another file");
    struct target target;
    if (target_parse(address, &target) < 0)
        return luaL_error(L, "Use IP:/absolute/server/path or IP:port:/absolute/server/path");
    int fd = tcp_connect(target.host, target.port);
    if (fd < 0) return luaL_error(L, "Connect: %s", strerror(errno));
    session.fd = fd;
    session.address = copy(L, address);
    session.connecting = 1;
    session.deadline = now_ms() + 5000;
    if (wire_queue(&session.wire, OPEN, 0, target.path) < 0 ||
        (session.timer = editor_timer(L, 75, tick)) < 0) {
        release(L); return luaL_error(L, "Could not initialize session");
    }
    drive(L, 0);
    lua_pushboolean(L, session.fd >= 0);
    return 1;
}

/* Waits up to 2.5 s for the server to acknowledge everything typed so far.
 * Returns 0 when it has, 1 while still waiting, -1 after the session failed. */
static int flush(lua_State *L)
{
    int64_t until = now_ms() + 2500;
    do {
        if (drive(L, 0) < 0) return -1;
        if (!session.dirty && !session.sent && !bytes_size(&session.wire.output)) return 0;
        if (drive(L, 50) < 0) return -1;
    } while (now_ms() < until);
    return 1;
}

static int save(lua_State *L)
{
    if (session.busy || session.fd < 0 || session.buf != luaL_checkinteger(L, 1))
        return luaL_error(L, "Disconnected buffer. Use :write! /path/to/draft");
    int rc = flush(L);
    if (rc < 0) return luaL_error(L, "%s", status_note);
    /* A slow server is not a lost one: keep syncing, and disconnect only on the 10 s timeout. */
    if (rc > 0) return luaL_error(L, "The server has not confirmed the save yet; VimSync keeps syncing in the background");
    return 0;
}

static int disconnect_editor(lua_State *L)
{
    if (session.fd < 0 || session.busy) return 0;
    if (session.buf) {
        int rc = flush(L);
        if (rc < 0) return 0;
        if (rc > 0) { failed(L, "Save acknowledgement timed out"); return 0; }
    }
    release(L);
    strcpy(status_note, "Disconnected");
    return 0;
}

static int detach(lua_State *L)
{
    if (session.buf == luaL_checkinteger(L, 1)) return disconnect_editor(L);
    return 0;
}

static int status(lua_State *L)
{
    if (session.fd >= 0 && !session.busy) drive(L, 0);
    if (session.fd < 0) lua_pushstring(L, status_note);
    else if (!session.buf) lua_pushfstring(L, "Connecting to %s", session.address);
    else {
        char revision[24];
        snprintf(revision, sizeof(revision), "%u", session.revision);
        lua_pushfstring(L, "%s | revision %s | %s", session.address, revision,
                        session.dirty || session.sent ? "saving" : "synced");
    }
    if (*recovery) { lua_pushfstring(L, " | recovery %s", recovery); lua_concat(L, 2); }
    return 1;
}

int luaopen_vimsync(lua_State *L)
{
    static const luaL_Reg methods[] = {
        {"connect", connect_editor}, {"save", save}, {"disconnect", disconnect_editor},
        {"detach", detach}, {"status", status}, {NULL, NULL}
    };
    lua_newtable(L);
    for (const luaL_Reg *m = methods; m->name; ++m) {
        lua_pushcfunction(L, m->func);
        lua_setfield(L, -2, m->name);
    }
    lua_pushvalue(L, -1);
    lua_setglobal(L, "VimSync");
    /* Editor command declarations delegate directly to the C entry points. */
    editor_command(L, "command! -nargs=1 VimSync call luaeval('VimSync.connect(_A)', <q-args>)");
    editor_command(L, "command! VimSyncStatus echo luaeval('VimSync.status()')");
    editor_command(L, "command! VimSyncDisconnect lua VimSync.disconnect()");
    editor_command(L, "augroup VimSyncEvents");
    editor_command(L, "autocmd! VimLeavePre");
    editor_command(L, "autocmd VimLeavePre * lua VimSync.disconnect()");
    editor_command(L, "augroup END");
    return 1;
}
