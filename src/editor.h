#ifndef VIMSYNC_EDITOR_H
#define VIMSYNC_EDITOR_H

#include <lua.h>
#include "wire.h"

struct stamp { long tick; int eol, dos; };

void editor_command(lua_State *L, const char *command);
void editor_message(lua_State *L, const char *message);
int editor_new(lua_State *L, const char *address);
int editor_loaded(lua_State *L, int buf);
struct stamp editor_stamp(lua_State *L, int buf);
char *editor_read(lua_State *L, int buf, struct stamp stamp, char error[VS_ERROR]);
void editor_replace(lua_State *L, int buf, const char *after);
void editor_modified(lua_State *L, int buf, int modified);
void editor_detach(lua_State *L, int buf);
int editor_timer(lua_State *L, int ms, lua_CFunction callback);
void editor_stop_timer(lua_State *L, int timer);

#endif
