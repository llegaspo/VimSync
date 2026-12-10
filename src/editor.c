/*
 * editor.c - asking Vim to do things (open a tab, read the buffer,
 * change its lines, start a timer, ...).
 *
 * Our plugin is a Lua module, and Vim only lets Lua code in. Vim gives
 * Lua the function vim.call(), which runs any Vim function:
 *
 *     vim.call("getbufvar", 3, "changedtick")    -- like :echo getbufvar(3, "changedtick")
 *
 * C code uses Lua through a "stack": you push the function and its
 * arguments, call it, and the answer is left on top of the stack. Our
 * call_vim() does all of that, and you use it a bit like printf():
 *
 *     call_vim(L, "getbufvar", "is", buf, "changedtick");
 *     long count = pop_number(L);
 *
 * "is" says the arguments are an int and a string. pop_number() then
 * takes the answer off the stack.
 *
 * Only the first section of this file uses the Lua stack directly. After
 * that it's plain C, except for two marked spots (reading the lines of a
 * list, and starting a timer).
 */
#include "editor.h"

#include <lauxlib.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------
 * Talking to Lua: the only section that uses the Lua stack
 *
 *   lua_push...(L, x)  put x on top of the stack
 *   lua_pop(L, n)      remove the top n values
 *   index -1           the top of the stack, -2 is the value below it, ...
 * The "stack:" comments show what is on the stack after each line.
 * ------------------------------------------------------------------------ */

/* Vim doesn't turn a Lua table into a Vim List or Dict by itself, so swap
 * the table on top of the stack for vim.list(table) or vim.dict(table). */
static void convert_table(lua_State *L, const char *kind)
{
    lua_getglobal(L, "vim");     /* stack: table, vim */
    lua_getfield(L, -1, kind);   /* stack: table, vim, vim.list */
    lua_remove(L, -2);           /* stack: table, vim.list */
    lua_insert(L, -2);           /* stack: vim.list, table */
    lua_call(L, 1, 1);           /* stack: the converted table */
}

/* Push `text` as a list of its lines: "one\ntwo\n" becomes ["one", "two"].
 * The "\n" or "\r\n" at the end of each line is left out. */
static void push_lines(lua_State *L, const char *text)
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
        lua_rawseti(L, -2, count);          /* list[count] = line */

        if (newline == NULL) {
            break;                          /* that was the last line */
        }
        line = newline + 1;
        if (*line == '\0') {
            break;                          /* text ended with a newline */
        }
    }
    convert_table(L, "list");
}

/* Push vim.call and the name of the Vim function we want it to run. */
static void push_vim_call(lua_State *L, const char *function)
{
    lua_getglobal(L, "vim");          /* stack: vim */
    lua_getfield(L, -1, "call");      /* stack: vim, vim.call */
    lua_remove(L, -2);                /* stack: vim.call */
    lua_pushstring(L, function);      /* stack: vim.call, name */
}

/*
 * Run the Vim function `function` and leave its answer on the stack.
 * `types` has one letter per argument, like a printf() format:
 *   'i'  an int
 *   's'  a string
 *   'L'  a string, passed to Vim as a list of its lines (see push_lines)
 * Example:  call_vim(L, "setbufvar", "isi", buf, "&modified", 1);
 * Always take the answer off with pop_number(), pop_string() or pop_ignore().
 */
static void call_vim(lua_State *L, const char *function, const char *types, ...)
{
    push_vim_call(L, function);       /* stack: vim.call, name */

    va_list args;
    va_start(args, types);
    for (int i = 0; types[i] != '\0'; i++) {
        if (types[i] == 'i') {
            lua_pushinteger(L, va_arg(args, int));
        } else if (types[i] == 's') {
            lua_pushstring(L, va_arg(args, const char *));
        } else {
            push_lines(L, va_arg(args, const char *));
        }
    }
    va_end(args);                     /* stack: vim.call, name, arguments... */

    int arg_count = 1 + (int)strlen(types); /* +1: the name is an argument too */
    lua_call(L, arg_count, 1);        /* stack: the answer */
}

