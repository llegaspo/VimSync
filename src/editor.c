/*
 * editor.c - talking to Vim / Neovim from C.
 *
 * Our plugin is a Lua module written in C. Both editors give Lua a
 * function vim.call(name, args...) that runs a built-in Vim function such
 * as getbufline() or setbufvar(), and nearly everything here goes through it.
 *
 * A quick reminder of how the Lua C API works: you push values onto a
 * stack, and lua_call() pops a function plus its arguments and pushes the
 * results back.
 *   lua_push...(L, x)  put x on top of the stack
 *   lua_pop(L, n)      remove the top n values
 *   index -1           the top of the stack, -2 is the value below it, ...
 * The "stack:" comments below show what is on the stack after each line.
 *
 * Neovim and classic Vim mostly work the same way. The differences are
 * marked with VIMSYNC_CLASSIC, which the Makefile defines for the classic
 * Vim build.
 */
#include "editor.h"

#include <lauxlib.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------
 * Helpers for calling Vim functions
 * ------------------------------------------------------------------------ */

/* Calling a Vim function takes three steps:
 *   begin_vim_call(L, "name");  push the arguments;  end_vim_call(L, ...);
 * This first step pushes vim.call and the function's name. */
static void begin_vim_call(lua_State *L, const char *function_name)
{
    lua_getglobal(L, "vim");          /* stack: vim */
    lua_getfield(L, -1, "call");      /* stack: vim, vim.call */
    lua_remove(L, -2);                /* stack: vim.call */
    lua_pushstring(L, function_name); /* stack: vim.call, name */
}

/* Run vim.call(name, args...). It leaves `result_count` results on the stack. */
static void end_vim_call(lua_State *L, int arg_count, int result_count)
{
    lua_call(L, arg_count + 1, result_count); /* +1: the name is an argument too */
}

/* Pop the value on top of the stack and return it as a number. Some Vim
 * functions give back true/false instead of 1/0, so handle both. */
static long pop_number(lua_State *L)
{
    long value;
    if (lua_isboolean(L, -1)) {
        value = lua_toboolean(L, -1);
    } else {
        value = (long)lua_tointeger(L, -1);
    }
    lua_pop(L, 1);
    return value;
}

/* len(list) for the list at stack position `index` (a positive index,
 * from lua_gettop()). The list stays where it is. */
static long list_length(lua_State *L, int index)
{
    begin_vim_call(L, "len");
    lua_pushvalue(L, index);
    end_vim_call(L, 1, 1);
    return pop_number(L);
}

#ifdef VIMSYNC_CLASSIC
/* Classic Vim doesn't turn a plain Lua table into a Vim List or Dict for
 * us. This swaps the table on top of the stack for vim.list(table) or
 * vim.dict(table). */
static void convert_table(lua_State *L, const char *kind)
{
    lua_getglobal(L, "vim");     /* stack: table, vim */
    lua_getfield(L, -1, kind);   /* stack: table, vim, vim.list */
    lua_remove(L, -2);           /* stack: table, vim.list */
    lua_insert(L, -2);           /* stack: vim.list, table */
    lua_call(L, 1, 1);           /* stack: converted table */
}
#else
/* Neovim converts plain Lua tables by itself, so there is nothing to do. */
static void convert_table(lua_State *L, const char *kind)
{
    (void)L;
    (void)kind;
}
#endif

/* getbufvar(buf, name): leaves the value on the stack. */
static void push_buffer_variable(lua_State *L, int buf, const char *name)
{
    begin_vim_call(L, "getbufvar");
    lua_pushinteger(L, buf);
    lua_pushstring(L, name);
    end_vim_call(L, 2, 1);
}

/* setbufvar(buf, name, value) for a number value */
static void set_buffer_number(lua_State *L, int buf, const char *name, long value)
{
    begin_vim_call(L, "setbufvar");
    lua_pushinteger(L, buf);
    lua_pushstring(L, name);
    lua_pushinteger(L, value);
    end_vim_call(L, 3, 0);
}

