#include "wire.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE *out)
{
    fprintf(out, "Usage: vimsync [--vim] [IP[:port]:/absolute/server/file]\n"
                 "Starts Vim 9 with VimSync loaded. With no address, use :VimSync in Vim.\n");
}

int main(int argc, char **argv)
{
    const char *address = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--vim")) continue;
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(stdout); return 0; }
        else if (argv[i][0] == '-' || address) { usage(stderr); return 2; }
        else address = argv[i];
    }
    struct target target;
    if (address && target_parse(address, &target) < 0) { usage(stderr); return 2; }
    char path[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n < 0 || (size_t)n >= sizeof(path) - 1) { perror("Locate VimSync build"); return 1; }
    path[n] = 0;
    char *slash = strrchr(path, '/');
    if (!slash || (size_t)(slash + 1 - path) + sizeof("vim") > sizeof(path)) return 1;
    strcpy(slash + 1, "vim");
    if (setenv("VIMSYNC_MODULE_DIR", path, 1) < 0 ||
        (address && setenv("VIMSYNC_ADDRESS", address, 1) < 0)) { perror("VimSync environment"); return 1; }
    char *args[] = {"vim", "-c",
        "if v:version < 900 || !has('lua') || !has('timers') | "
        "echohl ErrorMsg | echomsg 'VimSync requires Vim 9 with +lua and +timers.' | echohl None | cquit | endif",
        "-c",
        "try | execute 'lua local abi = jit and \"luajit\" or _VERSION:sub(5); "
        "local path = os.getenv(\"VIMSYNC_MODULE_DIR\") .. \"/\" .. abi .. \"/vimsync.so\"; "
        "local load, err = package.loadlib(path, \"luaopen_vimsync\"); "
        "if not load then error(\"Build VimSync with VIM_LUA_PKG matching Vim (\" .. abi .. \"): \" .. err, 0) end; "
        "load()' | catch | echohl ErrorMsg | echomsg v:exception | echohl None | cquit | endtry",
        address ? "-c" : NULL, "lua VimSync.connect(os.getenv('VIMSYNC_ADDRESS'))", NULL};
    execvp(args[0], args);
    perror("VimSync requires Vim 9 with +lua and +timers on PATH");
    return 1;
}