/* Take the answer off the stack as a number. Some Vim functions answer
 * true/false instead of 1/0, so accept both. */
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

/* Take the answer off the stack as a string (malloc'd, so free() it).
 * Anything that isn't a string becomes "". */
static char *pop_string(lua_State *L)
{
    const char *value = lua_tostring(L, -1);
    if (value == NULL) {
        value = "";
    }
    char *copy = strdup(value);
    lua_pop(L, 1);
    if (copy == NULL) {
        luaL_error(L, "Out of memory");
    }
    return copy;
}

/* Take the answer off the stack when we don't need it. */
static void pop_ignore(lua_State *L)
{
    lua_pop(L, 1);
}

/* len(list) for a list somewhere on the stack. `index` is its position
 * from the bottom (from lua_gettop()), so it stays right while we push. */
static long list_length(lua_State *L, int index)
{
    push_vim_call(L, "len");
    lua_pushvalue(L, index);          /* stack: ..., vim.call, "len", list */
    lua_call(L, 2, 1);                /* stack: ..., length */
    return pop_number(L);
}

/* Run an Ex command, like typing ":<command>". */
void editor_run_command(lua_State *L, const char *command)
{
    lua_getglobal(L, "vim");              /* stack: vim */
    lua_getfield(L, -1, "command");       /* stack: vim, vim.command */
    lua_remove(L, -2);                    /* stack: vim.command */
    lua_pushstring(L, command);
    lua_call(L, 1, 0);                    /* stack: (empty again) */
}

/* Show "VimSync: <message>" at the bottom of the editor. */
void editor_print(lua_State *L, const char *message)
{
    lua_getglobal(L, "print");
    lua_pushfstring(L, "VimSync: %s", message);
    lua_call(L, 1, 0);
}

/* ------------------------------------------------------------------------
 * Small helpers (plain C from here on)
 * ------------------------------------------------------------------------ */

/* setbufvar(buf, name, value) for a number value */
static void set_buffer_number(lua_State *L, int buf, const char *name, int value)
{
    call_vim(L, "setbufvar", "isi", buf, name, value);
    pop_ignore(L);
}

/* setbufvar(buf, name, value) for a string value */
static void set_buffer_string(lua_State *L, int buf, const char *name, const char *value)
{
    call_vim(L, "setbufvar", "iss", buf, name, value);
    pop_ignore(L);
}

/* How many lines push_lines() makes from `text`:
 * "a\nb" has 2 lines, and so does "a\nb\n". */
static int count_lines(const char *text)
{
    int count = 1;
    for (const char *p = text; *p != '\0'; p++) {
        /* A newline starts another line, unless it is the last character. */
        if (*p == '\n' && p[1] != '\0') {
            count++;
        }
    }
    return count;
}

/* Does the buffer have a line number `line`? */
static bool buffer_has_line(lua_State *L, int buf, int line)
{
    /* getbufline() gives an empty list for a line that doesn't exist. */
    char expression[64];
    snprintf(expression, sizeof(expression), "len(getbufline(%d, %d))", buf, line);
    call_vim(L, "eval", "s", expression);
    return pop_number(L) > 0;
}

/* ------------------------------------------------------------------------
 * Editor functions used by plugin.c
 * ------------------------------------------------------------------------ */