/* setbufvar(buf, name, value) for a string value */
static void set_buffer_string(lua_State *L, int buf, const char *name, const char *value)
{
    begin_vim_call(L, "setbufvar");
    lua_pushinteger(L, buf);
    lua_pushstring(L, name);
    lua_pushstring(L, value);
    end_vim_call(L, 3, 0);
}

/* ------------------------------------------------------------------------
 * Editor functions used by plugin.c
 * ------------------------------------------------------------------------ */

/* Run an Ex command, like typing ":<command>". */
void editor_run_command(lua_State *L, const char *command)
{
    lua_getglobal(L, "vim");
#ifdef VIMSYNC_CLASSIC
    lua_getfield(L, -1, "command");       /* stack: vim, vim.command */
#else
    lua_getfield(L, -1, "api");           /* stack: vim, vim.api */
    lua_remove(L, -2);                    /* stack: vim.api */
    lua_getfield(L, -1, "nvim_command");  /* stack: vim.api, nvim_command */
#endif
    lua_remove(L, -2);                    /* stack: the command function */
    lua_pushstring(L, command);
    lua_call(L, 1, 0);
}

/* Show "VimSync: <message>" at the bottom of the editor. */
void editor_print(lua_State *L, const char *message)
{
    lua_getglobal(L, "print");
    lua_pushfstring(L, "VimSync: %s", message);
    lua_call(L, 1, 0);
}

/* Open a new tab for the shared document and return its buffer number. */
int editor_open_shared_tab(lua_State *L, const char *address)
{
    /* We send and receive UTF-8, so the editor has to use UTF-8 too. */
    begin_vim_call(L, "eval");
    lua_pushstring(L, "&encoding");
    end_vim_call(L, 1, 1);
    const char *encoding = lua_tostring(L, -1);
    bool is_utf8 = encoding != NULL && strcmp(encoding, "utf-8") == 0;
    lua_pop(L, 1);
    if (!is_utf8) {
        return luaL_error(L, "Set the editor encoding to utf-8 before connecting");
    }

    /* Open an empty tab and find out its buffer number. */
    editor_run_command(L, "noautocmd keepalt tabnew");
    begin_vim_call(L, "bufnr");
    lua_pushstring(L, "%");
    end_vim_call(L, 1, 1);
    int buf = (int)pop_number(L);

    /* buftype=acwrite: ":w" runs our BufWriteCmd handler instead of
     *                  writing a local file.
     * bufhidden=hide:  keep the buffer loaded while its tab is hidden, so
     *                  it still gets updates in the background. */
    editor_run_command(L, "setlocal buftype=acwrite bufhidden=hide noswapfile nomodeline nofixendofline");

    /* Name the buffer "vimsync://<buf>/<address>" so the user can see
     * what it is. fnameescape() escapes spaces and other special characters. */
    begin_vim_call(L, "fnameescape");
    lua_pushfstring(L, "vimsync://%d/%s", buf, address);
    end_vim_call(L, 1, 1);                       /* stack: escaped name */
    lua_pushfstring(L, "silent noautocmd keepalt file %s", lua_tostring(L, -1));
    editor_run_command(L, lua_tostring(L, -1));  /* stack: escaped name, command */
    lua_pop(L, 2);

    /* ":w" calls VimSync.save(buf). Closing the buffer calls VimSync.detach(buf). */
    char command[160];
    snprintf(command, sizeof(command),
             "autocmd VimSyncEvents BufWriteCmd <buffer=%d> lua VimSync.save(%d)", buf, buf);
    editor_run_command(L, command);
    snprintf(command, sizeof(command),
             "autocmd VimSyncEvents BufUnload <buffer=%d> lua VimSync.detach(%d)", buf, buf);
    editor_run_command(L, command);
    return buf;
}

int editor_buffer_is_loaded(lua_State *L, int buf)
{
    begin_vim_call(L, "bufloaded");
    lua_pushinteger(L, buf);
    end_vim_call(L, 1, 1);
    return (int)pop_number(L);
}

