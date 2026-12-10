/*
 * editor.h - small C functions that ask Vim to do things
 * (open a tab, read the buffer, replace its lines, start a timer...).
 */
#ifndef VIMSYNC_EDITOR_H
#define VIMSYNC_EDITOR_H

#include <lua.h>

#include "protocol.h"

void editor_run_command(lua_State *L, const char *command);
void editor_print(lua_State *L, const char *message);

int editor_open_shared_tab(lua_State *L, const char *address);
int editor_buffer_is_loaded(lua_State *L, int buf);
char *editor_read_buffer(lua_State *L, int buf, char *error);
long editor_line_count(lua_State *L, int buf);
void editor_replace_buffer(lua_State *L, int buf, const char *text);
void editor_set_modified(lua_State *L, int buf, int modified);
void editor_detach_buffer(lua_State *L, int buf);

int editor_start_timer(lua_State *L, int interval_ms, lua_CFunction callback);
void editor_stop_timer(lua_State *L, int timer);

#endif