/* Open a new tab for the shared document and return its buffer number. */
int editor_open_shared_tab(lua_State *L, const char *address)
{
    /* We send and receive UTF-8, so the editor has to use UTF-8 too. */
    call_vim(L, "eval", "s", "&encoding");
    char *encoding = pop_string(L);
    bool is_utf8 = strcmp(encoding, "utf-8") == 0;
    free(encoding);
    if (!is_utf8) {
        return luaL_error(L, "Set the editor encoding to utf-8 before connecting");
    }

    /* Open an empty tab and find out its buffer number. */
    editor_run_command(L, "noautocmd keepalt tabnew");
    call_vim(L, "bufnr", "s", "%");
    int buf = (int)pop_number(L);

    /* buftype=acwrite: ":w" runs our BufWriteCmd handler instead of
     *                  writing a local file.
     * bufhidden=hide:  keep the buffer loaded while its tab is hidden, so
     *                  it still gets updates in the background. */
    editor_run_command(L, "setlocal buftype=acwrite bufhidden=hide noswapfile nomodeline nofixendofline");

    /* Name the buffer "vimsync://<buf>/<address>" so the user can see what
     * it is. fnameescape() puts a backslash before spaces and other special
     * characters, so the name can never be more than twice as long.
     * (parse_address() already made sure the address isn't too long.) */
    char name[MAX_PATH_LENGTH + 128];
    snprintf(name, sizeof(name), "vimsync://%d/%s", buf, address);
    call_vim(L, "fnameescape", "s", name);
    char *escaped = pop_string(L);
    char command[2 * sizeof(name) + 64];
    snprintf(command, sizeof(command), "silent noautocmd keepalt file %s", escaped);
    free(escaped);
    editor_run_command(L, command);

    /* ":w" calls VimSync.save(buf). Closing the buffer calls VimSync.detach(buf). */
    snprintf(command, sizeof(command),
             "autocmd VimSyncEvents BufWriteCmd <buffer=%d> lua VimSync.save(%d)", buf, buf);
    editor_run_command(L, command);
    snprintf(command, sizeof(command),
             "autocmd VimSyncEvents BufUnload <buffer=%d> lua VimSync.detach(%d)", buf, buf);
    editor_run_command(L, command);
    return buf;
}

/* How many lines the buffer has. An empty buffer still has one line.
 * (getbufline() works in every Vim we support; getbufinfo()'s
 * "linecount" only exists since Vim 8.2.) */
long editor_line_count(lua_State *L, int buf)
{
    char expression[64];
    snprintf(expression, sizeof(expression), "len(getbufline(%d, 1, '$'))", buf);
    call_vim(L, "eval", "s", expression);
    return pop_number(L);
}

int editor_buffer_is_loaded(lua_State *L, int buf)
{
    call_vim(L, "bufloaded", "i", buf);
    return (int)pop_number(L);
}

/*
 * Read the whole buffer as one malloc'd string, the same bytes the file
 * would have on disk. Returns NULL and fills `error` if the buffer holds
 * something we can't sync.
 */
char *editor_read_buffer(lua_State *L, int buf, char *error)
{
    /* How do lines end? The 'fileformat' option says "unix" for "\n" and
     * "dos" for "\r\n". We don't support anything else (like "mac"). */
    call_vim(L, "getbufvar", "is", buf, "&fileformat");
    char *format = pop_string(L);
    const char *newline = NULL;
    if (strcmp(format, "unix") == 0) {
        newline = "\n";
    } else if (strcmp(format, "dos") == 0) {
        newline = "\r\n";
    }
    free(format);
    if (newline == NULL) {
        strcpy(error, "Choose unix or dos fileformat");
        return NULL;
    }

    /* Does the last line end with a newline too? (the 'endofline' option) */
    call_vim(L, "getbufvar", "is", buf, "&endofline");
    bool last_line_has_newline = pop_number(L) != 0;

    /* getbufline(buf, 1, "$") answers with a list of every line.
     * Marked spot: we keep that list on the Lua stack while we read the
     * lines out of it, so this loop uses the stack directly. */
    call_vim(L, "getbufline", "iis", buf, 1, "$");  /* stack: list */
    int list = lua_gettop(L);                       /* where the list is */
    long line_count = list_length(L, list);

    /* The text can never be longer than MAX_TEXT_SIZE, so we simply make
     * room for that much (+1 for the '\0') instead of growing as we go. */
    char *text = malloc(MAX_TEXT_SIZE + 1);
    if (text == NULL) {
        lua_pop(L, 1);                      /* stack: (empty again) */
        strcpy(error, "Out of memory");
        return NULL;
    }
    size_t used = 0;

    /* Copy the lines one after another into `text`. */
    const char *problem = NULL;
    for (long i = 1; i <= line_count && problem == NULL; i++) {
        lua_pushinteger(L, i);
        lua_gettable(L, list);              /* stack: list, line i */
        size_t length;
        const char *line = lua_tolstring(L, -1, &length);

        /* Every line ends with a newline, except the last one when
         * 'endofline' is off. */
        size_t ending_length = 0;
        if (i < line_count || last_line_has_newline) {
            ending_length = strlen(newline);
        }

        /* Vim shows a NUL byte inside a line as "\n", so a '\n' in a line
         * means binary data. A '\r' would break our line endings. */
        bool bad_line = line == NULL ||
                        memchr(line, '\n', length) != NULL ||
                        memchr(line, '\r', length) != NULL ||
                        !is_valid_text(line, length);
        bool too_big = used + length + ending_length > MAX_TEXT_SIZE;

        if (bad_line || too_big) {
            problem = "Buffer exceeds 256 KiB or contains unsupported binary/text characters";
        } else {
            memcpy(text + used, line, length);
            used += length;
            memcpy(text + used, newline, ending_length);
            used += ending_length;
        }
        lua_pop(L, 1);                      /* stack: list */
    }
    lua_pop(L, 1);                          /* stack: (empty again) */

    if (problem != NULL) {
        strcpy(error, problem);
        free(text);
        return NULL;
    }
    text[used] = '\0'; /* end with '\0' so it is a normal C string */
    return text;
}

