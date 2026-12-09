#include "storage.h"
#include "merge.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int file_error(char *out, const char *action)
{
    snprintf(out, VS_ERROR, "%s: %s", action, strerror(errno));
    return -1;
}

static char *read_text(int dir, const char *name, struct stat *st, char *error)
{
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) { file_error(error, "Open file"); return NULL; }
    char *s = NULL;
    if (fstat(fd, st) < 0) { file_error(error, "Inspect file"); goto fail; }
    if (!S_ISREG(st->st_mode) || st->st_nlink != 1 || st->st_size > VS_TEXT_MAX) {
        snprintf(error, VS_ERROR, "Choose a regular, singly linked file of at most %u KiB", VS_TEXT_MAX / 1024);
        goto fail;
    }
    size_t used = 0, limit = (size_t)st->st_size + 1;
    s = malloc(limit);
    if (!s) { file_error(error, "Read file"); goto fail; }
    while (used < limit) {
        ssize_t n = read(fd, s + used, limit - used);
        if (n == 0) break;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { file_error(error, "Read file"); goto fail; }
        used += (size_t)n;
    }
    if (used != (size_t)st->st_size || !text_valid(s, used)) {
        snprintf(error, VS_ERROR, "File changed during read or contains unsupported text (use UTF-8 with LF or CRLF)");
        goto fail;
    }
    s[used] = 0;
    close(fd);
    return s;
fail:
    close(fd);
    free(s);
    return NULL;
}

int document_open(struct document *doc, int rootfd, const char *root,
                  const char *path, char error[VS_ERROR])
{
    size_t rootlen = !strcmp(root, "/") ? 0 : strlen(root);
    if (strlen(path) > VS_PATH_MAX || strncmp(path, root, rootlen) || path[rootlen] != '/') {
        snprintf(error, VS_ERROR, "Use an absolute server file path inside the shared directory");
        return -1;
    }
    char relative[VS_PATH_MAX + 1];
    strcpy(relative, path + rootlen + 1);
    int dir = dup(rootfd);
    if (dir < 0) return file_error(error, "Open shared directory");
    char *part = relative, *slash;
    for (;;) {
        slash = strchr(part, '/');
        if (slash) *slash = 0;
        if (!*part || !strcmp(part, ".") || !strcmp(part, "..") ||
            !strncmp(part, ".vimsync-", 9) || strlen(part) > NAME_MAX ||
            strpbrk(part, "\r\n\t")) {
            snprintf(error, VS_ERROR, "Invalid or reserved path component");
            close(dir);
            return -1;
        }
        if (!slash) break;
        int next = openat(dir, part, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        close(dir);
        if (next < 0) return file_error(error, "Open directory");
        dir = next;
        part = slash + 1;
    }
    struct stat st;
    char *text = read_text(dir, part, &st, error);
    if (!text) { close(dir); return -1; }
    doc->dir = dir;
    strcpy(doc->name, part);
    strcpy(doc->path, path);
    doc->text = text;
    doc->revision = 1;
    return 0;
}

static int private_dir(int dir, const char *name)
{
    if (mkdirat(dir, name, 0700) == 0) {
        if (fsync(dir) < 0) return -1;
    } else if (errno != EEXIST) return -1;
    return openat(dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

/* With a destination name, publish by rename. Without one, keep a unique conflict copy. */
static int store_text(int dir, const char *dest, const char *text, mode_t mode)
{
    static unsigned sequence;
    char temp[96];
    int fd;
    do {
        snprintf(temp, sizeof(temp), "%s%lld-%ld-%u", dest ? ".vimsync-tmp-" : "conflict-",
                 (long long)time(NULL), (long)getpid(), ++sequence);
        fd = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    } while (fd < 0 && errno == EEXIST);
    if (fd < 0) return -1;
    int ok = write_all(fd, text, strlen(text)) == 0 && fchmod(fd, mode) == 0 && fsync(fd) == 0;
    int err = ok ? 0 : errno;
    if (close(fd) < 0 && !err) err = errno;
    if (!err && dest && renameat(dir, temp, dir, dest) < 0) err = errno;
    if (err) { unlinkat(dir, temp, 0); errno = err; return -1; }
    return fsync(dir);
}

static const char *recent_text(const struct document *doc, uint32_t revision)
{
    size_t slot = revision % VS_KEEP;
    return doc->recent[slot] && doc->recent_revision[slot] == revision ? doc->recent[slot] : NULL;
}

int document_commit(struct document *doc, char **new_text, uint32_t base, char error[VS_ERROR])
{
    struct stat st;
    char *current = read_text(doc->dir, doc->name, &st, error);
    if (!current) return -1;
    int matches = !strcmp(current, doc->text);
    free(current);
    if (!matches) {
        snprintf(error, VS_ERROR, "File changed outside VimSync; rejoin to load the disk version");
        return -1;
    }
    /* An edit written against an older revision is merged with what was committed since.
     * If both change the same lines, the newer edit wins and a conflict copy keeps the rest. */
    int conflict = 0;
    if (base != doc->revision) {
        const char *base_text = recent_text(doc, base);
        char *merged = NULL;
        int rc = base_text ? merge3(base_text, *new_text, doc->text, &merged) : 1;
        if (rc < 0) { snprintf(error, VS_ERROR, "Out of memory while merging"); return -1; }
        if (rc == 0) { free(*new_text); *new_text = merged; }
        else conflict = 1;
    }
    if (!strcmp(*new_text, doc->text)) return 0;
    if (!(st.st_mode & 0222) || faccessat(doc->dir, doc->name, W_OK, 0) < 0) {
        snprintf(error, VS_ERROR, "Server file is read-only");
        return -1;
    }
    if (doc->revision == UINT32_MAX) {
        snprintf(error, VS_ERROR, "Revision limit reached; rejoin the document");
        return -1;
    }
    int history = private_dir(doc->dir, ".vimsync-history");
    if (history < 0) return file_error(error, "Open history");
    int archive = private_dir(history, doc->name);
    close(history);
    if (archive < 0) return file_error(error, "Open document history");
    int result = store_text(archive, "previous", doc->text, 0600);
    if (result == 0 && conflict) result = store_text(archive, NULL, doc->text, 0600);
    int err = errno;
    close(archive);
    if (result < 0) { errno = err; return file_error(error, "Save recovery copy"); }
    if (store_text(doc->dir, doc->name, *new_text, st.st_mode & 0777) < 0)
        return file_error(error, "Commit file");
    size_t slot = doc->revision % VS_KEEP;
    free(doc->recent[slot]);
    doc->recent[slot] = doc->text;
    doc->recent_revision[slot] = doc->revision;
    doc->text = *new_text;
    *new_text = NULL;
    ++doc->revision;
    return 1;
}

void document_close(struct document *doc)
{
    close(doc->dir);
    free(doc->text);
    for (size_t i = 0; i < VS_KEEP; ++i) free(doc->recent[i]);
    *doc = (struct document){0};
}
