/*
 * plugin.c - the editor side of VimSync.
 *
 * This file becomes vimsync.so, a Lua module that Vim or Neovim loads.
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
#define FLUSH_TIMEOUT_MS 2500    /* how long ":w" waits for everything to be saved */

/* One editor can only be connected to one document at a time, so all of
 * the connection's state lives in this single global struct. */
static struct session {
    int fd;                         /* socket to the server; -1 = not connected */
    int timer;                      /* our repeating timer's id; -1 = none */
    bool connecting;                /* connect() hasn't finished yet */
    int buf;                        /* buffer number of the shared tab; 0 = not opened yet */
    bool dirty;                     /* the buffer has changes we haven't sent yet */
    bool busy;                      /* we're inside sync_once(); don't start another one */
    int64_t deadline;               /* when to give up waiting for the server */
    uint32_t revision;              /* latest revision the server told us about */
    struct connection conn;
    struct message incoming;        /* see the note in sync_with_server() */
    struct buffer_state last_state; /* buffer state the last time we read it */
    char *address;                  /* what the user typed after :VimSync */
    char *local_text;               /* the buffer's text, the last time we read it */
    char *server_text;              /* the server's latest text */
    char *sent_text;                /* the EDIT we're waiting on; NULL = none */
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
    lua_pushfstring(L, "Local recovery copy: %s", path);
    editor_print(L, lua_tostring(L, -1));
    lua_pop(L, 1);
    return 0;
}

/* ------------------------------------------------------------------------
 * Starting and ending a session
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
 * Syncing
 * ------------------------------------------------------------------------ */

static bool same_buffer_state(struct buffer_state a, struct buffer_state b)
{
    return a.change_count == b.change_count &&
           a.ends_with_newline == b.ends_with_newline &&
           a.line_ending == b.line_ending;
}

/* If the user changed the buffer since last time, read the new text and
 * mark it as dirty (not sent yet). Returns 0, or -1 with `error` filled. */
