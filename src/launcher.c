/*
 * launcher.c - the "vimsync" program: starts Vim or Neovim with our
 * plugin already loaded (and connected, if you give it an address).
 *
 *   vimsync [--nvim | --vim] [IP[:port]:/absolute/server/file]
 */
#include <limits.h> /* PATH_MAX */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "network.h"

static void print_usage(FILE *out)
{
    fprintf(out,
            "Usage: vimsync [--nvim | --vim] [IP[:port]:/absolute/server/file]\n"
            "With no address, use :VimSync inside the editor. Default editor: nvim.\n");
}

int main(int argc, char **argv)
{
    const char *editor = "nvim";
    const char *address = NULL;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--vim") == 0) {
            editor = "vim";
        } else if (strcmp(arg, "--nvim") == 0) {
            editor = "nvim";
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(stdout);
            return 0;
        } else if (arg[0] == '-' || address != NULL) {
            print_usage(stderr); /* unknown option, or a second address */
            return 2;
        } else {
            address = arg;
        }
    }

    /* Catch a mistyped address now, before the editor starts. */
    struct address parsed;
    if (address != NULL && parse_address(address, &parsed) < 0) {
        print_usage(stderr);
        return 2;
    }

    /* The plugin is built next to this program, in build/nvim/... or
     * build/vim/... . /proc/self/exe is a link to our own executable, so
     * reading it tells us where the build folder is. */
    char module_dir[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", module_dir, sizeof(module_dir) - 1);
    if (length < 0 || (size_t)length >= sizeof(module_dir) - 1) {
        perror("Locate VimSync build");
        return 1;
    }
    module_dir[length] = '\0';

    /* ".../build/vimsync"  ->  ".../build/nvim" (or ".../build/vim") */
    char *last_slash = strrchr(module_dir, '/');
    if (last_slash == NULL ||
        (size_t)(last_slash - module_dir) + strlen(editor) + 2 >= sizeof(module_dir)) {
        return 1;
    }
    strcpy(last_slash + 1, editor);

    /* Pass the folder and the address in environment variables, so we
     * don't have to worry about quoting them inside the -c commands. */
    if (setenv("VIMSYNC_MODULE_DIR", module_dir, 1) < 0 ||
        (address != NULL && setenv("VIMSYNC_ADDRESS", address, 1) < 0)) {
        perror("VimSync environment");
        return 1;
    }

    /* The plugin has to match the editor's Lua version. Inside the editor,
     * _VERSION is e.g. "Lua 5.1", and _VERSION:sub(5) is "5.1", so this
     * loads <module_dir>/5.1/vimsync.so. */
    char *load_plugin =
        "lua assert(package.loadlib(os.getenv('VIMSYNC_MODULE_DIR')..'/'.._VERSION:sub(5)..'/vimsync.so','luaopen_vimsync'))()";
    char *connect = "lua VimSync.connect(os.getenv('VIMSYNC_ADDRESS'))";

    char *args[6];
    int count = 0;
    args[count++] = (char *)editor;
    args[count++] = "-c";
    args[count++] = load_plugin;
    if (address != NULL) {
        args[count++] = "-c";
        args[count++] = connect;
    }
    args[count] = NULL;

    /* Replace this program with the editor. execvp() only returns on failure. */
    execvp(editor, args);
    perror(editor);
    return 1;
}
