#include "editor.h"

#include <lauxlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Vim and Neovim both expose their built-in functions through vim.call(). */
static void call(lua_State *L, const char *name, int nargs, int results)
{
    int first = lua_gettop(L) - nargs + 1;
    lua_getglobal(L, "vim");
    lua_getfield(L, -1, "call");
    lua_remove(L, -2);
    lua_insert(L, first);
    lua_pushstring(L, name);
    lua_insert(L, first + 1);
    lua_call(L, nargs + 1, results);
}

#ifdef VIMSYNC_NVIM
/* Neovim converts plain Lua tables to editor Lists and Dicts itself. */
static void vim_container(lua_State *L, const char *kind) { (void)L; (void)kind; }
#else
/* Vim represents Lists and Dicts as userdata. */
static void vim_container(lua_State *L, const char *kind)
{
    lua_getglobal(L, "vim");
    lua_getfield(L, -1, kind);
    lua_remove(L, -2);
    lua_insert(L, -2);
    lua_call(L, 1, 1);
}
#endif

static long number(lua_State *L)
{
    long n = lua_isboolean(L, -1) ? lua_toboolean(L, -1) : (long)lua_tointeger(L, -1);
    lua_pop(L, 1);
    return n;
}

void editor_command(lua_State *L, const char *command)
{
    lua_getglobal(L, "vim");
#ifdef VIMSYNC_NVIM
    lua_getfield(L, -1, "api");
    lua_remove(L, -2);
    lua_getfield(L, -1, "nvim_command");
#else
    lua_getfield(L, -1, "command");
#endif
    lua_remove(L, -2);
    lua_pushstring(L, command);
    lua_call(L, 1, 0);
}

void editor_message(lua_State *L, const char *message)
{
    lua_getglobal(L, "print");
    lua_pushfstring(L, "VimSync: %s", message);
    lua_call(L, 1, 0);
}

int editor_new(lua_State *L, const char *address)
{
    lua_pushstring(L, "&encoding");
    call(L, "eval", 1, 1);
    int utf8 = !strcmp(lua_tostring(L, -1), "utf-8");
    lua_pop(L, 1);
    if (!utf8) return luaL_error(L, "Set the editor encoding to utf-8 before connecting");
    editor_command(L, "noautocmd keepalt tabnew");
    lua_pushstring(L, "%");
    call(L, "bufnr", 1, 1);
    int buf = (int)number(L);
    editor_command(L, "setlocal buftype=acwrite bufhidden=hide noswapfile nomodeline nofixendofline");
    lua_pushfstring(L, "vimsync://%d/%s", buf, address);
    call(L, "fnameescape", 1, 1);
    lua_pushfstring(L, "silent noautocmd keepalt file %s", lua_tostring(L, -1));
    editor_command(L, lua_tostring(L, -1));
    lua_pop(L, 2);
    char cmd[160];
    snprintf(cmd, sizeof(cmd), "autocmd VimSyncEvents BufWriteCmd <buffer=%d> lua VimSync.save(%d)", buf, buf);
    editor_command(L, cmd);
    snprintf(cmd, sizeof(cmd), "autocmd VimSyncEvents BufUnload <buffer=%d> lua VimSync.detach(%d)", buf, buf);
    editor_command(L, cmd);
    return buf;
}

int editor_loaded(lua_State *L, int buf)
{
    lua_pushinteger(L, buf);
    call(L, "bufloaded", 1, 1);
    return (int)number(L);
}

static void getvar(lua_State *L, int buf, const char *name)
{
    lua_pushinteger(L, buf);
    lua_pushstring(L, name);
    call(L, "getbufvar", 2, 1);
}

struct stamp editor_stamp(lua_State *L, int buf)
{
    struct stamp s;
    getvar(L, buf, "changedtick");
    s.tick = number(L);
    getvar(L, buf, "&endofline");
    s.eol = (int)number(L);
    getvar(L, buf, "&fileformat");
    const char *format = lua_tostring(L, -1);
    s.dos = format && !strcmp(format, "dos") ? 1 : format && !strcmp(format, "unix") ? 0 : -1;
    lua_pop(L, 1);
    return s;
}

