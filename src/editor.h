/*
 * editor.h - small C functions that ask Vim or Neovim to do things
 * (open a tab, read the buffer, replace its lines, start a timer...).
 */
#ifndef VIMSYNC_EDITOR_H
#define VIMSYNC_EDITOR_H

#include <lua.h>

#include "protocol.h"

enum line_ending {
    ENDING_UNKNOWN = -1, /* 'fileformat' is "mac" or something we don't support */
    ENDING_UNIX = 0,     /* lines end with "\n" */
    ENDING_DOS = 1       /* lines end with "\r\n" */
};

/* Cheap facts about a buffer. If none of them changed, the text didn't
 * change either, so we don't need to read the whole buffer again. */
struct buffer_state {
    long change_count;            /* Vim's b:changedtick, goes up on every change */
    int ends_with_newline;        /* the 'endofline' option */
    enum line_ending line_ending; /* from the 'fileformat' option */
};

void editor_run_command(lua_State *L, const char *command);
void editor_print(lua_State *L, const char *message);

int editor_open_shared_tab(lua_State *L, const char *address);
int editor_buffer_is_loaded(lua_State *L, int buf);
struct buffer_state editor_get_buffer_state(lua_State *L, int buf);
char *editor_read_buffer(lua_State *L, int buf, struct buffer_state state, char *error);
void editor_replace_buffer(lua_State *L, int buf, const char *text);
void editor_set_modified(lua_State *L, int buf, int modified);
void editor_detach_buffer(lua_State *L, int buf);

int editor_start_timer(lua_State *L, int interval_ms, lua_CFunction callback);
void editor_stop_timer(lua_State *L, int timer);

#endif