/* Replace everything in the buffer with `text`. */
void editor_replace_buffer(lua_State *L, int buf, const char *text)
{
    /* setbufline(buf, 1, lines) overwrites the buffer from line 1 down,
     * all in one editor call, so the user never sees half an update. */
    call_vim(L, "setbufline", "iiL", buf, 1, text);
    if (pop_number(L) != 0) {
        luaL_error(L, "Could not replace the shared buffer");
    }

    /* If the old text had more lines, delete the leftovers at the end. */
    int line_count = count_lines(text);
    if (buffer_has_line(L, buf, line_count + 1)) {
        call_vim(L, "deletebufline", "iis", buf, line_count + 1, "$");
        if (pop_number(L) != 0) {
            luaL_error(L, "Could not remove old lines");
        }
    }

    /* Match 'endofline' and 'fileformat' to the new text, so reading the
     * buffer back gives exactly the same bytes.
     * An empty text has no line breaks to copy, so we keep the buffer's
     * own settings: whoever types next still gets the line breaks the
     * file had before. (Reading that one empty line back gives "\n", and
     * check_buffer_for_changes() in plugin.c turns it back into "".) */
    size_t length = strlen(text);
    if (length > 0) {
        bool ends_with_newline = text[length - 1] == '\n';
        set_buffer_number(L, buf, "&endofline", ends_with_newline);
        if (strstr(text, "\r\n") != NULL) {
            set_buffer_string(L, buf, "&fileformat", "dos");
        } else {
            set_buffer_string(L, buf, "&fileformat", "unix");
        }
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
    /* timer_start(interval, callback, {"repeat": -1})   -1 = repeat forever
     * Marked spot: call_vim() can't pass a C function or a dictionary,
     * so we push these arguments by hand. */
    push_vim_call(L, "timer_start");        /* stack: vim.call, name */
    lua_pushinteger(L, interval_ms);        /* stack: ..., interval */
    lua_pushcfunction(L, callback);         /* stack: ..., interval, callback */
    lua_newtable(L);                        /* stack: ..., callback, {} */
    lua_pushinteger(L, -1);
    lua_setfield(L, -2, "repeat");          /* stack: ..., callback, {repeat = -1} */
    convert_table(L, "dict");
    lua_call(L, 4, 1);                      /* stack: timer id */
    return (int)pop_number(L);
}

void editor_stop_timer(lua_State *L, int timer)
{
    call_vim(L, "timer_stop", "i", timer);
    pop_ignore(L);
}