static int check_buffer_for_changes(lua_State *L, char *error)
{
    if (session.buf == 0) {
        return 0; /* the tab isn't open yet */
    }
    if (!editor_buffer_is_loaded(L, session.buf)) {
        strcpy(error, "Shared buffer was unloaded");
        return -1;
    }

    /* Reading the whole buffer costs time, so check the cheap counters first. */
    struct buffer_state now = editor_get_buffer_state(L, session.buf);
    if (same_buffer_state(now, session.last_state)) {
        return 0;
    }

    char *text = editor_read_buffer(L, session.buf, now, error);
    if (text == NULL) {
        return -1;
    }
    session.last_state = now;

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

/* Handle one STATE, SAVED or FAILURE message from the server.
 * Returns 0, or -1 with `error` filled (which disconnects us). */
static int handle_server_message(lua_State *L, struct message *msg, char *error)
{
    if (msg->type == MSG_FAILURE) {
        snprintf(error, ERROR_SIZE, "%s", msg->text);
        return -1;
    }

    /* SAVED = the server stored OUR edit. STATE = the server's text
     * changed (first message, or someone else's edit). */
    bool is_saved = (msg->type == MSG_SAVED);

    /* Sanity checks: revisions never go backwards, and a SAVED must be
     * for exactly the text we sent. */
    bool valid = (is_saved || msg->type == MSG_STATE) &&
                 msg->revision != 0 &&
                 msg->revision >= session.revision &&
                 is_valid_text(msg->text, msg->length);
    if (is_saved && (session.sent_text == NULL || strcmp(session.sent_text, msg->text) != 0)) {
        valid = false;
    }
    if (!valid) {
        strcpy(error, "Invalid server snapshot");
        return -1;
    }

    /* The very first message is the file itself: open a tab for it. */
    bool first_message = (session.buf == 0);
    if (first_message) {
        session.buf = editor_open_shared_tab(L, session.address);
        session.local_text = copy_string(L, "");
    }

    /* Someone else's text is about to replace typing the server never
     * got. Save our version to a draft file first. */
    bool has_unsaved_typing = session.dirty || session.sent_text != NULL;
    if (!is_saved && !first_message && has_unsaved_typing &&
        strcmp(session.local_text, msg->text) != 0 &&
        strcmp(session.local_text, session.server_text) != 0) {
        if (save_draft(L, session.local_text) < 0) {
            strcpy(error, "Could not preserve local edits before a remote replacement");
            return -1;
        }
    }

    /* Put the server's text in the buffer. One exception: a SAVED for an
     * older edit while the user has typed more since then. Replacing the
     * buffer would erase that newer typing, which we send next instead. */
    if (!is_saved || !session.dirty) {
        if (first_message || strcmp(session.local_text, msg->text) != 0) {
            editor_replace_buffer(L, session.buf, msg->text);
            char *new_local = copy_string(L, msg->text);
            free(session.local_text);
            session.local_text = new_local;
        } else {
            editor_set_modified(L, session.buf, 0);
        }
        /* Remember the buffer as it is now, so the change WE just made
         * isn't mistaken for typing and sent back to the server. */
        session.last_state = editor_get_buffer_state(L, session.buf);
        session.dirty = false;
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

/* Fill `error` with "Connection: <reason>" and return -1. */
static int connection_error(char *error)
{
    snprintf(error, ERROR_SIZE, "Connection: %s", strerror(errno));
    return -1;
}

/*
 * One round of syncing: read the buffer, send, receive.
 * Only the first poll() may wait (up to timeout_ms); timer calls pass 0
 * so typing never lags. Returns 0, or -1 with `error` filled.
 */
static int sync_with_server(lua_State *L, int timeout_ms, char *error)
{
    if (check_buffer_for_changes(L, error) < 0) {
        return -1;
    }

    /* Loop a few times so one call can send, receive a reply, and send
     * again. 64 rounds is just a safety limit. */
    for (int round = 0; round < 64; round++) {
        if (send_edit_if_needed(L) < 0) {
            return connection_error(error);
        }

        bool waiting_for_server = (session.buf == 0 || session.sent_text != NULL);
        if (waiting_for_server && current_time_ms() >= session.deadline) {
            strcpy(error, "Timed out waiting for the server");
            return -1;
        }

        struct pollfd pfd;
        pfd.fd = session.fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (session.connecting || session.conn.outgoing.length > 0) {
            pfd.events |= POLLOUT;
        }

        int wait_ms = 0;
        if (round == 0) {
            wait_ms = timeout_ms;
        }
        int ready = poll(&pfd, 1, wait_ms);
        if (ready < 0 && errno == EINTR) {
            return 0;
        }
        if (ready < 0) {
            return connection_error(error);
        }
        if (ready == 0) {
            return 0; /* nothing more to do right now */
        }

        if (session.connecting) {
            if (finish_connecting(session.fd) < 0) {
                return connection_error(error);
            }
            session.connecting = false;
        }

        if ((pfd.revents & POLLOUT) && send_bytes(&session.conn, session.fd) < 0) {
            return connection_error(error);
        }

        if (pfd.revents & (POLLIN | POLLHUP)) {
            if (receive_bytes(&session.conn, session.fd) < 0) {
                return connection_error(error);
            }
            /* Handle every complete message we have. The message is kept in
             * session.incoming (not a local variable) because an editor
             * call can raise a Lua error, which jumps right out of this
             * function. end_session() can still free it then. */
            while (true) {
                int result = next_message(&session.conn, &session.incoming);
                if (result == 0) {
                    break;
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

        if (pfd.revents & (POLLERR | POLLNVAL)) {
            errno = ECONNRESET;
            return connection_error(error);
        }
    }
    return 0;
}

/* sync_with_server() packaged as a Lua function, so it can run inside
 * lua_pcall(). Argument 1 is the timeout in milliseconds. */
static int sync_step_for_pcall(lua_State *L)
{
    char error[ERROR_SIZE];
    int timeout_ms = (int)lua_tointeger(L, 1);
    if (sync_with_server(L, timeout_ms, error) < 0) {
        return luaL_error(L, "%s", error);
    }
    return 0;
}

/*
 * Run one sync step safely. Editor functions report problems by raising
 * a Lua error, which jumps (longjmp) straight out of our C code. lua_pcall()
 * catches that, so we can always clean up: on any error we save a draft
 * and disconnect. Returns 0, or -1 if we got disconnected.
 */
static int sync_once(lua_State *L, int timeout_ms)
{
    lua_pushcfunction(L, sync_step_for_pcall);
    lua_pushinteger(L, timeout_ms);

    session.busy = true;
    int failed = lua_pcall(L, 1, 0, 0);
    session.busy = false;

    if (failed) {
        disconnect_with_error(L, lua_tostring(L, -1)); /* the error message is on top */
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

/* Keep syncing (for up to 2.5 s) until the server has saved everything. */
static int flush_pending_edits(lua_State *L)
{
    int64_t give_up_at = current_time_ms() + FLUSH_TIMEOUT_MS;
    do {
        if (sync_once(L, 0) < 0) {
            return -1;
        }
        bool all_saved = !session.dirty &&
                         session.sent_text == NULL &&
                         session.conn.outgoing.length == 0;
        if (all_saved) {
            return 0;
        }
        if (sync_once(L, 50) < 0) {
            return -1;
        }
    } while (current_time_ms() < give_up_at);

    disconnect_with_error(L, "Save acknowledgement timed out");
    return -1;
}

/* ------------------------------------------------------------------------
 * Functions the editor calls (VimSync.connect(), VimSync.save(), ...)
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
    lua_pushboolean(L, session.fd >= 0);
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

    if (session.fd < 0) {
        lua_pushstring(L, status_message);
    } else if (session.buf == 0) {
        lua_pushfstring(L, "Connecting to %s", session.address);
    } else {
        /* lua_pushfstring() has no %u, so format the number ourselves. */
        char revision[24];
        snprintf(revision, sizeof(revision), "%u", session.revision);
        const char *state = "synced";
        if (session.dirty || session.sent_text != NULL) {
            state = "saving";
        }
        lua_pushfstring(L, "%s | revision %s | %s", session.address, revision, state);
    }

    if (last_draft_path[0] != '\0') {
        lua_pushfstring(L, " | recovery %s", last_draft_path);
        lua_concat(L, 2); /* join the two strings on top of the stack */
    }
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

    lua_newtable(L);
    for (int i = 0; functions[i].name != NULL; i++) {
        lua_pushcfunction(L, functions[i].func);
        lua_setfield(L, -2, functions[i].name); /* table.connect = vimsync_connect, ... */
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
