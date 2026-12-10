/*
 * plugin.c - the editor side of VimSync.
 *
 * This file becomes vimsync.so, a Lua module that Vim loads.
 * Loading it creates these commands:
 *
 *   :VimSync IP:/path     connect and open the shared file in a new tab
 *   :VimSyncStatus        show the connection state
 *   :VimSyncDisconnect    send what's left, then disconnect
 *
 * How syncing works:
 *   - A timer calls us every 75 ms. Each time we check whether the buffer
 *     changed, send our new text to the server if it did, and apply
 *     anything the server sent us.
 *   - We only ever have ONE edit "in flight". While we wait for the
 *     server's SAVED, the user keeps typing, and that newer text goes out
 *     as soon as the SAVED arrives.
 *   - Before an update from someone else replaces text we haven't saved
 *     yet, we write our version to a draft file in /tmp, so no typing is
 *     ever lost.
 *
 * The three texts
 *   To know what to send and when, we keep three copies of the document:
 *     local_text   the buffer's text, the last time we read it
 *     server_text  the newest text the server told us about
 *     sent_text    the edit we sent and are still waiting on (NULL = none)
 *   plus `dirty`, which means "local_text has changes we haven't sent yet".
 *
 *   Example: the server has "hi" (revision 4) and the user types "!".
 *     1. The timer reads the buffer:     local_text = "hi!"   dirty = true
 *     2. We send EDIT "hi!":             sent_text  = "hi!"   dirty = false
 *     3. The user types "?" meanwhile:   local_text = "hi!?"  dirty = true
 *        (it waits: only one edit may be in flight)
 *     4. SAVED "hi!" (revision 5) comes: server_text = "hi!"  sent_text = NULL
 *     5. Next round we send EDIT "hi!?", and so on.
 *
 * Everything runs on the editor's main thread (timers are not threads),
 * so an update from the server can never land in the middle of a keystroke.
 */
#include <errno.h>
#include <lauxlib.h>
#include <limits.h> /* PATH_MAX */
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "editor.h"
#include "network.h"
#include "protocol.h"

#define TIMER_INTERVAL_MS 75
#define CONNECT_TIMEOUT_MS 5000  /* time to connect and receive the file */
#define SAVE_TIMEOUT_MS 10000    /* time the server has to answer an EDIT */

/* One editor can only be connected to one document at a time, so all of
 * the connection's state lives in this single global struct. */
static struct session {
    /* The connection */
    int fd;                         /* socket to the server; -1 = not connected */
    bool connecting;                /* connect() hasn't finished yet */
    struct connection conn;         /* bytes waiting to be sent / read */
    struct message incoming;        /* see the note in receive_messages() */
    int64_t deadline;               /* when to give up waiting for the server */
    char *address;                  /* what the user typed after :VimSync */

    /* The editor */
    int buf;                        /* buffer number of the shared tab; 0 = not opened yet */
    int timer;                      /* our repeating timer's id; -1 = none */
    bool busy;                      /* we're inside sync_once(); don't start another one */

    /* The three texts (see the top of this file) */
    char *local_text;
    char *server_text;
    char *sent_text;
    bool dirty;
    uint32_t revision;              /* latest revision the server told us about */
} session = { .fd = -1, .timer = -1 };

static char status_message[ERROR_SIZE] = "Disconnected";
static char last_draft_path[PATH_MAX]; /* shown by :VimSyncStatus */

/* strdup() that raises a Lua error instead of returning NULL. */
static char *copy_string(lua_State *L, const char *text)
{
    char *copy = strdup(text);
    if (copy == NULL) {
        luaL_error(L, "Out of memory");
    }
    return copy;
}

/* Save `text` to a new private file such as /tmp/vimsync-draft-a8Xk2Q,
 * so it is never lost. Returns 0, or -1 if the file couldn't be written. */