struct buffer_state editor_get_buffer_state(lua_State *L, int buf)
{
    struct buffer_state state;

    push_buffer_variable(L, buf, "changedtick");
    state.change_count = pop_number(L);

    push_buffer_variable(L, buf, "&endofline");
    state.ends_with_newline = (int)pop_number(L);

    push_buffer_variable(L, buf, "&fileformat");
    const char *format = lua_tostring(L, -1);
    if (format != NULL && strcmp(format, "dos") == 0) {
        state.line_ending = ENDING_DOS;
    } else if (format != NULL && strcmp(format, "unix") == 0) {
        state.line_ending = ENDING_UNIX;
    } else {
        state.line_ending = ENDING_UNKNOWN;
    }
    lua_pop(L, 1);

    return state;
}

/*
 * Read the whole buffer as one malloc'd string, the same bytes the file
 * would have on disk. Returns NULL and fills `error` if the buffer holds
 * something we can't sync.
 */
char *editor_read_buffer(lua_State *L, int buf, struct buffer_state state, char *error)
{
    if (state.line_ending == ENDING_UNKNOWN) {
        strcpy(error, "Choose unix or dos fileformat");
        return NULL;
    }
    const char *newline = "\n";
    if (state.line_ending == ENDING_DOS) {
        newline = "\r\n";
    }

    /* Get every line as a list: getbufline(buf, 1, "$") */
    begin_vim_call(L, "getbufline");
    lua_pushinteger(L, buf);
    lua_pushinteger(L, 1);
    lua_pushstring(L, "$");
    end_vim_call(L, 3, 1);                  /* stack: lines */
    int lines_index = lua_gettop(L);
    long line_count = list_length(L, lines_index);

    /* Glue the lines together. A byte_queue works as a growable string. */
    struct byte_queue text = {0};
    for (long i = 1; i <= line_count; i++) {
        lua_pushinteger(L, i);
        lua_gettable(L, lines_index);       /* stack: lines, line i */
        size_t length;
        const char *line = lua_tolstring(L, -1, &length);

        /* Every line ends with a newline, except the last one when
         * 'endofline' is off. */
        size_t ending_length = 0;
        if (i < line_count || state.ends_with_newline) {
            ending_length = strlen(newline);
        }

        /* Vim shows a NUL byte inside a line as "\n", so a '\n' in a line
         * means binary data. A '\r' would break our line endings. */
        bool bad_line = line == NULL ||
                        memchr(line, '\n', length) != NULL ||
                        memchr(line, '\r', length) != NULL ||
                        !is_valid_text(line, length);
        bool too_big = text.length + length + ending_length > MAX_TEXT_SIZE;
        if (bad_line || too_big) {
            strcpy(error, "Buffer exceeds 256 KiB or contains unsupported binary/text characters");
            lua_pop(L, 2);                  /* the line and the list */
            free(text.data);
            return NULL;
        }

        bool ok = queue_append(&text, line, length) == 0 &&
                  queue_append(&text, newline, ending_length) == 0;
        lua_pop(L, 1);                      /* stack: lines */
        if (!ok) {
            strcpy(error, "Out of memory while reading buffer");
            lua_pop(L, 1);
            free(text.data);
            return NULL;
        }
    }
    lua_pop(L, 1);                          /* stack: (empty again) */

    /* End with '\0' so the result is a normal C string. */
    if (queue_append(&text, "", 1) < 0) {
        strcpy(error, "Out of memory");
        free(text.data);
        return NULL;
    }
    return (char *)text.data;
}

/* Split text into lines and push them as a Lua table {"line 1", "line 2", ...}.
 * The "\n" or "\r\n" at the end of each line is left out.
 * Returns the number of lines. */
