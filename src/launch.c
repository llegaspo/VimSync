#include "wire.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE *out)
{
    fprintf(out, "Usage: vimsync [--nvim | --vim] [IP[:port]:/absolute/server/file]\n"
                 "With no address, use :VimSync inside the editor. Default editor: nvim.\n");
}

int main(int argc, char **argv)
{
    const char *editor = "nvim", *address = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--vim")) editor = "vim";
        else if (!strcmp(argv[i], "--nvim")) editor = "nvim";
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(stdout); return 0; }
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
    if (!slash || (size_t)(slash - path) + strlen(editor) + 2 >= sizeof(path)) return 1;
    strcpy(slash + 1, editor);
    if (setenv("VIMSYNC_MODULE_DIR", path, 1) < 0 ||
        (address && setenv("VIMSYNC_ADDRESS", address, 1) < 0)) { perror("VimSync environment"); return 1; }
    /* Select a shared object built for the running editor's Lua ABI. All callbacks are C. */
    char *args[] = {(char *)editor, "-c",
        "lua assert(package.loadlib(os.getenv('VIMSYNC_MODULE_DIR')..'/'.._VERSION:sub(5)..'/vimsync.so','luaopen_vimsync'))()",
        address ? "-c" : NULL, "lua VimSync.connect(os.getenv('VIMSYNC_ADDRESS'))", NULL};
    execvp(editor, args);
    perror(editor);
    return 1;
}