static int save_draft(lua_State *L, const char *text)
{
    const char *folder = getenv("TMPDIR");
    if (folder == NULL || folder[0] != '/') {
        folder = "/tmp";
    }

    char path[PATH_MAX];
    int length = snprintf(path, sizeof(path), "%s/vimsync-draft-XXXXXX", folder);
    if (length < 0 || (size_t)length >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    /* mkstemp() swaps the XXXXXX for random letters and creates the file
     * (readable only by us). */
    int fd = mkstemp(path);
    if (fd < 0) {
        return -1;
    }
    int saved_errno = 0;
    if (write_all(fd, text, strlen(text)) < 0 || fsync(fd) < 0) {
        saved_errno = errno;
    }
    if (close(fd) < 0 && saved_errno == 0) {
        saved_errno = errno;
    }
    if (saved_errno != 0) {
        unlink(path);
        errno = saved_errno;
        return -1;
    }

    strcpy(last_draft_path, path);
    char message[PATH_MAX + 32];
    snprintf(message, sizeof(message), "Local recovery copy: %s", path);
    editor_print(L, message);
    return 0;
}

/* ------------------------------------------------------------------------
 * Ending a session
 * ------------------------------------------------------------------------ */

/* Close the connection, stop the timer and free everything. The tab
 * stays open (read-only) so the user can still look at it or save it. */
static void end_session(lua_State *L)
{
    if (session.fd >= 0) {
        close(session.fd);
    }
    session.fd = -1;

    if (session.timer >= 0) {
        editor_stop_timer(L, session.timer);
    }
    session.timer = -1;

    if (session.buf != 0 && editor_buffer_is_loaded(L, session.buf)) {
        editor_detach_buffer(L, session.buf);
    }

    connection_free(&session.conn);
    free(session.incoming.text);
    session.incoming.text = NULL;
    free(session.local_text);
    session.local_text = NULL;
    free(session.server_text);
    session.server_text = NULL;
    free(session.sent_text);
    session.sent_text = NULL;
    free(session.address);
    session.address = NULL;

    session.buf = 0;
    session.dirty = false;
    session.connecting = false;
    session.revision = 0;
}

/* Something went wrong: save unsent typing to a draft, disconnect, and
 * tell the user why. */
static void disconnect_with_error(lua_State *L, const char *reason)
{
    snprintf(status_message, sizeof(status_message), "Disconnected: %.230s", reason);

    bool has_unsaved_typing = session.dirty || session.sent_text != NULL;
    if (session.buf != 0 && has_unsaved_typing) {
        if (session.local_text != NULL && save_draft(L, session.local_text) < 0) {
            editor_print(L, "Could not save local recovery copy; use :write! /path/to/draft");
        }
        /* Show the [+] marker so the editor warns before quitting. */
        if (editor_buffer_is_loaded(L, session.buf)) {
            editor_set_modified(L, session.buf, 1);
        }
    }

    end_session(L);
    editor_print(L, status_message);
}

/* ------------------------------------------------------------------------
 * Sending our typing
 * ------------------------------------------------------------------------ */

/* Read the whole buffer and compare it with the text we saw last time.
 * If the user changed something, keep the new text and mark it as dirty
 * (not sent yet). Returns 0, or -1 with `error` filled. */
static int check_buffer_for_changes(lua_State *L, char *error)
{
    if (session.buf == 0) {
        return 0; /* the tab isn't open yet */
    }
    if (!editor_buffer_is_loaded(L, session.buf)) {
        strcpy(error, "Shared buffer was unloaded");
        return -1;
    }

    char *text = editor_read_buffer(L, session.buf, error);
    if (text == NULL) {
        return -1;
    }

    /* An empty file and a file holding one line break look the same in
     * Vim: one empty line. We read that line as "\n" (or "\r\n"), because
     * 'endofline' is usually on. If the buffer has just BECOME one empty
     * line, the user emptied it, so we send "". (After "dd" or "ggdG",
     * Vim's own :w would also write an empty file; after "S" or "cc" it
     * would keep one line break. We can't tell those apart, so we always
     * send "".) If the text already was "\n" before, nothing changed, so
     * we keep it. */
    bool is_line_break = strcmp(text, "\n") == 0 || strcmp(text, "\r\n") == 0;
    if (is_line_break && strcmp(text, session.local_text) != 0 &&
        editor_line_count(L, session.buf) == 1) {
        text[0] = '\0';
    }

    if (strcmp(text, session.local_text) != 0) {
        free(session.local_text);
        session.local_text = text;
        session.dirty = true;
    } else {
        free(text); /* e.g. the user typed a letter and deleted it again */
    }
    return 0;
}

/* Send our newest text to the server, unless an earlier EDIT is still
 * waiting for its SAVED. Returns 0, or -1 if it couldn't be queued. */
static int send_edit_if_needed(lua_State *L)
{
    if (!session.dirty || session.sent_text != NULL) {
        return 0;
    }

    if (strcmp(session.local_text, session.server_text) != 0) {
        if (queue_message(&session.conn, MSG_EDIT, session.revision, session.local_text) < 0) {
            return -1;
        }
        session.sent_text = copy_string(L, session.local_text);
        session.deadline = current_time_ms() + SAVE_TIMEOUT_MS;
    } else {
        /* The user changed the text back to what the server already has. */
        editor_set_modified(L, session.buf, 0);
    }
    session.dirty = false;
    return 0;
}

/* ------------------------------------------------------------------------
 * Handling what the server sends
 * ------------------------------------------------------------------------ */

/* Does this STATE or SAVED message make sense? Revisions never go
 * backwards, and a SAVED must be for exactly the text we sent. */
static bool message_makes_sense(const struct message *msg)
{
    if (msg->type != MSG_STATE && msg->type != MSG_SAVED) {
        return false;
    }
    if (msg->revision == 0 || msg->revision < session.revision) {
        return false;
    }
    if (!is_valid_text(msg->text, msg->length)) {
        return false;
    }
    if (msg->type == MSG_SAVED) {
        if (session.sent_text == NULL || strcmp(session.sent_text, msg->text) != 0) {
            return false;
        }
    }
    return true;
}

/* Would putting `new_text` in the buffer throw away typing that the
 * server never got? */
static bool would_lose_typing(const char *new_text)
{
    bool has_unsaved_typing = session.dirty || session.sent_text != NULL;
    return has_unsaved_typing &&
           strcmp(session.local_text, new_text) != 0 &&
           strcmp(session.local_text, session.server_text) != 0;
}

/* Put the server's text in the shared buffer. */
static void show_server_text(lua_State *L, const char *text, bool first_message)
{
    if (first_message || strcmp(session.local_text, text) != 0) {
        editor_replace_buffer(L, session.buf, text);
        char *new_local = copy_string(L, text);
        free(session.local_text);
        session.local_text = new_local;
    } else {
        editor_set_modified(L, session.buf, 0);
    }
    /* local_text now matches the buffer, so the next check_buffer_for_changes()
     * sees no difference: the change WE just made isn't sent back. */
    session.dirty = false;
}

/* Handle one message from the server: STATE (the text changed), SAVED
 * (the server stored OUR edit) or FAILURE.
 * Returns 0, or -1 with `error` filled (which disconnects us). */
static int handle_server_message(lua_State *L, struct message *msg, char *error)
{
    if (msg->type == MSG_FAILURE) {
        snprintf(error, ERROR_SIZE, "%s", msg->text);
        return -1;
    }
    if (!message_makes_sense(msg)) {
        strcpy(error, "Invalid server snapshot");
        return -1;
    }

    bool is_saved = (msg->type == MSG_SAVED);
    bool first_message = (session.buf == 0);

    if (first_message) {
        /* The very first message is the file itself: open a tab for it. */
        session.buf = editor_open_shared_tab(L, session.address);
        session.local_text = copy_string(L, "");
    } else if (!is_saved && would_lose_typing(msg->text)) {
        /* Someone else's text is about to replace our unsaved typing.
         * Save our version to a draft file first. */
        if (save_draft(L, session.local_text) < 0) {
            strcpy(error, "Could not preserve local edits before a remote replacement");
            return -1;
        }
    }

    /* Show the server's text. One exception: a SAVED for an older edit
     * while the user has typed more since then. Showing it would erase
     * that newer typing, which we send next instead. */
    if (!is_saved || !session.dirty) {
        show_server_text(L, msg->text, first_message);
    }

    /* The server's text is now the official version. We keep msg->text
     * instead of copying it, so set it to NULL to stop it being freed. */
    free(session.server_text);
    session.server_text = msg->text;
    msg->text = NULL;
    session.revision = msg->revision;

    if (is_saved) {
        free(session.sent_text);
        session.sent_text = NULL;
    }
    if (first_message) {
        editor_print(L, "Connected. Changes sync automatically.");
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * Talking to the server
 * ------------------------------------------------------------------------ */

/* Fill `error` with "Connection: <reason>" and return -1. */
static int connection_error(char *error)
{
    snprintf(error, ERROR_SIZE, "Connection: %s", strerror(errno));
    return -1;
}

/* Are we waiting for an answer: the file itself, or a SAVED? */
static bool waiting_for_server(void)
{
    return session.buf == 0 || session.sent_text != NULL;
}

/* Wait up to wait_ms for the socket to be readable (or writable, if we
 * have bytes to send). Returns what happened (POLLIN, POLLOUT, ...),
 * 0 if nothing happened, or -1 on an error. */
static int wait_for_socket(int wait_ms)
{
    struct pollfd pfd;
    pfd.fd = session.fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (session.connecting || session.conn.outgoing.length > 0) {
        pfd.events |= POLLOUT;
    }

    int ready = poll(&pfd, 1, wait_ms);
    if (ready < 0 && errno == EINTR) {
        return 0; /* interrupted by a signal: treat it as "nothing happened" */
    }
    if (ready <= 0) {
        return ready;
    }
    return pfd.revents;
}

/* Read what the server sent and handle every complete message.
 * Returns 0, or -1 with `error` filled. */
static int receive_messages(lua_State *L, char *error)
{
    if (receive_bytes(&session.conn, session.fd) < 0) {
        return connection_error(error);
    }
    while (true) {
        /* The message is kept in session.incoming (not a local variable)
         * because an editor call can raise a Lua error, which jumps right
         * out of this function. end_session() can still free it then. */
        int result = next_message(&session.conn, &session.incoming);
        if (result == 0) {
            return 0; /* no complete message left */
        }
        if (result < 0) {
            return connection_error(error);
        }
        int handled = handle_server_message(L, &session.incoming, error);
        free(session.incoming.text);
        session.incoming.text = NULL;
        if (handled < 0) {
            return -1;
        }
    }
}

/*
 * One round of syncing: read the buffer, then send and receive.
 * Only the first wait may take time (up to timeout_ms); timer calls pass 0
 * so typing never lags. Returns 0, or -1 with `error` filled.
 */
static int sync_with_server(lua_State *L, int timeout_ms, char *error)
{
    if (check_buffer_for_changes(L, error) < 0) {
        return -1;
    }

    /* We go round again whenever something happened. This isn't for
     * speed: receive_bytes() reads only 16 KB at a time, so with one round
     * per timer tick a big file would come in slower than the server sends
     * it, and the server disconnects clients that fall too far behind.
     * 64 rounds is just a limit so we can never get stuck in here. */
    int wait_ms = timeout_ms;
    for (int round = 0; round < 64; round++) {
        if (send_edit_if_needed(L) < 0) {
            return connection_error(error);
        }
        if (waiting_for_server() && current_time_ms() >= session.deadline) {
            strcpy(error, "Timed out waiting for the server");
            return -1;
        }

        int events = wait_for_socket(wait_ms);
        wait_ms = 0;
        if (events < 0) {
            return connection_error(error);
        }
        if (events == 0) {
            return 0; /* nothing more to do right now */
        }

        if (session.connecting) {
            if (finish_connecting(session.fd) < 0) {
                return connection_error(error);
            }
            session.connecting = false;
        }
        if ((events & POLLOUT) && send_bytes(&session.conn, session.fd) < 0) {
            return connection_error(error);
        }
        if ((events & (POLLIN | POLLHUP)) && receive_messages(L, error) < 0) {
            return -1;
        }
        if (events & (POLLERR | POLLNVAL)) {
            errno = ECONNRESET;
            return connection_error(error);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * Running a sync safely
 *
 * Editor functions report problems by raising a Lua error, which jumps
 * (longjmp, a bit like an exception) straight out of our C code. To always
 * get a chance to clean up, we run sync_with_server() inside lua_pcall(),
 * which catches the error, like a try/catch.
 * ------------------------------------------------------------------------ */

/* sync_with_server() packaged as a Lua function, so lua_pcall() can run
 * it. Its one argument is the timeout in milliseconds. */
static int sync_step_for_pcall(lua_State *L)
{
    char error[ERROR_SIZE];
    int timeout_ms = (int)lua_tointeger(L, 1);
    if (sync_with_server(L, timeout_ms, error) < 0) {
        return luaL_error(L, "%s", error);
    }
    return 0;
}

/* Run one sync step. On any error, save a draft and disconnect.
 * Returns 0, or -1 if we got disconnected. */
static int sync_once(lua_State *L, int timeout_ms)
{
    lua_pushcfunction(L, sync_step_for_pcall);
    lua_pushinteger(L, timeout_ms);

    session.busy = true;
    int failed = lua_pcall(L, 1, 0, 0); /* "try" */
    session.busy = false;

    if (failed) {
        /* "catch": the error message is on top of the stack */
        disconnect_with_error(L, lua_tostring(L, -1));
        lua_pop(L, 1);
        return -1;
    }
    return 0;
}

/* Called by the editor's timer every 75 ms. */
static int on_timer(lua_State *L)
{
    if (session.fd >= 0 && !session.busy) {
        sync_once(L, 0);
    }
    return 0;
}

/* Keep syncing until the server has saved everything, but for at most
 * SAVE_TIMEOUT_MS in total. (Vim is frozen while we wait, and Ctrl-C
 * can't stop us, so the limit counts from the start, even if we have to
 * send a second edit on the way.) */
static int flush_pending_edits(lua_State *L)
{
    int64_t give_up_at = current_time_ms() + SAVE_TIMEOUT_MS;
    while (current_time_ms() < give_up_at) {
        /* Sync, waiting up to 50 ms for the server to answer. */
        if (sync_once(L, 50) < 0) {
            return -1;
        }
        bool all_saved = !session.dirty &&
                         session.sent_text == NULL &&
                         session.conn.outgoing.length == 0;
        if (all_saved) {
            return 0;
        }
    }

    disconnect_with_error(L, "Timed out waiting for the server to save");
    return -1;
}

/* ------------------------------------------------------------------------
 * Functions the editor calls (VimSync.connect(), VimSync.save(), ...)
 *
 * The editor passes arguments on the Lua stack: luaL_checkstring(L, 1)
 * and luaL_checkinteger(L, 1) read the first one. To give back a value
 * we push it and return how many values we pushed.
 * ------------------------------------------------------------------------ */

/* VimSync.connect("IP:/path"), used by :VimSync */
static int vimsync_connect(lua_State *L)
{
    const char *address_text = luaL_checkstring(L, 1);
    if (session.fd >= 0) {
        return luaL_error(L, "Use :VimSyncDisconnect before joining another file");
    }

    struct address address;
    if (parse_address(address_text, &address) < 0) {
        return luaL_error(L, "Use IP:/absolute/server/path or IP:port:/absolute/server/path");
    }

    int fd = connect_to_server(address.host, address.port);
    if (fd < 0) {
        return luaL_error(L, "Connect: %s", strerror(errno));
    }

    session.fd = fd;
    session.address = copy_string(L, address_text);
    session.connecting = true;
    session.deadline = current_time_ms() + CONNECT_TIMEOUT_MS;

    /* Ask for the file, and start the timer that keeps us in sync. */
    bool ok = queue_message(&session.conn, MSG_OPEN, 0, address.path) == 0;
    if (ok) {
        session.timer = editor_start_timer(L, TIMER_INTERVAL_MS, on_timer);
        ok = session.timer >= 0;
    }
    if (!ok) {
        end_session(L);
        return luaL_error(L, "Could not initialize session");
    }

    sync_once(L, 0);
    lua_pushboolean(L, session.fd >= 0); /* return true if still connected */
    return 1;
}

/* VimSync.save(buf), run by ":w" in the shared tab. Waits until the
 * server has saved everything, so ":wq" doesn't lose the last edit. */
static int vimsync_save(lua_State *L)
{
    if (session.busy || session.fd < 0 || session.buf != luaL_checkinteger(L, 1)) {
        return luaL_error(L, "Disconnected buffer. Use :write! /path/to/draft");
    }
    if (flush_pending_edits(L) < 0) {
        return luaL_error(L, "%s", status_message);
    }
    return 0;
}

/* VimSync.disconnect(), used by :VimSyncDisconnect and when the editor quits. */
static int vimsync_disconnect(lua_State *L)
{
    if (session.fd < 0 || session.busy) {
        return 0;
    }
    if (session.buf != 0 && flush_pending_edits(L) < 0) {
        return 0; /* already disconnected, and a draft was saved */
    }
    end_session(L);
    strcpy(status_message, "Disconnected");
    return 0;
}

/* VimSync.detach(buf), run when the shared buffer is closed. */
static int vimsync_detach(lua_State *L)
{
    if (session.buf == luaL_checkinteger(L, 1)) {
        return vimsync_disconnect(L);
    }
    return 0;
}

/* VimSync.status(), used by :VimSyncStatus. Returns a string like
 * "127.0.0.1:/home/me/notes.txt | revision 4 | synced". */
static int vimsync_status(lua_State *L)
{
    if (session.fd >= 0 && !session.busy) {
        sync_once(L, 0); /* refresh first */
    }

    /* Room for the address, the draft path and a few words. */
    char status[MAX_PATH_LENGTH + PATH_MAX + 256];
    if (session.fd < 0) {
        snprintf(status, sizeof(status), "%s", status_message);
    } else if (session.buf == 0) {
        snprintf(status, sizeof(status), "Connecting to %s", session.address);
    } else {
        const char *state = "synced";
        if (session.dirty || session.sent_text != NULL) {
            state = "saving";
        }
        snprintf(status, sizeof(status), "%s | revision %u | %s",
                 session.address, session.revision, state);
    }

    if (last_draft_path[0] != '\0') {
        size_t used = strlen(status);
        snprintf(status + used, sizeof(status) - used, " | recovery %s", last_draft_path);
    }

    lua_pushstring(L, status);
    return 1;
}

/*
 * Lua calls this when the module is loaded:
 *   package.loadlib(".../vimsync.so", "luaopen_vimsync")()
 * It creates the global VimSync table and the editor commands.
 */
int luaopen_vimsync(lua_State *L)
{
    static const luaL_Reg functions[] = {
        {"connect", vimsync_connect},
        {"save", vimsync_save},
        {"disconnect", vimsync_disconnect},
        {"detach", vimsync_detach},
        {"status", vimsync_status},
        {NULL, NULL}
    };

    /* Build the table {connect = vimsync_connect, save = vimsync_save, ...} */
    lua_newtable(L);
    for (int i = 0; functions[i].name != NULL; i++) {
        lua_pushcfunction(L, functions[i].func);
        lua_setfield(L, -2, functions[i].name);
    }
    lua_pushvalue(L, -1);
    lua_setglobal(L, "VimSync"); /* also make the table the global VimSync */

    editor_run_command(L, "command! -nargs=1 VimSync call luaeval('VimSync.connect(_A)', <q-args>)");
    editor_run_command(L, "command! VimSyncStatus echo luaeval('VimSync.status()')");
    editor_run_command(L, "command! VimSyncDisconnect lua VimSync.disconnect()");

    /* When the editor quits, send whatever is left first. */
    editor_run_command(L, "augroup VimSyncEvents");
    editor_run_command(L, "autocmd! VimLeavePre");
    editor_run_command(L, "autocmd VimLeavePre * lua VimSync.disconnect()");
    editor_run_command(L, "augroup END");
    return 1;
}