static int push_lines_table(lua_State *L, const char *text)
{
    lua_newtable(L);
    int count = 0;
    const char *line = text;
    while (true) {
        const char *newline = strchr(line, '\n');
        size_t length;
        if (newline != NULL) {
            length = (size_t)(newline - line);
        } else {
            length = strlen(line);
        }
        if (length > 0 && line[length - 1] == '\r') {
            length--; /* drop the '\r' of "\r\n" */
        }

        lua_pushlstring(L, line, length);
        count++;
        lua_rawseti(L, -2, count);          /* table[count] = line */

        if (newline == NULL) {
            break;                          /* that was the last line */
        }
        line = newline + 1;
        if (*line == '\0') {
            break;                          /* text ended with a newline */
        }
    }
    return count;
}

/* Does the buffer have a line number `line`? getbufline() gives an empty
 * list when it doesn't. */
static bool buffer_has_line(lua_State *L, int buf, int line)
{
    begin_vim_call(L, "getbufline");
    lua_pushinteger(L, buf);
    lua_pushinteger(L, line);
    end_vim_call(L, 2, 1);                  /* stack: list */
    long length = list_length(L, lua_gettop(L));
    lua_pop(L, 1);
    return length > 0;
}

/* Replace everything in the buffer with `text`. */
void editor_replace_buffer(lua_State *L, int buf, const char *text)
{
    /* setbufline(buf, 1, lines) overwrites the buffer from line 1 down,
     * all in one editor call, so the user never sees half an update. */
    begin_vim_call(L, "setbufline");
    lua_pushinteger(L, buf);
    lua_pushinteger(L, 1);
    int line_count = push_lines_table(L, text);
    convert_table(L, "list");
    end_vim_call(L, 3, 1);
    if (pop_number(L) != 0) {
        luaL_error(L, "Could not replace the shared buffer");
    }

    /* If the old text had more lines, delete the leftovers at the end. */
    if (buffer_has_line(L, buf, line_count + 1)) {
        begin_vim_call(L, "deletebufline");
        lua_pushinteger(L, buf);
        lua_pushinteger(L, line_count + 1);
        lua_pushstring(L, "$");
        end_vim_call(L, 3, 1);
        if (pop_number(L) != 0) {
            luaL_error(L, "Could not remove old lines");
        }
    }

    /* Match 'endofline' and 'fileformat' to the new text, so reading the
     * buffer back gives exactly the same bytes. */
    size_t length = strlen(text);
    bool ends_with_newline = length > 0 && text[length - 1] == '\n';
    set_buffer_number(L, buf, "&endofline", ends_with_newline);
    if (strstr(text, "\r\n") != NULL) {
        set_buffer_string(L, buf, "&fileformat", "dos");
    } else {
        set_buffer_string(L, buf, "&fileformat", "unix");
    }
    editor_set_modified(L, buf, 0);
}

/* Turn the "[+]" (modified) marker on or off. */
void editor_set_modified(lua_State *L, int buf, int modified)
{
    set_buffer_number(L, buf, "&modified", modified);
}

/* After disconnecting: remove our autocommands and turn the tab into a
 * normal read-only buffer, so ":write! /some/file" can still save it. */
void editor_detach_buffer(lua_State *L, int buf)
{
    char command[96];
    snprintf(command, sizeof(command), "autocmd! VimSyncEvents * <buffer=%d>", buf);
    editor_run_command(L, command);
    set_buffer_string(L, buf, "&buftype", "");
    set_buffer_number(L, buf, "&readonly", 1);
}

/* Call `callback` every interval_ms milliseconds, forever.
 * Returns the timer's id (for editor_stop_timer). */
int editor_start_timer(lua_State *L, int interval_ms, lua_CFunction callback)
{
    /* timer_start(interval, callback, {"repeat": -1})   -1 = repeat forever */
    begin_vim_call(L, "timer_start");
    lua_pushinteger(L, interval_ms);
    lua_pushcfunction(L, callback);
    lua_newtable(L);
    lua_pushinteger(L, -1);
    lua_setfield(L, -2, "repeat");
    convert_table(L, "dict");
    end_vim_call(L, 3, 1);
    return (int)pop_number(L);
}

void editor_stop_timer(lua_State *L, int timer)
{
    begin_vim_call(L, "timer_stop");
    lua_pushinteger(L, timer);
    end_vim_call(L, 1, 0);
}