char *editor_read(lua_State *L, int buf, struct stamp stamp, char error[VS_ERROR])
{
    lua_pushinteger(L, buf);
    lua_pushinteger(L, 1);
    lua_pushstring(L, "$");
    call(L, "getbufline", 3, 1);
    lua_pushvalue(L, -1);
    call(L, "len", 1, 1);
    long count = number(L);
    struct bytes bytes = {0};
    if (stamp.dos < 0) { strcpy(error, "Choose unix or dos fileformat"); goto failed; }
    for (long line = 1; line <= count; ++line) {
        lua_pushinteger(L, line);
        lua_gettable(L, -2);
        size_t n;
        const char *s = lua_tolstring(L, -1, &n);
        size_t eol = line < count || stamp.eol ? (stamp.dos ? 2u : 1u) : 0;
        if (!s || memchr(s, '\n', n) || memchr(s, '\r', n) || !text_valid(s, n) ||
            bytes.end + n + eol > VS_TEXT_MAX) {
            strcpy(error, "Buffer exceeds 256 KiB or contains unsupported binary/text characters");
            lua_pop(L, 1);
            goto failed;
        }
        int ok = bytes_add(&bytes, s, n) == 0 && bytes_add(&bytes, stamp.dos ? "\r\n" : "\n", eol) == 0;
        lua_pop(L, 1);
        if (!ok) { strcpy(error, "Out of memory while reading buffer"); goto failed; }
    }
    if (bytes_add(&bytes, "", 1) < 0) { strcpy(error, "Out of memory"); goto failed; }
    lua_pop(L, 1);
    return (char *)bytes.data;
failed:
    free(bytes.data);
    lua_pop(L, 1);
    return NULL;
}

static void set_number(lua_State *L, int buf, const char *name, int value)
{
    lua_pushinteger(L, buf);
    lua_pushstring(L, name);
    lua_pushinteger(L, value);
    call(L, "setbufvar", 3, 0);
}

void editor_modified(lua_State *L, int buf, int modified)
{
    set_number(L, buf, "&modified", modified);
}

void editor_detach(lua_State *L, int buf)
{
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "autocmd! VimSyncEvents * <buffer=%d>", buf);
    editor_command(L, cmd);
    lua_pushinteger(L, buf);
    lua_pushstring(L, "&buftype");
    lua_pushstring(L, "");
    call(L, "setbufvar", 3, 0);
    set_number(L, buf, "&readonly", 1);
}

void editor_replace(lua_State *L, int buf, const char *after)
{
    /* One editor callback owns the entire replacement, including trimming old lines. */
    lua_pushinteger(L, buf);
    lua_pushinteger(L, 1);
    lua_newtable(L);
    const char *line = after;
    int rows = 0;
    do {
        const char *end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line) : strlen(line);
        if (n && line[n - 1] == '\r') --n;
        lua_pushlstring(L, line, n);
        lua_rawseti(L, -2, ++rows);
        line = end ? end + 1 : "";
    } while (*line);
    vim_container(L, "list");
    call(L, "setbufline", 3, 1);
    if (number(L)) luaL_error(L, "Could not replace the shared buffer");
    lua_pushinteger(L, buf);
    lua_pushinteger(L, rows + 1);
    call(L, "getbufline", 2, 1);
    call(L, "len", 1, 1);
    if (number(L)) {
        lua_pushinteger(L, buf);
        lua_pushinteger(L, rows + 1);
        lua_pushstring(L, "$");
        call(L, "deletebufline", 3, 1);
        if (number(L)) luaL_error(L, "Could not remove old lines");
    }
    size_t n = strlen(after);
    set_number(L, buf, "&endofline", n && after[n - 1] == '\n');
    /* Text without any line ending says nothing about the format, so keep the buffer's. */
    const char *nl = strchr(after, '\n');
    if (nl) {
        lua_pushinteger(L, buf);
        lua_pushstring(L, "&fileformat");
        lua_pushstring(L, nl > after && nl[-1] == '\r' ? "dos" : "unix");
        call(L, "setbufvar", 3, 0);
    }
    editor_modified(L, buf, 0);
}

int editor_timer(lua_State *L, int ms, lua_CFunction callback)
{
    lua_pushinteger(L, ms);
    lua_pushcfunction(L, callback);
    lua_newtable(L);
    lua_pushinteger(L, -1);
    lua_setfield(L, -2, "repeat");
    vim_container(L, "dict");
    call(L, "timer_start", 3, 1);
    return (int)number(L);
}

void editor_stop_timer(lua_State *L, int timer)
{
    lua_pushinteger(L, timer);
    call(L, "timer_stop", 1, 0);
}
